#include "idle_status.h"
#include "idle_status_view.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_gateway.h"
#include "muse_idle_policy.h"
#include "muse_mem.h"
#include "muse_state.h"
#include "muse_ui.h"

static const char *TAG = "link.idle";

#define POLL_MS 20000        /* 网关那份 JSON 20 秒问一次就够：时钟每分钟才变一次 */
#define ROTATE_MS 5000       /* 每 5 秒刷新，宽屏始终保留 Token 行 */
#define ROTATE_TICKS (POLL_MS / ROTATE_MS)
#define FIRST_DELAY_MS 6000
#define HTTP_TIMEOUT_MS 5000
#define BODY_CAP 1024  /* Includes the optional wide-screen weather credit. */

/* 网关待机页要显示的几项；断网时保留上一次的值。 */
typedef idle_status_info_t info_t;

static info_t s_info;

static void copy_str(cJSON *obj, const char *key, char *out, size_t cap)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) {
        strlcpy(out, item->valuestring, cap);
    }
}

static bool poll_status(void)
{
    bool weather_detail = muse_board && !muse_board->round
        && muse_dashboard_weather_detail(muse_board->width, muse_board->height);
    const char *path = weather_detail ? "/idle?weather=2" : "/idle";

    char body[BODY_CAP];
    muse_gateway_resp_t resp = muse_gateway_http_get(path, HTTP_TIMEOUT_MS, body, sizeof(body));
    esp_err_t err = resp.err;
    int status = resp.status;
    ESP_LOGD(TAG, "perform 返回: %s, HTTP %d, %d 字节", esp_err_to_name(err), status, resp.len);

    cJSON *root = NULL;
    if (err == ESP_OK && status == 200 && !resp.truncated) {
        root = cJSON_Parse(body);
    }
    if (!root) {
        if (s_info.online) {
            /* 从在线掉下来：响一声降调，别让板上静悄悄。 */
            ESP_LOGW(TAG, "网关没应答: %s (HTTP %d)", esp_err_to_name(err), status);
            s_info.online = false;
            if (!muse_state_asleep() && muse_state_mode(NULL) == MUSE_MODE_IDLE) {
                muse_audio_chirp(0);
            }
        } else {
            ESP_LOGW(TAG, "仍连不上网关: %s (HTTP %d)", esp_err_to_name(err), status);
            s_info.online = false;
        }
        return false;
    }

    info_t next = { .online = true, .turns = s_info.turns };
    copy_str(root, "now", next.clock, sizeof(next.clock));
    copy_str(root, "date", next.date, sizeof(next.date));
    copy_str(root, "weather", next.weather, sizeof(next.weather));
    copy_str(root, "tokens", next.tokens, sizeof(next.tokens));
    copy_str(root, "tokens_norm", next.tokens_norm, sizeof(next.tokens_norm));
    copy_str(root, "token_source", next.source, sizeof(next.source));
    copy_str(root, "token_scope", next.scope, sizeof(next.scope));
    copy_str(root, "token_health", next.health, sizeof(next.health));
    copy_str(root, "token_basis", next.basis, sizeof(next.basis));
    cJSON *turns = cJSON_GetObjectItemCaseSensitive(root, "turns");
    if (cJSON_IsNumber(turns)) {
        next.turns = turns->valueint;
    }
    idle_status_keep_missing(&s_info, &next);
    bool token_changed = !s_info.online || strcmp(next.date, s_info.date)
        || strcmp(next.tokens, s_info.tokens) || strcmp(next.tokens_norm, s_info.tokens_norm)
        || strcmp(next.source, s_info.source) || strcmp(next.scope, s_info.scope)
        || strcmp(next.health, s_info.health) || strcmp(next.basis, s_info.basis);

    bool was_online = s_info.online;
    s_info = next;
    cJSON_Delete(root);
    if (token_changed) {
        ESP_LOGI(TAG, "Token date=%s source=%s scope=%s basis=%s health=%s total=%s normalized=%s",
                 s_info.date, s_info.source, s_info.scope, s_info.basis, s_info.health,
                 s_info.tokens, s_info.tokens_norm);
    }

    if (!was_online) {
        ESP_LOGI(TAG, "网关接上了: %s %s", s_info.clock, s_info.weather);
        if (!muse_state_asleep() && muse_state_mode(NULL) == MUSE_MODE_IDLE) {
            muse_audio_chirp(1);
        }
    }
    return true;
}

/* Wide boards retain a dated Token row; compact boards keep their two-line pager. */
static void render(int page)
{
    char line1[sizeof(s_info.clock) + sizeof(s_info.weather) + 1];
    char line2[128];
    bool independent = muse_board && !muse_board->round
        && muse_idle_layout(muse_board->width, muse_board->height).independent;
    idle_status_format(&s_info, independent, page, line1, sizeof(line1), line2, sizeof(line2));

    ESP_LOGD(TAG, "待机页文本: %s / %s", line1, line2);
    muse_ui_idle_set(line1, line2);
}

static void idle_status_task(void *arg)
{
    (void)arg;
    ESP_LOGD(TAG, "待机页任务起来: free int %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    vTaskDelay(pdMS_TO_TICKS(FIRST_DELAY_MS));

    int since_poll = ROTATE_TICKS;   /* 开机先问一次 */
    int page = 0;

    for (;;) {
        /* 离线时每 5 秒重试，别让板子干等 20 秒才重新接上。 */
        if (!s_info.online || ++since_poll >= ROTATE_TICKS) {
            poll_status();
            since_poll = 0;
            if (++page >= 100000) page = 0;   /* 在线时自动轮播 */
        }
        /* 上/下滑手动翻页，翻完重新计时。 */
        int swipe = muse_ui_idle_swipe();
        if (swipe) {
            page += swipe;
            since_poll = 0;
            ESP_LOGD(TAG, "待机页翻到第 %d 页", ((page % 3) + 3) % 3 + 1);
        }
        render(page);
        vTaskDelay(pdMS_TO_TICKS(ROTATE_MS));
    }
}

void idle_status_start(void)
{
    static bool started = false;
    if (started) return;
    started = true;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        idle_status_task, "idle_status", 6144, NULL, 2, NULL, 0, MUSE_BIG_CAPS);
    if (ok != pdPASS) {
        started = false;
        ESP_LOGW(TAG, "任务创建失败");
    } else {
        ESP_LOGI(TAG, "待机页任务已创建");
    }
}
