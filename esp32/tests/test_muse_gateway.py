# SPDX-License-Identifier: Apache-2.0
"""Host unit tests for muse_gateway URL formatting and UTF-8 tail cleanup."""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NO_MEM 0x101

#define HTTP_EVENT_ON_DATA 1
typedef struct { int event_id; void *data; int data_len; void *user_data; } esp_http_client_event_t;
typedef struct { const char *url; int timeout_ms; esp_err_t (*event_handler)(esp_http_client_event_t *); void *user_data; } esp_http_client_config_t;
typedef void *esp_http_client_handle_t;
#define MALLOC_CAP_INTERNAL 0
#define MALLOC_CAP_8BIT 0
#define MUSE_HOST_MAX 63
#define MUSE_TOKEN_MAX 1023

static char fake_host[64] = "";
static char fake_token[64] = "";
static char last_header_key[64] = "";
static char last_header_val[64] = "";

void muse_settings_hatch_host(char out[MUSE_HOST_MAX + 1]) { strlcpy(out, fake_host, MUSE_HOST_MAX + 1); }
void muse_settings_hatch_token(char out[MUSE_TOKEN_MAX + 1]) { strlcpy(out, fake_token, MUSE_TOKEN_MAX + 1); }
void *heap_caps_malloc(size_t n, uint32_t caps) { (void)caps; return malloc(n); }
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v) {
    (void)c; strlcpy(last_header_key, k, sizeof(last_header_key));
    strlcpy(last_header_val, v, sizeof(last_header_val)); return ESP_OK;
}
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg) { (void)cfg; return (void *)1; }
esp_err_t esp_http_client_perform(esp_http_client_handle_t c) { (void)c; return ESP_OK; }
int esp_http_client_get_status_code(esp_http_client_handle_t c) { (void)c; return 200; }
void esp_http_client_cleanup(esp_http_client_handle_t c) { (void)c; }

#include "muse_gateway.c"

int main(void) {
    char url[128];

    /* Unconfigured / sentinel host must fail closed */
    assert(!muse_gateway_format_url("", "/idle", url, sizeof(url)));
    assert(!muse_gateway_format_url(NULL, "/idle", url, sizeof(url)));
    assert(!muse_gateway_format_url("hatch.metaaivm.com", "/idle", url, sizeof(url)));

    /* Bare IP / hostname gets default port 18888 */
    assert(muse_gateway_format_url("192.168.0.103", "/idle", url, sizeof(url)));
    assert(strcmp(url, "http://192.168.0.103:18888/idle") == 0);

    /* host:port preserves custom port */
    assert(muse_gateway_format_url("192.168.0.103:9000", "/screen", url, sizeof(url)));
    assert(strcmp(url, "http://192.168.0.103:9000/screen") == 0);

    /* Explicit http:// and https:// with trailing slash */
    assert(muse_gateway_format_url("http://10.0.0.5:18888/", "/mode", url, sizeof(url)));
    assert(strcmp(url, "http://10.0.0.5:18888/mode") == 0);
    assert(muse_gateway_format_url("https://gw.local/", "firmware/latest", url, sizeof(url)));
    assert(strcmp(url, "https://gw.local/firmware/latest") == 0);

    /* Truncation fails cleanly instead of returning partial URL */
    char tiny[16];
    assert(!muse_gateway_format_url("192.168.0.103", "/firmware/latest", tiny, sizeof(tiny)));
    assert(tiny[0] == '\0');

    /* Auth header + health tracking */
    strlcpy(fake_host, "192.168.0.103", sizeof(fake_host));
    strlcpy(fake_token, "tok-123", sizeof(fake_token));
    assert(!muse_gateway_is_healthy());
    char body[64];
    muse_gateway_resp_t r = muse_gateway_http_get("/idle", 1000, body, sizeof(body));
    assert(r.err == ESP_OK && r.status == 200);
    assert(strcmp(last_header_key, "X-Jarvis-Token") == 0);
    assert(strcmp(last_header_val, "tok-123") == 0);
    assert(muse_gateway_is_healthy());

    /* UTF-8 tail cleanup */
    char s1[16] = "你好";
    s1[4] = '\0'; /* cut middle of 3-byte '好' */
    muse_utf8_clean_tail(s1);
    assert(strcmp(s1, "你") == 0);

    char s2[16] = "hello";
    muse_utf8_clean_tail(s2);
    assert(strcmp(s2, "hello") == 0);

    puts("ok");
    return 0;
}
'''


class MuseGatewayTests(unittest.TestCase):
    def test_url_formatting_auth_health_and_utf8(self):
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            for h in ("sdkconfig.h", "esp_err.h", "esp_http_client.h", "esp_heap_caps.h",
                      "muse_mem.h", "muse_settings.h"):
                (td / h).write_text("/* stubbed in harness */\n")
            src = td / "harness.c"
            exe = td / "harness"
            src.write_text(HARNESS)
            subprocess.run(
                ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                 f"-I{td}", f"-I{MUSE}", str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.check_output([str(exe)], text=True).strip()
            self.assertEqual(out, "ok")


if __name__ == "__main__":
    unittest.main()
