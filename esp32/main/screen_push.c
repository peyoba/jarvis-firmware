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
#include "muse_settings.h"

static const char *TAG = "link.push";

#define POLL_MS 3000
#define FIRST_DELAY_MS 9000
#define HTTP_TIMEOUT_MS 6000
#define GATEWAY_PORT 18888
#define FALLBACK_HOST "192.168.0.102"
#define URL_CAP 192
#define BODY_CAP 256

typedef struct {
    char *buf;
    int cap;
    int len;
} sink_t;

static esp_err_t on_http_event(esp_http_client_event_t *ev)
{
    if (ev->event_id != HTTP_EVENT_ON_DATA || !ev->data || ev->data_len <= 0) {
        return ESP_OK;
    }
    sink_t *s = (sink_t *)ev->user_data;
    if (!s) return ESP_OK;
    int room = s->cap - 1 - s->len;
    int n = ev->data_len < room ? ev->data_len : room;
    if (n > 0) {
        memcpy(s->buf + s->len, ev->data, (size_t)n);
        s->len += n;
        s->buf[s->len] = 0;
    }
    return ESP_OK;
}

static void resolve_host(char *out, size_t cap)
{
    muse_settings_hatch_host(out);
    if (!out[0] || !strcmp(out, "hatch.metaaivm.com")) {
        strlcpy(out, FALLBACK_HOST, cap);
    }
}

/* 问一次网关：有没有要显示的图？有就拷进 out。 */
static bool fetch_pending_url(char *out, size_t cap)
{
    char host[MUSE_HOST_MAX + 1];
    resolve_host(host, sizeof(host));

    char url[URL_CAP];
    snprintf(url, sizeof(url), "http://%s:%d/screen", host, GATEWAY_PORT);

    char body[BODY_CAP];
    body[0] = 0;
    sink_t sink = { .buf = body, .cap = sizeof(body), .len = 0 };

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .event_handler = on_http_event,
        .user_data = &sink,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) return false;

    esp_err_t err = esp_http_client_perform(http);
    int status = esp_http_client_get_status_code(http);
    esp_http_client_cleanup(http);

    if (err != ESP_OK || status != 200) {
        ESP_LOGD(TAG, "%s: %s (HTTP %d)", url, esp_err_to_name(err), status);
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
    BaseType_t ok = xTaskCreate(screen_push_task, "screen_push", 6144, NULL, 2, NULL);
    if (ok != pdPASS) {
        started = false;
        ESP_LOGW(TAG, "任务创建失败");
    }
}
