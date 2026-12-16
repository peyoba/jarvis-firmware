/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "ota_poll.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_gateway.h"
#include "muse_mem.h"
#include "muse_state.h"
#include "ota.h"

static const char *TAG = "link.ota.poll";

#define FIRST_DELAY_MS 20000                  /* 开机先让语音链路起稳 */
#define CHECK_INTERVAL_MS (6 * 60 * 60 * 1000) /* 平时 6 小时问一次 */
#define RETRY_MS (10 * 60 * 1000)             /* 下载失败 10 分钟后再试 */
#define BOOT_RETRY_MS 30000                   /* 开机网络未就绪时 30 秒后复查 */
#define MAX_ATTEMPTS 3                        /* 同一个 boot 最多试 3 次，别死循环下大包 */
#define HTTP_TIMEOUT_MS 8000
#define URL_CAP MUSE_GATEWAY_URL_MAX
#define BODY_CAP 384
#define VERSION_CAP 40

static int s_attempts;
static bool s_first_checked;

static void on_ota_event(const ota_event_t *ev, void *user)
{
    (void)user;
    const char *what = ev->result == OTA_RESULT_APPLIED    ? "装好了"
                     : ev->result == OTA_RESULT_SKIPPED    ? "跳过"
                                                          : "失败";
    ESP_LOGW(TAG, "OTA %s: %s (%s -> %s)", what, ev->detail ? ev->detail : "",
             ev->running_version ? ev->running_version : "?",
             ev->new_version ? ev->new_version : "?");
}

/* “1.2.10” 比 “1.2.9” 新：按点分段数字比，自动跳过前导 v/V。 */
static bool version_newer(const char *cand, const char *cur)
{
    if (!cand || !cand[0]) return false;
    const char *a = cand;
    const char *b = cur ? cur : "";
    if (*a == 'v' || *a == 'V') a++;
    if (*b == 'v' || *b == 'V') b++;
    for (int i = 0; i < 3; i++) {
        char *ea = NULL;
        char *eb = NULL;
        long va = strtol(a, &ea, 10);
        long vb = strtol(b, &eb, 10);
        if (va != vb) return va > vb;
        a = ea;
        b = eb;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return false;
}

/* 问一次网关；真的把 URL 交给 ota_start 时返回 true。 */
static bool check_once(bool *reached_gw)
{
    if (reached_gw) *reached_gw = false;

    char body[BODY_CAP];
    muse_gateway_resp_t resp = muse_gateway_http_get("/firmware/latest", HTTP_TIMEOUT_MS,
                                                     body, sizeof(body));
    if (resp.err != ESP_OK || resp.status != 200 || resp.truncated) {
        ESP_LOGI(TAG, "网关没有固件清单: %s (HTTP %d, trunc=%d)",
                 esp_err_to_name(resp.err), resp.status, (int)resp.truncated);
        return false;
    }
    if (reached_gw) *reached_gw = true;

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        ESP_LOGW(TAG, "清单解析失败");
        return false;
    }
    char version[VERSION_CAP] = "";
    char bin_url[URL_CAP] = "";
    cJSON *v = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (cJSON_IsString(v) && v->valuestring) strlcpy(version, v->valuestring, sizeof(version));
    cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "url");
    if (cJSON_IsString(u) && u->valuestring) strlcpy(bin_url, u->valuestring, sizeof(bin_url));
    cJSON_Delete(root);

    const char *running = esp_app_get_description()->version;
    if (!version[0]) {
        ESP_LOGW(TAG, "清单里没有版本号");
        return false;
    }
    if (!version_newer(version, running)) {
        ESP_LOGI(TAG, "已经是最新: 板子 %s，网关 %s", running, version);
        return false;
    }
    if (bin_url[0] != '/') {
        ESP_LOGW(TAG, "清单里的 url 不认识: %s", bin_url);
        return false;
    }

    char full[URL_CAP];
    if (!muse_gateway_url(bin_url, full, sizeof(full))) {
        ESP_LOGW(TAG, "固件 URL 过长或未配置主机: %s", bin_url);
        return false;
    }
    ESP_LOGI(TAG, "发现新固件 %s（正在跑 %s），开始下载 %s", version, running, full);
    ota_start(full, false, on_ota_event, NULL);
    return true;
}

static void ota_poll_task(void *arg)
{
    (void)arg;
    if (!ota_is_enabled()) {
        ESP_LOGW(TAG, "OTA 在这个构建里是关的，不检查更新");
        vTaskDelete(NULL);
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(FIRST_DELAY_MS));
    for (;;) {
        bool handed_over = false;
        bool reached_gw = false;
        if (!muse_state_asleep() && s_attempts < MAX_ATTEMPTS) {
            handed_over = check_once(&reached_gw);
            if (reached_gw) s_first_checked = true;
            if (handed_over) ++s_attempts;
        }
        uint32_t wait_ms = CHECK_INTERVAL_MS;
        if (!s_first_checked && !muse_state_asleep()) {
            wait_ms = BOOT_RETRY_MS;
        } else if (handed_over && s_attempts < MAX_ATTEMPTS) {
            wait_ms = RETRY_MS;   /* 装成功了会重启，等不到这里；等到了就是没装成 */
        }
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }
}

void ota_poll_start(void)
{
    static bool started = false;
    if (started) return;
    started = true;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        ota_poll_task, "ota_poll", 5120, NULL, 2, NULL, 0, MUSE_BIG_CAPS);
    if (ok != pdPASS) {
        started = false;
        ESP_LOGW(TAG, "任务创建失败");
    }
}
