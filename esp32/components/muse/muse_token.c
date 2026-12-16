/*
 * Copyright (c) 2026 Jarvis / Muse Dual-Mode Client
 *
 * Token usage for the Jarvis assistant, on its own screen.
 *
 * Two halves that only meet through a mutex-guarded snapshot: a small task that
 * GETs http://<host>:18888/token-stats?compact=1 from the unified Mac gateway,
 * and a full-screen page that a timer repaints from that snapshot. Opening
 * the page shortens the poll interval and fetches at once. The idle summary
 * and this dedicated page are separate consumers of the same daily usage.
 */

#include "sdkconfig.h"

#include "muse_token.h"
#include "muse_dashboard_layout.h"

#include <stdio.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "muse_board.h"
#include "muse_locale.h"
#include "muse_settings.h"
#include "muse_state.h"

static const char *TAG = "muse_token";

LV_FONT_DECLARE(muse_font_cjk_16);

/* Same unified gateway as chat and /idle; no separate 8080 stats service. */
#define TOKEN_STATS_PORT 18888
#define TOKEN_DEFAULT_HOST "192.168.0.114"
#define TOKEN_HTTP_TIMEOUT_MS 3000
#define TOKEN_BODY_MAX 2048

#define TOKEN_IDLE_MS 15000      /* page closed: cheap idle refresh */
#define TOKEN_OPEN_MS 4000       /* page open: near live */
#define TOKEN_LABELS 4
#define TOKEN_LABEL_LEN 48
#define TOKEN_STR_LEN 24
#define TOKEN_REFERENCE_TOKENS 50000000u  /* display scale, never an account limit */

#define COLOR_PAGE 0x0a0812
#define COLOR_CARD 0x141024
#define COLOR_LINE 0x2a2440
#define COLOR_TRACK 0x241d3a
#define COLOR_DIM 0x8b84a8
#define COLOR_LIT 0xf2efff
#define COLOR_ACCENT 0xa77dff
#define COLOR_WARN 0xd86a7a

typedef struct {
    bool valid;      /* a fetch has succeeded at least once */
    bool ok;         /* the most recent gateway fetch succeeded */
    bool cached;
    bool estimated;
    bool incomplete;
    bool has_normalized;
    uint64_t total;
    uint64_t normalized;
    float pct;
    char total_str[TOKEN_STR_LEN];
    char normalized_str[TOKEN_STR_LEN];
    char date[11];
    char source[24];
    char scope[24];
    char basis[24];
    char health[16];
    char labels[TOKEN_LABELS][TOKEN_LABEL_LEN];
    int label_count;
    int64_t fetched_us;
    int http_status;
    esp_err_t http_error;
    size_t reply_bytes;
} token_data_t;

static token_data_t s_data;                  /* guarded by s_lock */
static SemaphoreHandle_t s_lock;
static uint32_t s_version;                   /* bumped on every fetch */
static TaskHandle_t s_task;

/* UI, all touched from the LVGL task only. */
static lv_obj_t *s_page;
static lv_obj_t *s_chip;
static lv_obj_t *s_chip_lbl;
static lv_obj_t *s_total_lbl;
static lv_obj_t *s_total_sub;
static lv_obj_t *s_line1_lbl;
static lv_obj_t *s_line2_lbl;
static lv_obj_t *s_pct_lbl;
static lv_obj_t *s_bar;
static lv_obj_t *s_state_lbl;
static lv_obj_t *s_fresh_lbl;
static lv_obj_t *s_reference_lbl;
static lv_obj_t *s_tool_name[TOKEN_LABELS];
static lv_obj_t *s_tool_value[TOKEN_LABELS];
static lv_obj_t *s_tool_unit[TOKEN_LABELS];
static uint32_t s_drawn = 0xFFFFFFFFu;
static volatile bool s_visible;

/* --- formatting ------------------------------------------------------- */

/* No UTF-8 sequence is cut in half. */
static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!cap) {
        return;
    }
    if (!src) {
        dst[0] = 0;
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* Same units the companion uses, for when it sends no total_str. */
static void format_short(uint64_t n, char *out, size_t cap)
{
    if (n >= 100000000u) {
        snprintf(out, cap, "%.2f亿", (double)n / 100000000.0);
    } else if (n >= 10000u) {
        snprintf(out, cap, "%.1f万", (double)n / 10000.0);
    } else if (n >= 1000u) {
        snprintf(out, cap, "%.1f千", (double)n / 1000.0);
    } else {
        snprintf(out, cap, "%" PRIu64, n);
    }
}

static void format_thousands(uint64_t v, char *out, size_t cap)
{
    if (!cap) return;
    char raw[32];
    int len = snprintf(raw, sizeof(raw), "%" PRIu64, v);
    size_t o = 0;
    for (int i = 0; i < len; i++) {
        if (i > 0 && (len - i) % 3 == 0 && o + 1 < cap) out[o++] = ',';
        if (o + 1 < cap) out[o++] = raw[i];
    }
    out[o] = 0;
}

/* "Claude Code  1.2\u4e07" -> name, value. Idle slots are "\u7a7a\u95f2" with no value. */
static void split_label(const char *src, char *name, size_t ncap, char *value, size_t vcap)
{
    if (ncap) {
        name[0] = 0;
    }
    if (vcap) {
        value[0] = 0;
    }
    if (!src || !src[0]) {
        return;
    }
    const char *split = NULL;
    for (const char *p = strstr(src, "  "); p; p = strstr(p + 1, "  ")) {
        split = p;
    }
    if (!split) {
        copy_str(name, ncap, src);
        return;
    }
    size_t n = (size_t)(split - src);
    if (n >= ncap) {
        n = ncap ? ncap - 1 : 0;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    if (ncap) {
        memcpy(name, src, n);
        name[n] = 0;
    }
    copy_str(value, vcap, split + 2);
}

/* --- fetching --------------------------------------------------------- */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool overflow;
} sink_t;

static esp_err_t on_http_event(esp_http_client_event_t *ev)
{
    if (ev->event_id != HTTP_EVENT_ON_DATA || ev->data_len <= 0) {
        return ESP_OK;
    }
    sink_t *sink = ev->user_data;
    if (!sink || !sink->buf) {
        return ESP_OK;
    }
    size_t n = (size_t)ev->data_len;
    if (sink->len + n + 1 > sink->cap) {
        sink->overflow = true;   /* never parse a truncated JSON response */
        return ESP_OK;
    }
    memcpy(sink->buf + sink->len, ev->data, n);
    sink->len += n;
    sink->buf[sink->len] = 0;
    return ESP_OK;
}

static void take_string(const cJSON *root, const char *key, char *out, size_t cap)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(it) && it->valuestring) {
        copy_str(out, cap, it->valuestring);
    }
}

static bool json_count(const cJSON *item, uint64_t *out)
{
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble)
        || item->valuedouble < 0 || item->valuedouble > 9007199254740991.0
        || floor(item->valuedouble) != item->valuedouble) return false;
    *out = (uint64_t)item->valuedouble;
    return true;
}

static bool parse_stats(const char *json, token_data_t *out)
{
    cJSON *root = cJSON_Parse(json);
    token_data_t next = {0};
    if (!cJSON_IsObject(root) || !json_count(cJSON_GetObjectItemCaseSensitive(root, "total"), &next.total)) {
        cJSON_Delete(root);
        return false;   /* an error object or missing total is not zero usage */
    }
    const cJSON *pct = cJSON_GetObjectItemCaseSensitive(root, "pct");
    double percent = (double)next.total / TOKEN_REFERENCE_TOKENS * 100.0;
    if (cJSON_IsNumber(pct) && isfinite(pct->valuedouble)) percent = pct->valuedouble;
    next.pct = (float)fmin(100.0, fmax(0.0, percent));
    next.cached = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "cached"));
    next.estimated = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "estimated"));
    next.incomplete = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "incomplete"));
    next.has_normalized = json_count(cJSON_GetObjectItemCaseSensitive(root, "total_normalized"), &next.normalized);
    take_string(root, "total_str", next.total_str, sizeof(next.total_str));
    take_string(root, "total_normalized_str", next.normalized_str, sizeof(next.normalized_str));
    take_string(root, "date", next.date, sizeof(next.date));
    take_string(root, "source", next.source, sizeof(next.source));
    take_string(root, "scope", next.scope, sizeof(next.scope));
    take_string(root, "basis", next.basis, sizeof(next.basis));
    take_string(root, "health", next.health, sizeof(next.health));
    const cJSON *labels = cJSON_GetObjectItemCaseSensitive(root, "labels");
    if (cJSON_IsArray(labels)) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, labels) {
            if (next.label_count >= TOKEN_LABELS) break;
            if (!cJSON_IsString(it) || !it->valuestring) continue;
            copy_str(next.labels[next.label_count++], TOKEN_LABEL_LEN, it->valuestring);
        }
    }
    if (!next.total_str[0]) format_short(next.total, next.total_str, sizeof(next.total_str));
    if (next.has_normalized && !next.normalized_str[0])
        format_short(next.normalized, next.normalized_str, sizeof(next.normalized_str));
    next.valid = next.ok = true;
    *out = next;
    cJSON_Delete(root);
    return true;
}

static void resolve_host(char *out, size_t cap)
{
    muse_settings_hatch_host(out);
    if (!out[0] || !strcmp(out, "hatch.metaaivm.com")) {
        copy_str(out, cap, TOKEN_DEFAULT_HOST);
    }
}

static bool fetch_once(token_data_t *out)
{
    char host[MUSE_HOST_MAX + 1];
    resolve_host(host, sizeof(host));

    char url[160];
    snprintf(url, sizeof(url), "http://%s:%d/token-stats?compact=1", host, TOKEN_STATS_PORT);

    char body[TOKEN_BODY_MAX];
    body[0] = 0;
    sink_t sink = { .buf = body, .cap = sizeof(body) };

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = TOKEN_HTTP_TIMEOUT_MS,
        .event_handler = on_http_event,
        .user_data = &sink,
    };
    out->http_status = 0;
    out->http_error = ESP_OK;
    out->reply_bytes = 0;
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) {
        out->http_error = ESP_ERR_NO_MEM;
        return false;
    }
    esp_err_t err = esp_http_client_perform(http);
    int status = esp_http_client_get_status_code(http);
    esp_http_client_cleanup(http);
    out->http_status = status;
    out->http_error = err;
    out->reply_bytes = sink.len;
    if (err != ESP_OK || status != 200) {
        ESP_LOGW(TAG, "%s: %s (HTTP %d)", url, esp_err_to_name(err), status);
        return false;
    }
    if (sink.overflow || !parse_stats(body, out)) {
        out->http_error = ESP_ERR_INVALID_RESPONSE;
        ESP_LOGW(TAG, "%s: invalid or oversized JSON reply", url);
        return false;
    }
    out->http_status = status;
    out->reply_bytes = sink.len;
    return true;
}

static void ensure_lock(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
}

static void publish_fetch(const token_data_t *fresh, bool ok)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = ok && (!s_data.valid || !s_data.ok || s_data.total != fresh->total
        || strcmp(s_data.date, fresh->date) || strcmp(s_data.health, fresh->health));
    if (ok) {
        s_data = *fresh;
        s_data.fetched_us = esp_timer_get_time();
        s_data.valid = s_data.ok = true;
    } else {
        s_data.ok = false;   /* keep last known count/date, not a fake zero */
        s_data.http_status = fresh->http_status;
        s_data.http_error = fresh->http_error;
        s_data.reply_bytes = fresh->reply_bytes;
    }
    s_version++;
    xSemaphoreGive(s_lock);
    if (changed) {
        ESP_LOGI(TAG, "Token page data: HTTP %d bytes=%u date=%s source=%s scope=%s basis=%s health=%s total=%" PRIu64,
                 fresh->http_status, (unsigned)fresh->reply_bytes, fresh->date, fresh->source,
                 fresh->scope, fresh->basis, fresh->health, fresh->total);
    }
}

static void token_task(void *arg)
{
    (void)arg;
    for (;;) {
        token_data_t fresh;
        memset(&fresh, 0, sizeof(fresh));
        bool ok = fetch_once(&fresh);

        publish_fetch(&fresh, ok);

        uint32_t wait_ms = s_visible ? TOKEN_OPEN_MS : TOKEN_IDLE_MS;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

void muse_token_start(void)
{
    ensure_lock();
    if (!s_lock) { ESP_LOGE(TAG, "no mutex for token stats"); return; }
    if (s_task) {
        return;
    }
    if (xTaskCreate(token_task, "muse_token", 6144, NULL, 3, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "no task for token stats");
        s_task = NULL;
    }
}

void muse_token_request_refresh(void)
{
    ensure_lock();
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

/* --- page ------------------------------------------------------------- */

static lv_obj_t *box(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);   /* taps reach the page */
    return o;
}

static lv_obj_t *text(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int x, int y,
                      const char *s)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, s);
    lv_obj_set_pos(l, x, y);
    return l;
}

static lv_obj_t *card(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *c = box(parent);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 16, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(COLOR_LINE), 0);
    return c;
}

static void page_hide(void)
{
    if (!s_page) {
        return;
    }
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_HIDDEN);
    s_visible = false;
    muse_state_poke();
    ESP_LOGI(TAG, "Token page closed");
}

static void page_show(void)
{
    if (!s_page) {
        return;
    }
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_page);
    s_visible = true;
    muse_state_poke();
    muse_token_request_refresh();
    ESP_LOGI(TAG, "Token page opened");
}

bool muse_token_ui_visible(void)
{
    return s_visible;
}

static void on_page_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        page_hide();
    }
}

static void on_chip_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        page_show();
    }
}

/* "128.5万" -> "128.5" plus "万": the digits keep the big font, the unit
 * takes the CJK one, so a value reads at full size without a scaled label. */
static void set_tool(int i, const char *name, const char *value)
{
    char num[TOKEN_LABEL_LEN];
    char unit[TOKEN_LABEL_LEN];
    num[0] = 0;
    unit[0] = 0;

    const unsigned char *p = (const unsigned char *)value;
    size_t cut = 0;
    while (p[cut] && p[cut] < 0x80) {
        cut++;
    }
    if (cut >= sizeof(num)) {
        cut = sizeof(num) - 1;
    }
    memcpy(num, value, cut);
    num[cut] = 0;
    while (cut > 0 && num[cut - 1] == ' ') {
        num[--cut] = 0;
    }
    copy_str(unit, sizeof(unit), value + cut);

    lv_label_set_text(s_tool_name[i], name);
    lv_label_set_text(s_tool_value[i], num);
    lv_label_set_text(s_tool_unit[i], unit);
    lv_obj_align_to(s_tool_unit[i], s_tool_value[i], LV_ALIGN_OUT_RIGHT_MID, 3, 0);
}

static bool dashboard_chip(void)
{
    return muse_dashboard_layout(muse_board->width, muse_board->height).enabled;
}

static void apply(const token_data_t *d)
{
    char buf[128];

    if (s_chip_lbl) {
        if (dashboard_chip()) {
            snprintf(buf, sizeof(buf), MUSE_ZH("查看 Token 详情", "查看用量详情"));
        } else if (d->valid) {
            snprintf(buf, sizeof(buf), MUSE_ZH("TOKEN  %s", "词元 %s"), d->total_str);
        } else {
            snprintf(buf, sizeof(buf), MUSE_ZH("TOKEN  --", "词元 --"));
        }
        lv_label_set_text(s_chip_lbl, buf);
    }
    if (!s_page) {
        return;
    }

    bool with_cache = !strcmp(d->basis, "with_cache");
    if (d->valid) {
        format_thousands(d->total, buf, sizeof(buf));
        lv_label_set_text(s_total_lbl, buf);
        const char *metric = with_cache ? "含缓存" : d->estimated ? "估算已知" : "已知用量";
        snprintf(buf, sizeof(buf), "%s · %s", d->total_str, metric);
        lv_label_set_text(s_total_sub, buf);
        snprintf(buf, sizeof(buf), "%.1f%%", (double)d->pct);
        lv_label_set_text(s_pct_lbl, buf);
        lv_bar_set_value(s_bar, (int)(d->pct * 10.0f + 0.5f), LV_ANIM_OFF);
        bool partial = d->incomplete || !strcmp(d->health, "partial");
        bool cached = d->cached || !strcmp(d->health, "stale");
        lv_label_set_text(s_state_lbl, cached ? "当日缓存" : partial ? "部分统计" : "已知用量");
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(cached || partial ? COLOR_WARN : COLOR_ACCENT), 0);
        if (with_cache) {
            if (d->has_normalized) snprintf(buf, sizeof(buf), "不含缓存 %s", d->normalized_str);
            else snprintf(buf, sizeof(buf), "未提供非缓存明细");
        } else snprintf(buf, sizeof(buf), "%s", !strcmp(d->scope, "gateway_session") ? "仅本次网关会话" : "仅网关已知用量");
        lv_label_set_text(s_line1_lbl, buf);
        const char *source = d->source[0] ? d->source : "来源未提供";
        if (MUSE_SCREEN_ZH) {
            if (!strcmp(source, "GatewayUsage")) source = "网关统计";
            else if (!strcmp(source, "LocalEstimator")) source = "本地估算";
            else if (!strcmp(source, "OpenToken")) source = "本机采集";
        }
        snprintf(buf, sizeof(buf), "%s · %s", d->date[0] ? d->date : "日期未提供", source);
        lv_label_set_text(s_line2_lbl, buf);
    } else {
        lv_label_set_text(s_total_lbl, "--");
        lv_label_set_text(s_total_sub, "等待统计数据");
        lv_label_set_text(s_pct_lbl, "--%");
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
        lv_label_set_text(s_state_lbl, "未连接");
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(COLOR_DIM), 0);
        lv_label_set_text(s_line1_lbl, "未取得用量，不能视为0");
        lv_label_set_text(s_line2_lbl, "请检查网关统计连接");
    }
    int slot = 0;
    /* The server's first slot repeats the total, which the big number already
     * shows; the rest are the busiest tools, then "空闲" fillers. */
    for (int i = 0; d->valid && i < d->label_count && slot < TOKEN_LABELS; i++) {
        char name[TOKEN_LABEL_LEN];
        char value[TOKEN_LABEL_LEN];
        if (!d->labels[i][0]) {
            continue;
        }
        split_label(d->labels[i], name, sizeof(name), value, sizeof(value));
        if (!strcmp(name, "总计")) {
            continue;
        }
        set_tool(slot, name, value);
        slot++;
    }
    for (; slot < TOKEN_LABELS; slot++) {
        set_tool(slot, d->valid ? "空闲" : "--", "");
    }

}

static void update_fresh(const token_data_t *d)
{
    char buf[64];
    uint32_t color = COLOR_DIM;

    if (!d->valid) {
        if (d->http_status > 0) snprintf(buf, sizeof(buf), MUSE_ZH("统计连接失败 · HTTP %d", "统计连接失败 · 状态码 %d"), d->http_status);
        else snprintf(buf, sizeof(buf), "%s", d->http_error ? "统计连接失败 · 正在重试" : "正在连接网关");
    } else if (!d->ok) {
        snprintf(buf, sizeof(buf), "连接中断 · 显示上次记录");
        color = COLOR_WARN;
    } else if (d->cached || !strcmp(d->health, "stale")) {
        snprintf(buf, sizeof(buf), "网关在线 · 当日缓存");
        color = COLOR_WARN;
    } else {
        int secs = (int)((esp_timer_get_time() - d->fetched_us) / 1000000);
        if (secs < 0) secs = 0;
        if (secs < 5) snprintf(buf, sizeof(buf), "网关刚刚更新");
        else if (secs < 60) snprintf(buf, sizeof(buf), "%d 秒前更新", secs);
        else snprintf(buf, sizeof(buf), "%d 分前更新", secs / 60);
    }
    if (s_fresh_lbl) {
        lv_label_set_text(s_fresh_lbl, buf);
        lv_obj_set_style_text_color(s_fresh_lbl, lv_color_hex(color), 0);
    }
}

static void token_tick(lv_timer_t *timer)
{
    (void)timer;
    if (!s_page) {
        return;
    }
    token_data_t d;
    uint32_t ver;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    d = s_data;
    ver = s_version;
    xSemaphoreGive(s_lock);

    if (ver != s_drawn) {
        s_drawn = ver;
        apply(&d);
    }
    if (!s_visible) {
        return;
    }
    /* Voice takes the screen back. */
    float secs = 0;
    if (muse_state_mode(&secs) == MUSE_MODE_LISTENING) {
        page_hide();
        return;
    }
    update_fresh(&d);
}

void muse_token_ui_build(lv_obj_t *face)
{
    if (s_page || !face) {
        return;
    }
    const int w = muse_board->width;
    const int h = muse_board->height;
    if (w < 480 || h < 320) {
        return;   /* the compact layout has no room for this page */
    }
    ensure_lock();
    if (!s_lock) return;

    /* The chip that opens it sits in the dead corner beside the ring, clear of
     * the bottom-centre talk button. */
    s_chip = box(face);
    muse_dashboard_layout_t layout = muse_dashboard_layout(w, h);
    if (layout.enabled) {
        lv_obj_set_size(s_chip, layout.token_button.w, layout.token_button.h);
        lv_obj_set_pos(s_chip, layout.token_button.x, layout.token_button.y);
    } else {
        lv_obj_set_size(s_chip, 172, 36);
        lv_obj_align(s_chip, LV_ALIGN_BOTTOM_LEFT, 18, -14);
    }
    lv_obj_set_style_bg_color(s_chip, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(s_chip, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_chip, 18, 0);
    lv_obj_set_style_border_width(s_chip, 1, 0);
    lv_obj_set_style_border_color(s_chip, lv_color_hex(COLOR_LINE), 0);
    lv_obj_add_flag(s_chip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_chip, on_chip_clicked, LV_EVENT_CLICKED, NULL);
    s_chip_lbl = text(s_chip, &muse_font_cjk_16, COLOR_ACCENT, 0, 0,
                      layout.enabled ? MUSE_ZH("查看 Token 详情", "查看用量详情") : MUSE_ZH("TOKEN  --", "词元 --"));
    lv_obj_center(s_chip_lbl);

    /* The page itself, hidden until the chip is tapped. */
    s_page = box(face);
    lv_obj_set_pos(s_page, 0, 0);
    lv_obj_set_size(s_page, w, h);
    lv_obj_set_style_bg_color(s_page, lv_color_hex(COLOR_PAGE), 0);
    lv_obj_set_style_bg_opa(s_page, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_page, on_page_clicked, LV_EVENT_CLICKED, NULL);

    text(s_page, &muse_font_cjk_16, COLOR_LIT, 26, 18, MUSE_ZH("TOKEN \u7528\u91cf", "词元用量"));
    s_fresh_lbl = text(s_page, &muse_font_cjk_16, COLOR_DIM, 0, 20, "\u6b63\u5728\u8fde\u63a5\u7535\u8111");
    lv_obj_align(s_fresh_lbl, LV_ALIGN_TOP_RIGHT, -26, 20);

    const int gap = 20;
    const int margin = 24;
    const int card_w = (w - margin * 2 - gap) * 55 / 100;
    const int card_h = 208;
    const int card_y = 60;

    lv_obj_t *spend = card(s_page, margin, card_y, card_w, card_h);
    text(spend, &muse_font_cjk_16, COLOR_DIM, 20, 14, "已知累计用量");
    s_total_lbl = text(spend, &lv_font_montserrat_32, COLOR_LIT, 20, 38, "--");
    s_total_sub = text(spend, &muse_font_cjk_16, COLOR_ACCENT, 22, 94, "\u7b49\u5f85\u7edf\u8ba1\u6570\u636e");
    s_line1_lbl = text(spend, &muse_font_cjk_16, COLOR_DIM, 22, 132, "");
    s_line2_lbl = text(spend, &muse_font_cjk_16, COLOR_DIM, 22, 162, "");

    lv_obj_t *quota = card(s_page, margin + card_w + gap, card_y, w - margin * 2 - card_w - gap, card_h);
    const int qw = w - margin * 2 - card_w - gap;
    text(quota, &muse_font_cjk_16, COLOR_DIM, 20, 14, "显示参考比例");
    s_pct_lbl = text(quota, &lv_font_montserrat_32, COLOR_LIT, 20, 40, "--%");
    s_bar = lv_bar_create(quota);
    lv_obj_set_pos(s_bar, 20, 96);
    lv_obj_set_size(s_bar, qw - 40, 14);
    lv_bar_set_range(s_bar, 0, 1000);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_pad_all(s_bar, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_bar, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(s_bar, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 7, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(COLOR_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 7, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    s_state_lbl = text(quota, &muse_font_cjk_16, COLOR_DIM, 20, 124, "\u672a\u8fde\u63a5");
    char budget[32];
    format_thousands(TOKEN_REFERENCE_TOKENS, budget, sizeof(budget));
    char note[48];
    snprintf(note, sizeof(note), "%s · 非余额", budget);
    s_reference_lbl = text(quota, &muse_font_cjk_16, COLOR_DIM, 20, 158, note);

    text(s_page, &muse_font_cjk_16, COLOR_DIM, margin + 2, 274, "\u5206\u5de5\u5177\u660e\u7ec6");
    const int chip_gap = 12;
    const int chip_y = 296;
    const int chip_h = 96;
    const int chip_w = (w - margin * 2 - chip_gap * (TOKEN_LABELS - 1)) / TOKEN_LABELS;
    for (int i = 0; i < TOKEN_LABELS; i++) {
        lv_obj_t *c = box(s_page);
        lv_obj_set_pos(c, margin + i * (chip_w + chip_gap), chip_y);
        lv_obj_set_size(c, chip_w, chip_h);
        lv_obj_set_style_bg_color(c, lv_color_hex(COLOR_CARD), 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(c, 14, 0);
        lv_obj_set_style_border_width(c, 1, 0);
        lv_obj_set_style_border_color(c, lv_color_hex(COLOR_LINE), 0);
        s_tool_name[i] = text(c, &muse_font_cjk_16, COLOR_DIM, 14, 14, "");
        lv_obj_set_width(s_tool_name[i], chip_w - 28);
        lv_label_set_long_mode(s_tool_name[i], LV_LABEL_LONG_MODE_DOTS);
        s_tool_value[i] = text(c, &lv_font_montserrat_24, COLOR_LIT, 14, 42, "");
        s_tool_unit[i] = text(c, &muse_font_cjk_16, COLOR_LIT, 0, 0, "");
    }

    lv_obj_t *hint = text(s_page, &muse_font_cjk_16, COLOR_DIM, 0, 0, "\u8f7b\u89e6\u5c4f\u5e55\u8fd4\u56de");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -22);

    lv_timer_create(token_tick, 500, NULL);
    ESP_LOGI(TAG, "token page built for %dx%d", w, h);
}

/* Local serial diagnostics use the same click callbacks as the visible page.
 * Only aggregate stats and actual label text are emitted, never settings/keys. */
bool muse_token_console(const char *line, bool whole)
{
    if (!whole || strncmp(line, "token.", 6)) return false;
    const char *op = line + 6;
    if (strcmp(op, "open") && strcmp(op, "close") && strcmp(op, "status") && strcmp(op, "refresh")) {
        printf("@token {\"error\":\"unknown token command\"}\n");
        fflush(stdout);
        return true;
    }
    if (!muse_board || !s_page || !s_lock || !muse_board->display_lock(200)) {
        printf("@token {\"error\":\"token page not ready\"}\n");
        fflush(stdout);
        return true;
    }
    if (!strcmp(op, "open")) lv_obj_send_event(s_chip, LV_EVENT_CLICKED, NULL);
    if (!strcmp(op, "close")) lv_obj_send_event(s_page, LV_EVENT_CLICKED, NULL);
    if (!strcmp(op, "refresh")) muse_token_request_refresh();
    token_tick(NULL);
    lv_obj_update_layout(s_page);
    token_data_t data;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    data = s_data;
    xSemaphoreGive(s_lock);
    cJSON *j = cJSON_CreateObject();
    char *json = NULL;
    if (j) {
        cJSON_AddStringToObject(j, "operation", op);
        cJSON_AddBoolToObject(j, "visible", s_visible && !lv_obj_has_flag(s_page, LV_OBJ_FLAG_HIDDEN));
        cJSON_AddBoolToObject(j, "valid", data.valid);
        cJSON_AddBoolToObject(j, "online", data.ok);
        cJSON_AddNumberToObject(j, "http_status", data.http_status);
        cJSON_AddStringToObject(j, "http_error", esp_err_to_name(data.http_error));
        cJSON_AddNumberToObject(j, "reply_bytes", (double)data.reply_bytes);
        cJSON_AddNumberToObject(j, "total", (double)data.total);
        if (data.has_normalized) cJSON_AddNumberToObject(j, "normalized", (double)data.normalized);
        cJSON_AddStringToObject(j, "date", data.date);
        cJSON_AddStringToObject(j, "source", data.source);
        cJSON_AddStringToObject(j, "scope", data.scope);
        cJSON_AddStringToObject(j, "basis", data.basis);
        cJSON_AddStringToObject(j, "health", data.health);
        cJSON_AddBoolToObject(j, "cached", data.cached);
        cJSON_AddStringToObject(j, "total_label", lv_label_get_text(s_total_lbl));
        cJSON_AddStringToObject(j, "subtitle_label", lv_label_get_text(s_total_sub));
        cJSON_AddStringToObject(j, "normalized_label", lv_label_get_text(s_line1_lbl));
        cJSON_AddStringToObject(j, "metadata_label", lv_label_get_text(s_line2_lbl));
        cJSON_AddStringToObject(j, "collector_label", lv_label_get_text(s_state_lbl));
        cJSON_AddStringToObject(j, "freshness_label", lv_label_get_text(s_fresh_lbl));
        cJSON_AddStringToObject(j, "reference_label", lv_label_get_text(s_reference_lbl));
        cJSON_AddBoolToObject(j, "value_hidden", lv_obj_has_flag(s_total_lbl, LV_OBJ_FLAG_HIDDEN));
        cJSON *tools = cJSON_AddArrayToObject(j, "tool_labels");
        if (tools) for (int i = 0; i < TOKEN_LABELS; ++i) {
            cJSON *item = cJSON_CreateObject();
            if (!item) break;
            cJSON_AddStringToObject(item, "name", lv_label_get_text(s_tool_name[i]));
            cJSON_AddStringToObject(item, "value", lv_label_get_text(s_tool_value[i]));
            cJSON_AddStringToObject(item, "unit", lv_label_get_text(s_tool_unit[i]));
            cJSON_AddItemToArray(tools, item);
        }
        json = cJSON_PrintUnformatted(j);
        cJSON_Delete(j);
    }
    muse_board->display_unlock();
    printf("@token %s\n", json ? json : "{\"error\":\"no memory for token status\"}");
    fflush(stdout);
    free(json);
    return true;
}
