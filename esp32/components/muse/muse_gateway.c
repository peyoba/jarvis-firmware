/* SPDX-License-Identifier: Apache-2.0 */
#include "muse_gateway.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "muse_mem.h"
#include "muse_settings.h"

static _Atomic bool s_gateway_healthy = false;

void muse_gateway_mark_healthy(void)
{
    atomic_store_explicit(&s_gateway_healthy, true, memory_order_release);
}

bool muse_gateway_is_healthy(void)
{
    return atomic_load_explicit(&s_gateway_healthy, memory_order_acquire);
}

void muse_utf8_clean_tail(char *s)
{
    if (!s) return;
    size_t n = strlen(s);
    if (!n) return;
    size_t i = n;
    while (i > 0 && (((unsigned char)s[i - 1] & 0xC0u) == 0x80u)) {
        --i;
    }
    if (i == 0) {
        s[0] = '\0';
        return;
    }
    unsigned char lead = (unsigned char)s[i - 1];
    size_t need = 1;
    if ((lead & 0x80u) == 0x00u) need = 1;
    else if ((lead & 0xE0u) == 0xC0u) need = 2;
    else if ((lead & 0xF0u) == 0xE0u) need = 3;
    else if ((lead & 0xF8u) == 0xF0u) need = 4;
    else {
        s[i - 1] = '\0';
        return;
    }
    if (n - (i - 1) < need) {
        s[i - 1] = '\0';
    }
}

static bool host_is_valid(const char *host)
{
    return host && host[0] && strcmp(host, "hatch.metaaivm.com") != 0;
}

bool muse_gateway_format_url(const char *raw_host, const char *path,
                             char *out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!host_is_valid(raw_host) || !path || !path[0]) return false;

    size_t hlen = strlen(raw_host);
    while (hlen > 0 && raw_host[hlen - 1] == '/') --hlen;
    if (hlen == 0) return false;

    const char *sep = (path[0] == '/') ? "" : "/";
    int written = -1;
    if ((hlen > 7 && strncmp(raw_host, "http://", 7) == 0) ||
        (hlen > 8 && strncmp(raw_host, "https://", 8) == 0)) {
        written = snprintf(out, cap, "%.*s%s%s", (int)hlen, raw_host, sep, path);
    } else if (memchr(raw_host, ':', hlen) != NULL) {
        written = snprintf(out, cap, "http://%.*s%s%s", (int)hlen, raw_host, sep, path);
    } else {
        written = snprintf(out, cap, "http://%.*s:%d%s%s",
                           (int)hlen, raw_host, MUSE_GATEWAY_DEFAULT_PORT, sep, path);
    }
    if (written < 0 || (size_t)written >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool muse_gateway_resolve_host(char *out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = '\0';
    char host[MUSE_HOST_MAX + 1] = "";
    muse_settings_hatch_host(host);
    if (!host_is_valid(host)) return false;
    strlcpy(out, host, cap);
    return true;
}

bool muse_gateway_url(const char *path, char *out, size_t cap)
{
    char host[MUSE_HOST_MAX + 1] = "";
    muse_settings_hatch_host(host);
    return muse_gateway_format_url(host, path, out, cap);
}

esp_err_t muse_gateway_set_auth(esp_http_client_handle_t client)
{
    if (!client) return ESP_ERR_INVALID_ARG;
    char *token = heap_caps_malloc(MUSE_TOKEN_MAX + 1, MUSE_BIG_CAPS);
    if (!token) return ESP_ERR_NO_MEM;
    token[0] = '\0';
    muse_settings_hatch_token(token);
    esp_err_t err = ESP_OK;
    if (token[0]) {
        err = esp_http_client_set_header(client, "X-Jarvis-Token", token);
    }
    memset(token, 0, MUSE_TOKEN_MAX + 1);
    free(token);
    return err;
}

typedef struct {
    char *buf;
    int cap;
    int len;
    bool truncated;
} gateway_sink_t;

static esp_err_t on_http_data(esp_http_client_event_t *ev)
{
    if (ev->event_id != HTTP_EVENT_ON_DATA || !ev->data || ev->data_len <= 0) {
        return ESP_OK;
    }
    gateway_sink_t *s = (gateway_sink_t *)ev->user_data;
    if (!s || !s->buf || s->cap <= 0) return ESP_OK;
    int room = s->cap - 1 - s->len;
    int n = ev->data_len < room ? ev->data_len : room;
    if (n != ev->data_len) s->truncated = true;
    if (n > 0) {
        memcpy(s->buf + s->len, ev->data, (size_t)n);
        s->len += n;
        s->buf[s->len] = '\0';
    }
    return ESP_OK;
}

muse_gateway_resp_t muse_gateway_http_get(const char *path, int timeout_ms,
                                          char *body, size_t body_cap)
{
    muse_gateway_resp_t res = { .err = ESP_ERR_INVALID_STATE, .status = 0, .len = 0, .truncated = false };
    if (body && body_cap > 0) body[0] = '\0';

    char url[MUSE_GATEWAY_URL_MAX];
    if (!muse_gateway_url(path, url, sizeof(url))) {
        return res;
    }

    gateway_sink_t sink = {
        .buf = body,
        .cap = body ? (int)body_cap : 0,
        .len = 0,
        .truncated = false,
    };
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = timeout_ms,
        .event_handler = on_http_data,
        .user_data = &sink,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) {
        res.err = ESP_ERR_NO_MEM;
        return res;
    }
    esp_err_t auth_err = muse_gateway_set_auth(http);
    if (auth_err != ESP_OK) {
        esp_http_client_cleanup(http);
        res.err = auth_err;
        return res;
    }

    res.err = esp_http_client_perform(http);
    res.status = esp_http_client_get_status_code(http);
    res.len = sink.len;
    res.truncated = sink.truncated;
    esp_http_client_cleanup(http);

    if (res.err == ESP_OK && res.status == 200) {
        muse_gateway_mark_healthy();
    }
    return res;
}
