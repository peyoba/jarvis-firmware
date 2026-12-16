/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "esp_http_client.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_GATEWAY_DEFAULT_PORT 18888
#define MUSE_GATEWAY_URL_MAX      256

typedef struct {
    esp_err_t err;
    int status;
    int len;
    bool truncated;
} muse_gateway_resp_t;

/* Pure URL builder: accepts "host", "host:port", "http://...", or "https://...".
 * Rejects empty strings and the upstream Hatch sentinel ("hatch.metaaivm.com").
 * Returns false if unconfigured or if the formatted URL would be truncated. */
bool muse_gateway_format_url(const char *raw_host, const char *path,
                             char *out, size_t cap);

/* Resolve configured local gateway host from muse_settings_hatch_host().
 * Returns false if unconfigured. */
bool muse_gateway_resolve_host(char *out, size_t cap);

/* Resolve host from settings and format full URL for `path` (e.g. "/idle"). */
bool muse_gateway_url(const char *path, char *out, size_t cap);

/* Attach X-Jarvis-Token header when configured; wipes temporary buffer before free. */
esp_err_t muse_gateway_set_auth(esp_http_client_handle_t client);

/* Perform a bounded HTTP GET to `path` on the configured Jarvis gateway.
 * Always null-terminates `body` (when body && body_cap > 0) and sets `truncated`
 * if the response exceeded `body_cap - 1` bytes. */
muse_gateway_resp_t muse_gateway_http_get(const char *path, int timeout_ms,
                                          char *body, size_t body_cap);

/* Mark/query whether the local gateway responded OK in this boot (for LAN OTA verify). */
void muse_gateway_mark_healthy(void);
bool muse_gateway_is_healthy(void);

/* Strip an incomplete trailing UTF-8 multibyte sequence in place. */
void muse_utf8_clean_tail(char *s);

#ifdef __cplusplus
}
#endif
