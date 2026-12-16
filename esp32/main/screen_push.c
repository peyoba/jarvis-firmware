#include "screen_push.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "image_fetch.h"
#include "muse_gateway.h"
#include "muse_mem.h"

static const char *TAG = "link.push";

#define POLL_MS 3000
#define FIRST_DELAY_MS 9000
#define HTTP_TIMEOUT_MS 6000
#define URL_CAP MUSE_GATEWAY_URL_MAX
#define BODY_CAP 320

/* 问一次网关：有没有要显示的图？有就拷进 out。 */
static bool fetch_pending_url(char *out, size_t cap)
{
    char body[BODY_CAP];
    muse_gateway_resp_t resp = muse_gateway_http_get("/screen", HTTP_TIMEOUT_MS, body, sizeof(body));
    if (resp.err != ESP_OK || resp.status != 200 || resp.truncated) {
        ESP_LOGD(TAG, "/screen: %s (HTTP %d, trunc=%d)",
                 esp_err_to_name(resp.err), resp.status, (int)resp.truncated);
        return false;
    }

    cJSON *root = cJSON_Parse(body);
    if (!root) return false;
    bool got = false;
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "url");
    if (cJSON_IsString(item) && item->valuestring && item->valuestring[0]) {
        strlcpy(out, item->valuestring, cap);
        got = true;
    }
    cJSON_Delete(root);
    return got;
}

static void draw_done(const image_fetch_result_t *r, void *user)
{
    (void)user;
    if (r->ok) {
        ESP_LOGI(TAG, "已显示 %dx%d，用时 %d ms", r->width, r->height, r->ms);
    } else {
        ESP_LOGW(TAG, "显示失败: %s (%s)", r->message ? r->message : "?",
                 r->code ? r->code : "?");
    }
}

static void screen_push_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(FIRST_DELAY_MS));

    for (;;) {
        char url[URL_CAP];
        url[0] = 0;
        if (fetch_pending_url(url, sizeof(url))) {
            const char *code = NULL;
            const char *message = NULL;
            if (image_fetch_start(url, IMAGE_FETCH_CENTRE, draw_done, NULL,
                                  &code, &message)) {
                ESP_LOGI(TAG, "收到图，开始下载: %s", url);
                /* 下载是另一个任务里做的，给它时间，别马上再问 */
                vTaskDelay(pdMS_TO_TICKS(6000));
            } else if (code && !strcmp(code, "busy")) {
                ESP_LOGD(TAG, "上张图还在下载，稍后再试");
            } else {
                ESP_LOGW(TAG, "起不来: %s (%s)", message ? message : "?",
                         code ? code : "?");
            }
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

void screen_push_start(void)
{
    static bool started = false;
    if (started) return;
    started = true;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        screen_push_task, "screen_push", 6144, NULL, 2, NULL, 0, MUSE_BIG_CAPS);
    if (ok != pdPASS) {
        started = false;
        ESP_LOGW(TAG, "任务创建失败");
    }
}
