/* SPDX-License-Identifier: Apache-2.0 */
#include "muse_recorder_ui.h"
#include "muse_recorder.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_dashboard_layout.h"
#include "esp_log.h"
#include <stdio.h>
#include <string.h>

LV_FONT_DECLARE(muse_font_cjk_16);
LV_FONT_DECLARE(lv_font_montserrat_24);
#if LV_FONT_MONTSERRAT_24
#define RECORDER_TIME_FONT (&lv_font_montserrat_24)
#else
#define RECORDER_TIME_FONT (&muse_font_cjk_16)
#endif
static bool s_wide;
static lv_obj_t *s_title;
static lv_obj_t *s_panel, *s_time, *s_hint, *s_main, *s_pause, *s_mark;
static lv_obj_t *s_main_label, *s_pause_label;
static char s_last_time[40], s_last_hint[80];
static int s_last_state = -1;

bool muse_recorder_ui_hit(lv_obj_t *object)
{
    for (; object; object = lv_obj_get_parent(object)) if (object == s_panel) return true;
    return false;
}

static void action(lv_event_t *event)
{
    /* Long recordings toggle on a click, never on press/release like short PTT. */
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
    muse_rec_status_t v; muse_recorder_status(&v);
    lv_obj_t *target = lv_event_get_current_target(event);
    muse_rec_action_t command;
    if (target == s_main) {
        command = v.state >= MUSE_REC_STARTING && v.state <= MUSE_REC_STOPPING ? MUSE_REC_STOP : MUSE_REC_START;
    } else if (target == s_pause) command = v.state == MUSE_REC_PAUSED ? MUSE_REC_RESUME : MUSE_REC_PAUSE;
    else command = MUSE_REC_MARK;
    ESP_LOGI("bean_ui", "clicked action=%d, TF=%d", (int)command, v.card_ready);
    esp_err_t err = muse_recorder_request(command, command == MUSE_REC_MARK ? "重点" : NULL);
    if (err != ESP_OK) {
        ESP_LOGW("bean_ui", "action rejected: %s", esp_err_to_name(err));
        muse_state_set_caption(!v.card_ready ? "存储卡未就绪 · 插卡后重试" : "录音操作未执行 · 请先结束短语音或检查状态");
    }
}

static lv_obj_t *button(lv_obj_t *parent, int x, int y, int width, int height, const char *text, lv_obj_t **label)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, width, height); lv_obj_set_pos(b, x, y);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x20334a), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_add_event_cb(b, action, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &muse_font_cjk_16, 0);
    lv_label_set_text(l, text); lv_obj_center(l);
    if (label) *label = l;
    return b;
}

static void tick(lv_timer_t *timer)
{
    (void)timer;
    muse_rec_status_t v; muse_recorder_status(&v);
    uint32_t seconds = v.frames / 16000u;
    char text[40]; snprintf(text, sizeof(text), s_wide ? "%02u:%02u:%02u" : "录音豆 %02u:%02u:%02u", (unsigned)(seconds / 3600),
                           (unsigned)(seconds / 60 % 60), (unsigned)(seconds % 60));
    if (strcmp(text, s_last_time)) {
        lv_label_set_text(s_time, text); strlcpy(s_last_time, text, sizeof(s_last_time));
    }
    bool active = v.state >= MUSE_REC_STARTING && v.state <= MUSE_REC_STOPPING;
    bool can_mark = v.state == MUSE_REC_RECORDING || v.state == MUSE_REC_PAUSED;
    bool voice_busy = muse_voice_busy();
    bool initializing = !v.stage[0] || !strcmp(v.stage, "initializing");
    int visual = (int)v.state * 8 + (v.card_ready ? 4 : 0) + (voice_busy ? 2 : 0) + initializing;
    if (visual != s_last_state) {
        const char *control = v.state == MUSE_REC_STARTING ? "正在检查存储卡" :
            v.state == MUSE_REC_STOPPING ? "正在保存" : active ? "停止并保存" :
            initializing ? "录音功能准备中" : !v.card_ready ? "插卡后重试" :
            voice_busy ? "短语音处理中" : "开始录音豆";
        lv_label_set_text(s_main_label, control);
        lv_label_set_text(s_pause_label, v.state == MUSE_REC_PAUSED ? "继续" : "暂停");
        lv_obj_set_style_bg_color(s_main, lv_color_hex(active ? 0x8c2431 : !v.card_ready ? 0x79551e : 0x146b57), 0);
        if (can_mark) { lv_obj_remove_state(s_pause, LV_STATE_DISABLED); lv_obj_remove_state(s_mark, LV_STATE_DISABLED); }
        else { lv_obj_add_state(s_pause, LV_STATE_DISABLED); lv_obj_add_state(s_mark, LV_STATE_DISABLED); }
        if (initializing || v.state == MUSE_REC_STARTING || v.state == MUSE_REC_STOPPING || (!active && voice_busy)) lv_obj_add_state(s_main, LV_STATE_DISABLED);
        else lv_obj_remove_state(s_main, LV_STATE_DISABLED);
        ESP_LOGI("bean_ui", "state=%d, TF=%d, button=%s", (int)v.state, v.card_ready, control);
        s_last_state = visual;
    }
    char hint[80];
    if (initializing) snprintf(hint, sizeof(hint), "正在准备录音功能");
    else if (v.state == MUSE_REC_STARTING) snprintf(hint, sizeof(hint), "检查存储卡 · 尚未开始录音");
    else if (!v.card_ready) snprintf(hint, sizeof(hint), "存储卡未就绪 · 尚未录音");
    else if (v.state == MUSE_REC_STOPPING) snprintf(hint, sizeof(hint), "正在保存 · 不要拔卡");
    else if (active) snprintf(hint, sizeof(hint), "%s · 重点%u", v.state == MUSE_REC_PAUSED ? "已暂停" : "本地录音", (unsigned)v.markers);
    else if (!strcmp(v.stage, "error") || v.error[0]) snprintf(hint, sizeof(hint), "录音异常 · 音频保留在存储卡");
    else if (!strcmp(v.stage, "ready") && v.session[0]) snprintf(hint, sizeof(hint), "纪要已归档 · 音频保留在卡上");
    else if (v.pending || !strcmp(v.stage, "pending_sync")) snprintf(hint, sizeof(hint), "待同步 · 音频保留在卡上");
    else if (v.session[0] && strcmp(v.stage, "ready")) snprintf(hint, sizeof(hint), "网关处理中 · 音频保留在卡上");
    else snprintf(hint, sizeof(hint), "点开始后持续录 · 点停止保存");
    if (strcmp(hint, s_last_hint)) {
        lv_label_set_text(s_hint, hint); strlcpy(s_last_hint, hint, sizeof(s_last_hint));
    }
}

void muse_recorder_ui_build(lv_obj_t *face)
{
    lv_obj_update_layout(face);
    muse_dashboard_layout_t layout = muse_dashboard_layout(lv_obj_get_width(face), lv_obj_get_height(face));
    s_wide = layout.enabled;
    int width = s_wide ? layout.recorder.w : 224;
    int height = s_wide ? layout.recorder.h : 178;
    int pad = s_wide ? 16 : 12;
    int primary_y = s_wide ? height - 144 : 66;
    int secondary_y = s_wide ? height - 72 : 120;
    int half = s_wide ? (width - 2 * pad - 12) / 2 : 96;
    s_panel = lv_obj_create(face);
    lv_obj_remove_style_all(s_panel);
    lv_obj_set_size(s_panel, width, height);
    if (s_wide) lv_obj_set_pos(s_panel, layout.recorder.x, layout.recorder.y);
    else lv_obj_align(s_panel, LV_ALIGN_BOTTOM_LEFT, 16, -62);
    lv_obj_set_style_bg_color(s_panel, lv_color_hex(s_wide ? 0x111d2b : 0x101e2d), 0);
    lv_obj_set_style_bg_opa(s_panel, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_panel, s_wide ? 16 : 14, 0);
    lv_obj_set_style_border_width(s_panel, 1, 0);
    lv_obj_set_style_border_color(s_panel, lv_color_hex(s_wide ? 0x263c52 : 0x315269), 0);
    lv_obj_set_style_pad_all(s_panel, 0, 0);
    lv_obj_remove_flag(s_panel, LV_OBJ_FLAG_SCROLLABLE);
    if (s_wide) {
        s_title = lv_label_create(s_panel);
        lv_obj_set_style_text_font(s_title, &muse_font_cjk_16, 0);
        lv_obj_set_style_text_color(s_title, lv_color_hex(0x91a8bd), 0);
        lv_label_set_text(s_title, "录音豆");
        lv_obj_set_pos(s_title, pad, 16);
    }
    s_time = lv_label_create(s_panel);
    lv_obj_set_style_text_font(s_time, s_wide ? RECORDER_TIME_FONT : &muse_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_time, lv_color_hex(0xffffff), 0);
    lv_obj_set_pos(s_time, pad, s_wide ? 48 : 10);
    s_hint = lv_label_create(s_panel);
    lv_obj_set_style_text_font(s_hint, &muse_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_hint, lv_color_hex(0x8edac1), 0);
    lv_obj_set_pos(s_hint, pad, s_wide ? (height < 304 ? 80 : 86) : 36);
    if (s_wide) {
        lv_obj_set_size(s_hint, width - 2 * pad, 44);
        lv_label_set_long_mode(s_hint, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_line_space(s_hint, 4, 0);
    }
    s_main = button(s_panel, pad, primary_y, width - 2 * pad, s_wide ? 48 : 40, "开始录音豆", &s_main_label);
    s_pause = button(s_panel, pad, secondary_y, half, s_wide ? 44 : 40, "暂停", &s_pause_label);
    s_mark = button(s_panel, pad + half + (s_wide ? 12 : 8), secondary_y, half, s_wide ? 44 : 40,
                    s_wide && width < 180 ? "重点" : "标记重点", NULL);
    lv_obj_move_foreground(s_panel);
    ESP_LOGI("bean_ui", "layout=%s, panel=%dx%d @ %d,%d", s_wide ? "right" : "legacy", width, height,
             s_wide ? layout.recorder.x : 16, s_wide ? layout.recorder.y : -62);
    tick(NULL);
    lv_timer_create(tick, 250, NULL);
}
