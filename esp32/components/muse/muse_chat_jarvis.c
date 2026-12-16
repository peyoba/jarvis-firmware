/*
 * Copyright (c) 2026 Jarvis / Muse Dual-Mode Client
 * Custom local AI client for ESP32-S31-Korvo-1, replacing Meta's proprietary Hatch session.
 */

#include "muse_chat.h"
#include "muse_chat_priv.h"
#include "muse_audio.h"
#include "muse_settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <arpa/inet.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "muse_wifi.h"
#include "muse_mem.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_ui.h"

static const char *TAG = "muse_chat_jarvis";

#define JARVIS_DEFAULT_HOST "192.168.0.114"
#define JARVIS_DEFAULT_PORT 18888

static char s_input_mode[16] = "auto";
static volatile bool s_mode_dirty = false;
static bool s_mode_auth_warned = false;   /* 401 只提示一次，免得每 2 秒刷一行日志 */

const char *muse_jarvis_get_mode(void) {
    return s_input_mode;
}

void muse_jarvis_set_mode(const char *mode) {
    if (mode && mode[0]) {
        strlcpy(s_input_mode, mode, sizeof(s_input_mode));
        ESP_LOGI(TAG, "Input mode set to: %s", s_input_mode);
    }
}

void muse_jarvis_toggle_mode(void) {
    if (!strcmp(s_input_mode, "auto")) {
        strlcpy(s_input_mode, "raw", sizeof(s_input_mode));
    } else if (!strcmp(s_input_mode, "raw")) {
        strlcpy(s_input_mode, "polish", sizeof(s_input_mode));
    } else if (!strcmp(s_input_mode, "polish")) {
        strlcpy(s_input_mode, "dialog", sizeof(s_input_mode));
    } else {
        strlcpy(s_input_mode, "auto", sizeof(s_input_mode));
    }
    ESP_LOGI(TAG, "Input mode toggled to: %s", s_input_mode);
    s_mode_dirty = true;
}

#define MIC_SAMPLE_RATE 16000
/* 录音豆 records up to two minutes; a short press still uses only a few
 * seconds of it. If PSRAM is too tight for that, the buffer falls back to the
 * one-minute size and long notes are cut there. */
#define MAX_RECORD_SECONDS 120
#define MAX_RECORD_SAMPLES (MIC_SAMPLE_RATE * MAX_RECORD_SECONDS)
#define MAX_RECORD_BYTES (MAX_RECORD_SAMPLES * sizeof(int16_t))
#define MIN_RECORD_SECONDS 60
#define MIN_RECORD_SAMPLES (MIC_SAMPLE_RATE * MIN_RECORD_SECONDS)
#define MIN_RECORD_BYTES (MIN_RECORD_SAMPLES * sizeof(int16_t))

#define MAX_PLAY_SECONDS 60
#define MAX_PLAY_SAMPLES (MIC_SAMPLE_RATE * MAX_PLAY_SECONDS)
#define MAX_PLAY_BYTES (MAX_PLAY_SAMPLES * sizeof(int16_t))

#define TEXT_MAX 2048
/* Long enough for a two-minute note to upload and be transcribed. */
#define HTTP_TIMEOUT_MS 180000

typedef struct {
    muse_hatch_ev_t type;
    char text[TEXT_MAX];
} jarvis_event_t;

// PSRAM Buffers
static int16_t *s_mic_pcm = NULL;
static size_t s_mic_cap = 0;   /* samples s_mic_pcm holds */
static size_t s_mic_samples = 0;
static bool s_recording = false;
/* This turn is a voice note (录音豆): the host files it instead of answering. */
static volatile bool s_note_turn = false;

static int16_t *s_play_pcm = NULL;
static volatile size_t s_play_samples = 0;
static volatile size_t s_play_read_idx = 0;
static volatile bool s_play_done = false;

static char s_heard_text[TEXT_MAX];
static char s_reply_text[TEXT_MAX];

static QueueHandle_t s_event_q = NULL;
static TaskHandle_t s_worker_task = NULL;
static TaskHandle_t s_mode_task = NULL;
static SemaphoreHandle_t s_lock = NULL;

static volatile bool s_turn_active = false;
static volatile bool s_abort_request = false;

static void utf8_clean_tail(char *s) {
    if (!s || !s[0]) return;
    size_t len = strlen(s);
    size_t i = len;
    while (i > 0 && ((unsigned char)s[i - 1] & 0xC0) == 0x80) {
        i--;
    }
    if (i > 0 && ((unsigned char)s[i - 1] & 0x80)) {
        unsigned char lead = (unsigned char)s[i - 1];
        size_t expected = 1;
        if ((lead & 0xE0) == 0xC0) expected = 2;
        else if ((lead & 0xF0) == 0xE0) expected = 3;
        else if ((lead & 0xF8) == 0xF0) expected = 4;
        if (len - (i - 1) < expected) {
            s[i - 1] = '\0';
        }
    }
}

static void post_event(muse_hatch_ev_t type, const char *text) {
    if (!s_event_q) return;
    jarvis_event_t ev;
    ev.type = type;
    strlcpy(ev.text, text ? text : "", sizeof(ev.text));
    utf8_clean_tail(ev.text);
    xQueueSend(s_event_q, &ev, pdMS_TO_TICKS(50));
}

/*
 * 网关配了访问令牌时，写请求（/chat、改模式）要带上它。令牌和网关地址一样存在
 * NVS 里（hatch.token），由网关控制台写开发板地址时通过串口一起写进来。
 * 旧版伴侣网关不认这个头，带上也无妨。
 */
static void jarvis_set_auth(esp_http_client_handle_t client)
{
    char *token = heap_caps_malloc(MUSE_TOKEN_MAX + 1, MUSE_BIG_CAPS);
    if (!token) return;
    muse_settings_hatch_token(token);
    if (token[0]) esp_http_client_set_header(client, "X-Jarvis-Token", token);
    free(token);
}

/* ---------------- 输入模式同步（浏览器面板 <-> 板端） ---------------- */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} mode_http_buf_t;

static esp_err_t mode_http_event(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        mode_http_buf_t *b = (mode_http_buf_t *)evt->user_data;
        if (!b || !b->buf || b->cap == 0) return ESP_OK;
        if (b->len + (size_t)evt->data_len >= b->cap) return ESP_OK;
        memcpy(b->buf + b->len, evt->data, (size_t)evt->data_len);
        b->len += (size_t)evt->data_len;
        b->buf[b->len] = '\0';
    }
    return ESP_OK;
}

static bool jarvis_mode_request(const char *url, bool post, char *out, size_t cap, int *status_out)
{
    mode_http_buf_t b = { .buf = out, .cap = cap, .len = 0 };
    out[0] = '\0';
    if (status_out) *status_out = -1;

    esp_http_client_config_t cfg = {
        .url = url,
        .method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = 3000,
        .event_handler = mode_http_event,
        .user_data = &b,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    if (post) jarvis_set_auth(client);
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err == ESP_OK && status_out) *status_out = status;
    return err == ESP_OK && status == 200 && b.len > 0;
}

static bool jarvis_parse_mode(const char *json, char *out, size_t cap)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return false;
    cJSON *item = cJSON_GetObjectItem(root, "current_mode");
    bool ok = cJSON_IsString(item) && item->valuestring && item->valuestring[0];
    if (ok) strlcpy(out, item->valuestring, cap);
    cJSON_Delete(root);
    return ok;
}

static bool jarvis_valid_mode(const char *mode)
{
    return mode && (!strcmp(mode, "auto") || !strcmp(mode, "raw") ||
                    !strcmp(mode, "polish") || !strcmp(mode, "dialog"));
}

static void jarvis_mode_sync_task(void *arg)
{
    (void)arg;
    char url[160];
    char body[256];
    char remote[16];

    /* 等 Wi-Fi / 协议栈起来；失败也没关系，循环里会重试 */
    vTaskDelay(pdMS_TO_TICKS(5000));

    for (;;) {
        if (s_turn_active) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        char host[64];
        muse_settings_hatch_host(host);
        if (!host[0] || !strcmp(host, "hatch.metaaivm.com")) {
            strlcpy(host, JARVIS_DEFAULT_HOST, sizeof(host));
        }

        if (s_mode_dirty) {
            /* 开源网关只认 POST 改模式，并且要带令牌；旧版伴侣网关只有 GET，POST 会回 404。 */
            int status;
            snprintf(url, sizeof(url), "http://%s:%d/mode?set=%s&simple=1",
                     host, JARVIS_DEFAULT_PORT, s_input_mode);
            bool ok = jarvis_mode_request(url, true, body, sizeof(body), &status);
            if (!ok && (status == 404 || status == 405)) {
                ok = jarvis_mode_request(url, false, body, sizeof(body), NULL);
            } else if (!ok && status == 401 && !s_mode_auth_warned) {
                ESP_LOGW(TAG, "网关拒绝改模式：访问令牌不对，请在网关控制台重新同步到开发板");
                s_mode_auth_warned = true;
            }
            if (ok) {
                s_mode_dirty = false;
                s_mode_auth_warned = false;
                if (jarvis_parse_mode(body, remote, sizeof(remote)) &&
                    jarvis_valid_mode(remote) && strcmp(remote, s_input_mode)) {
                    muse_jarvis_set_mode(remote);
                    muse_ui_refresh_mode();
                }
            }
        } else {
            snprintf(url, sizeof(url), "http://%s:%d/mode?simple=1", host, JARVIS_DEFAULT_PORT);
            if (jarvis_mode_request(url, false, body, sizeof(body), NULL) &&
                jarvis_parse_mode(body, remote, sizeof(remote)) &&
                jarvis_valid_mode(remote) && strcmp(remote, s_input_mode)) {
                ESP_LOGI(TAG, "Mode synced from dashboard: %s", remote);
                muse_jarvis_set_mode(remote);
                muse_ui_refresh_mode();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void muse_jarvis_mode_sync_start(void)
{
    if (s_mode_task) return;
    if (xTaskCreate(jarvis_mode_sync_task, "jarvis_mode", 5120, NULL, 3,
                    &s_mode_task) != pdPASS) {
        ESP_LOGW(TAG, "mode sync task create failed");
        s_mode_task = NULL;
    }
}

static void jarvis_worker(void *arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (s_abort_request) {
            s_abort_request = false;
            continue;
        }

        s_turn_active = true;
        s_play_done = false;
        s_play_samples = 0;
        s_play_read_idx = 0;

        char host[64];
        muse_settings_hatch_host(host);
        if (!host[0] || !strcmp(host, "hatch.metaaivm.com")) {
            strlcpy(host, JARVIS_DEFAULT_HOST, sizeof(host));
        }

        /* Read once here: the next turn may already be a short one. */
        bool note = s_note_turn;
        s_note_turn = false;

        char url[176];
        snprintf(url, sizeof(url), "http://%s:%d/chat?mode=%s&sec=%.2f%s",
                 host, JARVIS_DEFAULT_PORT, s_input_mode, (float)s_mic_samples / MIC_SAMPLE_RATE,
                 note ? "&note=1" : "");
        ESP_LOGI(TAG, "Sending %u audio samples (mode=%s%s) to Aistone at %s", (unsigned)s_mic_samples,
                 s_input_mode, note ? ", note" : "", url);

        esp_http_client_config_t config = {
            .url = url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = HTTP_TIMEOUT_MS,
            .buffer_size = 4096,
            .buffer_size_tx = 4096,
        };

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) {
            ESP_LOGE(TAG, "Failed to init HTTP client");
            post_event(MUSE_HATCH_EV_ERROR, "网络初始化失败");
            s_turn_active = false;
            continue;
        }

        esp_http_client_set_header(client, "Content-Type", "audio/x-raw-pcm; rate=16000; channels=1");
        jarvis_set_auth(client);
        size_t post_bytes = s_mic_samples * sizeof(int16_t);
        char len_str[16];
        snprintf(len_str, sizeof(len_str), "%u", (unsigned)post_bytes);
        esp_http_client_set_header(client, "Content-Length", len_str);

        esp_err_t err = esp_http_client_open(client, post_bytes);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HTTP open failed: %s", esp_err_to_name(err));
            post_event(MUSE_HATCH_EV_ERROR, "无法连接电脑中枢");
            esp_http_client_cleanup(client);
            s_turn_active = false;
            continue;
        }

        // Send recorded PCM in chunks
        size_t sent = 0;
        const char *p = (const char *)s_mic_pcm;
        while (sent < post_bytes && !s_abort_request) {
            size_t chunk = (post_bytes - sent > 4096) ? 4096 : (post_bytes - sent);
            int written = esp_http_client_write(client, p + sent, chunk);
            if (written <= 0) {
                ESP_LOGE(TAG, "HTTP write failed");
                break;
            }
            sent += written;
        }

        if (s_abort_request) {
            ESP_LOGI(TAG, "Turn aborted by user");
            esp_http_client_cleanup(client);
            s_turn_active = false;
            continue;
        }

        int content_len = esp_http_client_fetch_headers(client);
        int status_code = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "HTTP response status: %d, content_length: %d", status_code, content_len);

        if (status_code != 200) {
            ESP_LOGW(TAG, "Server returned error: %d", status_code);
            post_event(MUSE_HATCH_EV_ERROR, status_code == 401 ? "访问令牌不对" : "电脑中枢处理出错");
            esp_http_client_cleanup(client);
            s_turn_active = false;
            continue;
        }

        // 1. 读取 4 字节的 JSON 元数据包长度 (网络大端序)
        uint32_t net_len = 0;
        int r_len = esp_http_client_read(client, (char *)&net_len, 4);
        if (r_len == 4) {
            uint32_t json_len = ntohl(net_len);
            if (json_len > 0 && json_len < 8192) {
                char *json_buf = (char *)malloc(json_len + 1);
                if (json_buf) {
                    int got = 0;
                    while (got < (int)json_len && !s_abort_request) {
                        int r = esp_http_client_read(client, json_buf + got, json_len - got);
                        if (r <= 0) break;
                        got += r;
                    }
                    json_buf[got] = '\0';
                    ESP_LOGI(TAG, "Meta JSON: %s", json_buf);

                    cJSON *root = cJSON_Parse(json_buf);
                    if (root) {
                        cJSON *h = cJSON_GetObjectItem(root, "heard");
                        if (cJSON_IsString(h) && h->valuestring) {
                            strlcpy(s_heard_text, h->valuestring, sizeof(s_heard_text));
                            ESP_LOGI(TAG, "Heard: %s", s_heard_text);
                            post_event(MUSE_HATCH_EV_HEARD, s_heard_text);
                        }
                        cJSON *rep = cJSON_GetObjectItem(root, "reply");
                        if (cJSON_IsString(rep) && rep->valuestring) {
                            strlcpy(s_reply_text, rep->valuestring, sizeof(s_reply_text));
                            ESP_LOGI(TAG, "Reply: %s", s_reply_text);
                            post_event(MUSE_HATCH_EV_REPLY, s_reply_text);
                        }
                        cJSON_Delete(root);
                    }
                    free(json_buf);
                }
            }
        }

        // 2. 将后续 raw PCM 音频数据流实时读取到 PSRAM 缓冲区
        int total_read = 0;
        char *play_buf = (char *)s_play_pcm;
        while (!s_abort_request) {
            int read_bytes = esp_http_client_read(client, play_buf + total_read, 2048);
            if (read_bytes <= 0) {
                break;
            }
            total_read += read_bytes;
            s_play_samples = total_read / sizeof(int16_t);
            if (total_read + 2048 >= (int)MAX_PLAY_BYTES) {
                ESP_LOGW(TAG, "Playback buffer full");
                break;
            }
        }

        esp_http_client_cleanup(client);
        s_play_done = true;
        ESP_LOGI(TAG, "Received %u reply PCM samples (%.2fs audio)",
                 (unsigned)s_play_samples, (float)s_play_samples / MIC_SAMPLE_RATE);

        // 3. 等待扬声器全部播放完毕
        while (s_turn_active && !s_abort_request && s_play_read_idx < s_play_samples) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        vTaskDelay(pdMS_TO_TICKS(300));
        post_event(MUSE_HATCH_EV_DONE, NULL);
        s_turn_active = false;
        ESP_LOGI(TAG, "Turn successfully completed");
    }
}

// -----------------------------------------------------------------------------
// muse_chat.h API Implementations
// -----------------------------------------------------------------------------

void muse_hatch_start(void) {
    ESP_LOGI(TAG, "Starting Muse Aistone Dual-Mode Client...");
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_event_q) s_event_q = xQueueCreate(4, sizeof(jarvis_event_t));

    int vol = muse_settings_volume();
    if (vol <= 0 || vol >= 100) {
        vol = 65;
        muse_settings_set_volume(vol);
    }
    muse_audio_set_volume(vol);

    if (!s_mic_pcm) {
        s_mic_pcm = (int16_t *)heap_caps_malloc(MAX_RECORD_BYTES, MALLOC_CAP_SPIRAM);
        if (s_mic_pcm) {
            s_mic_cap = MAX_RECORD_SAMPLES;
        } else {
            /* A two-minute buffer may not fit next to the display's
             * framebuffers: one minute still records, and a longer note is
             * cut there rather than lost. */
            s_mic_pcm = (int16_t *)heap_caps_malloc(MIN_RECORD_BYTES, MALLOC_CAP_SPIRAM);
            s_mic_cap = s_mic_pcm ? MIN_RECORD_SAMPLES : 0;
            ESP_LOGW(TAG, "Mic buffer fell back to %d s (PSRAM: %u B free)", MIN_RECORD_SECONDS,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        }
        ESP_LOGI(TAG, "Mic buffer: %.1f s (%u samples)", (double)s_mic_cap / MIC_SAMPLE_RATE,
                 (unsigned)s_mic_cap);
    }
    if (!s_play_pcm) {
        s_play_pcm = (int16_t *)heap_caps_malloc(MAX_PLAY_BYTES, MALLOC_CAP_SPIRAM);
    }

    if (!s_worker_task) {
        xTaskCreatePinnedToCore(jarvis_worker, "jarvis_worker", 8192, NULL, 5, &s_worker_task, 1);
    }

    muse_hatch_report(MUSE_HATCH_REACHABLE, "Aistone Ready");
}

void muse_hatch_chat_connect(void) {
    ESP_LOGI(TAG, "Checking connection to Aistone Mac...");
    muse_hatch_report(MUSE_HATCH_TESTING, "Connecting...");
    if (muse_wifi_connected()) {
        muse_hatch_report(MUSE_HATCH_REACHABLE, "Aistone Mac");
    } else {
        muse_hatch_report(MUSE_HATCH_OFFLINE, "No Wi-Fi");
    }
}

void muse_hatch_chat_forget(void) {
    muse_hatch_report(MUSE_HATCH_UNTESTED, "");
}

bool muse_hatch_ready(void) {
    return muse_wifi_connected();
}

void muse_hatch_turn_begin(void) {
    ESP_LOGI(TAG, "Turn Begin: Listening...");
    s_abort_request = false;
    s_recording = true;
    s_mic_samples = 0;
    s_play_samples = 0;
    s_play_read_idx = 0;
    s_play_done = false;
    s_heard_text[0] = '\0';
    s_reply_text[0] = '\0';
    s_note_turn = false;   /* set again just before the turn goes out */
    if (s_event_q) xQueueReset(s_event_q);
}

void muse_hatch_turn_note(bool note) {
    s_note_turn = note;
}

void muse_hatch_turn_audio(const int16_t *pcm, size_t frames) {
    if (!s_recording || !s_mic_pcm) return;
    if (s_mic_samples + frames > s_mic_cap) {
        frames = s_mic_cap - s_mic_samples;
    }
    if (frames > 0) {
        memcpy(s_mic_pcm + s_mic_samples, pcm, frames * sizeof(int16_t));
        s_mic_samples += frames;
    }
}

size_t muse_hatch_turn_audio_wait(const int16_t *pcm, size_t frames, int wait_ms) {
    (void)wait_ms;
    muse_hatch_turn_audio(pcm, frames);
    return frames;
}

void muse_hatch_turn_end(void) {
    ESP_LOGI(TAG, "Turn End: Thinking... recorded %u samples (%.2fs)",
             (unsigned)s_mic_samples, (float)s_mic_samples / MIC_SAMPLE_RATE);
    s_recording = false;
    if (s_worker_task && s_mic_samples > 1600) { // at least 100ms audio
        xTaskNotifyGive(s_worker_task);
    } else {
        ESP_LOGW(TAG, "Audio too short, cancelling turn");
        post_event(MUSE_HATCH_EV_ERROR, "说话时间太短");
    }
}

void muse_hatch_turn_cancel(void) {
    ESP_LOGI(TAG, "Turn Cancelled");
    s_recording = false;
    s_abort_request = true;
    s_turn_active = false;
    if (s_event_q) xQueueReset(s_event_q);
}

void muse_hatch_set_resting(bool resting) {
    (void)resting;
}

void muse_hatch_text_turn(char *text) {
    if (text) free(text);
}

void muse_hatch_text_cancel(void) {}

muse_hatch_ev_t muse_hatch_turn_event(char *text, size_t cap) {
    if (!s_event_q) return MUSE_HATCH_EV_NONE;
    jarvis_event_t ev;
    if (xQueueReceive(s_event_q, &ev, 0) == pdTRUE) {
        if (text && cap) {
            strlcpy(text, ev.text, cap);
        }
        return ev.type;
    }
    return MUSE_HATCH_EV_NONE;
}

bool muse_hatch_turn_caption(size_t played, char *out, size_t cap) {
    if (!s_reply_text[0]) return false;
    size_t len = strlen(s_reply_text);
    if (!len) return false;

    // Calculate reading progress based on samples played
    size_t total_samples = s_play_samples ? s_play_samples : (MIC_SAMPLE_RATE * 3);
    size_t at = (total_samples > 0) ? (played * len / total_samples) : 0;
    if (at >= len) at = len ? len - 1 : 0;

    // Align to start of UTF-8 character (never start at a continuation byte 10xxxxxx)
    while (at > 0 && ((unsigned char)s_reply_text[at] & 0xC0) == 0x80) {
        at--;
    }

    return muse_hatch_caption_at(s_reply_text, at, out, cap);
}

size_t muse_hatch_turn_read(int16_t *pcm, size_t frames, int wait_ms) {
    if (!s_play_pcm) return 0;

    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(wait_ms);
    while (s_play_read_idx >= s_play_samples && !s_play_done && !s_abort_request) {
        if (xTaskGetTickCount() >= deadline) return 0;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (s_play_read_idx >= s_play_samples && s_play_done) {
        return 0; // Stream fully drained
    }

    size_t avail = s_play_samples - s_play_read_idx;
    size_t take = (frames < avail) ? frames : avail;
    if (take > 0) {
        memcpy(pcm, s_play_pcm + s_play_read_idx, take * sizeof(int16_t));
        s_play_read_idx += take;
    }
    return take;
}

size_t muse_hatch_mp3_selftest(int16_t **pcm_out) {
    if (pcm_out) *pcm_out = NULL;
    return 0;
}
