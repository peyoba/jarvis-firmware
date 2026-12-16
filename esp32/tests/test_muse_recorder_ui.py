# SPDX-License-Identifier: Apache-2.0
"""Real recorder UI against tiny LVGL fakes; no TF or IDF needed."""
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

MUSE = Path(__file__).resolve().parents[1] / "components" / "muse"
LVGL = r'''
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef struct lv_obj lv_obj_t;
typedef struct { lv_obj_t *target; int code; } lv_event_t;
typedef struct { int unused; } lv_timer_t;
typedef int lv_font_t;
struct lv_obj { lv_obj_t *parent; char text[256]; unsigned states; uint32_t color;
    int x, y, w, h; void (*callback)(lv_event_t *); int event_code; };
#define LV_FONT_DECLARE(name) extern const lv_font_t name
#define LV_EVENT_CLICKED 1
#define LV_EVENT_PRESSED 2
#define LV_EVENT_RELEASED 3
#define LV_STATE_DISABLED 1u
#define LV_OBJ_FLAG_SCROLLABLE 1u
#define LV_ALIGN_BOTTOM_LEFT 0
#define LV_OPA_90 230
static inline lv_obj_t *lv_obj_create(lv_obj_t *parent) {
    lv_obj_t *o = calloc(1, sizeof(*o)); o->parent = parent; return o;
}
#define lv_button_create lv_obj_create
#define lv_label_create lv_obj_create
static inline lv_obj_t *lv_obj_get_parent(lv_obj_t *o) { return o->parent; }
static inline lv_obj_t *lv_event_get_current_target(lv_event_t *e) { return e->target; }
static inline int lv_event_get_code(lv_event_t *e) { return e->code; }
static inline void lv_label_set_text(lv_obj_t *o, const char *text) {
    strncpy(o->text, text, sizeof(o->text) - 1); o->text[sizeof(o->text)-1] = 0;
}
static inline void lv_obj_add_event_cb(lv_obj_t *o, void (*cb)(lv_event_t *), int code, void *data) {
    o->callback = cb; o->event_code = code; (void)data;
}
static inline void lv_obj_add_state(lv_obj_t *o, unsigned s) { o->states |= s; }
static inline void lv_obj_remove_state(lv_obj_t *o, unsigned s) { o->states &= ~s; }
#define lv_color_hex(c) (c)
#define lv_obj_set_style_bg_color(o,c,s) ((o)->color=(c),(void)(s))
#define style(o,v,s) ((void)(o),(void)(v),(void)(s))
#define lv_obj_set_style_radius style
#define lv_obj_set_style_shadow_width style
#define lv_obj_set_style_text_font style
#define lv_obj_set_style_text_color style
#define lv_obj_set_style_bg_opa style
#define lv_obj_set_style_border_width style
#define lv_obj_set_style_border_color style
#define lv_obj_set_style_pad_all style
#define lv_obj_set_style_text_line_space style
#define LV_LABEL_LONG_MODE_DOTS 0
#define lv_label_set_long_mode(o,m) ((void)(o),(void)(m))
#define lv_obj_update_layout(o) ((void)(o))
#define lv_obj_get_width(o) ((o)->w)
#define lv_obj_get_height(o) ((o)->h)
#define lv_obj_set_size(o,width,height) ((o)->w=(width),(o)->h=(height))
#define lv_obj_set_pos(o,px,py) ((o)->x=(px),(o)->y=(py))
#define lv_obj_align(o,a,x,y) ((void)(o),(void)(a),(void)(x),(void)(y))
#define lv_obj_center(o) ((void)(o))
#define lv_obj_remove_style_all(o) ((void)(o))
#define lv_obj_remove_flag(o,f) ((void)(o),(void)(f))
#define lv_obj_move_foreground(o) ((void)(o))
#define lv_timer_create(cb,n,data) ((void)(cb),(void)(n),(void)(data))
'''
HARNESS = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include "muse_recorder_ui.c"
const lv_font_t muse_font_cjk_16 = 0, lv_font_montserrat_24 = 0;
static muse_rec_status_t view;
static bool busy;
static int calls;
static muse_rec_action_t last_action;
static char caption[256];
size_t strlcpy(char *dest, const char *src, size_t n) {
    size_t len = strlen(src); if (n) { size_t copy = len < n-1 ? len : n-1;
    memcpy(dest, src, copy); dest[copy] = 0; } return len;
}
void muse_recorder_status(muse_rec_status_t *out) { *out = view; }
bool muse_voice_busy(void) { return busy; }
void muse_state_set_caption(const char *fmt, ...) {
    va_list args; va_start(args, fmt); vsnprintf(caption, sizeof(caption), fmt, args); va_end(args);
}
esp_err_t muse_recorder_request(muse_rec_action_t action, const char *label) {
    ++calls; last_action = action; (void)label;
    if (!view.card_ready) return ESP_ERR_INVALID_STATE;
    if (action == MUSE_REC_START || action == MUSE_REC_RESUME) view.state = MUSE_REC_RECORDING;
    if (action == MUSE_REC_PAUSE) view.state = MUSE_REC_PAUSED;
    if (action == MUSE_REC_STOP) view.state = MUSE_REC_IDLE;
    return ESP_OK;
}
static void event(lv_obj_t *button, int code) {
    lv_event_t e = { .target = button, .code = code }; button->callback(&e);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    lv_obj_t face = {.w = 800, .h = 480};
    if (!strcmp(argv[1], "missing")) {
        view.state = MUSE_REC_ERROR; strcpy(view.stage, "no_card");
        muse_recorder_ui_build(&face);
        assert(!strcmp(s_main_label->text, "插卡后重试"));
        assert(strstr(s_hint->text, "尚未录音"));
        assert(s_main->color != 0x146b57);
        assert(s_main->event_code == LV_EVENT_CLICKED);
        event(s_main, LV_EVENT_CLICKED);
        assert(calls == 1 && last_action == MUSE_REC_START);
        assert(strstr(caption, "存储卡未就绪") && strstr(caption, "插卡后重试"));
        event(s_main, LV_EVENT_RELEASED); assert(calls == 1);
    } else if (!strcmp(argv[1], "click-release")) {
        view.card_ready = true; strcpy(view.stage, "ready");
        muse_recorder_ui_build(&face);
        event(s_main, LV_EVENT_PRESSED); assert(calls == 0);
        event(s_main, LV_EVENT_CLICKED);
        assert(calls == 1 && last_action == MUSE_REC_START && view.state == MUSE_REC_RECORDING);
        event(s_main, LV_EVENT_RELEASED);
        assert(calls == 1 && view.state == MUSE_REC_RECORDING);
        view.frames = 16000; tick(NULL);
        assert(!strcmp(s_main_label->text, "停止并保存"));
        assert(!strcmp(s_title->text, "录音豆") && !strcmp(s_time->text, "00:00:01"));
        event(s_main, LV_EVENT_CLICKED);
        assert(calls == 2 && last_action == MUSE_REC_STOP);
    } else if (!strcmp(argv[1], "initializing-busy")) {
        strcpy(view.stage, "initializing"); muse_recorder_ui_build(&face);
        assert(strstr(s_main_label->text, "准备中") && (s_main->states & LV_STATE_DISABLED));
        view.card_ready = true; strcpy(view.stage, "ready"); busy = true; tick(NULL);
        assert(!strcmp(s_main_label->text, "短语音处理中") && (s_main->states & LV_STATE_DISABLED));
        busy = false; tick(NULL);
        assert(!strcmp(s_main_label->text, "开始录音豆") && !(s_main->states & LV_STATE_DISABLED));
    } else if (!strcmp(argv[1], "pause-marker")) {
        view.state = MUSE_REC_RECORDING; view.card_ready = true; strcpy(view.stage, "recording");
        muse_recorder_ui_build(&face);
        event(s_pause, LV_EVENT_CLICKED); assert(last_action == MUSE_REC_PAUSE); tick(NULL);
        assert(!strcmp(s_pause_label->text, "继续"));
        event(s_mark, LV_EVENT_CLICKED); assert(last_action == MUSE_REC_MARK);
        event(s_pause, LV_EVENT_CLICKED); assert(last_action == MUSE_REC_RESUME);
        event(s_pause, LV_EVENT_RELEASED); assert(calls == 3);
    } else if (!strcmp(argv[1], "layout")) {
        view.card_ready = true; strcpy(view.stage, "ready"); muse_recorder_ui_build(&face);
        assert(s_wide && s_panel->x == 576 && s_panel->y == 88 && s_panel->w == 200 && s_panel->h == 304);
        assert(s_main->x == 16 && s_main->w == 168 && s_main->h == 48);
        assert(s_hint->y + s_hint->h <= s_main->y);
        assert(s_main->y + s_main->h < s_pause->y);
        assert(s_pause->y == s_mark->y && s_pause->x + s_pause->w < s_mark->x);
        assert(s_mark->x + s_mark->w <= s_panel->w - 16);
        assert(s_pause->y + s_pause->h <= s_panel->h - 16);
        assert(muse_recorder_ui_hit(s_main_label) && !muse_recorder_ui_hit(&face));
    } else if (!strcmp(argv[1], "legacy")) {
        face.w = 320; face.h = 240; muse_recorder_ui_build(&face);
        assert(!s_wide && s_panel->w == 224 && s_panel->h == 178 && s_main->h == 40);
        assert(strstr(s_time->text, "录音豆"));
    } else return 2;
    return 0;
}
'''

@unittest.skipUnless(shutil.which(os.environ.get("CC", "cc").split()[0]), "C compiler required")
class RecorderUITest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="muse_rec_ui_")
        cls.addClassCleanup(cls.tmp.cleanup)
        root = Path(cls.tmp.name)
        for name in ("muse_recorder_ui.c", "muse_recorder_ui.h", "muse_recorder.h", "muse_dashboard_layout.h"):
            (root / name).write_text((MUSE / name).read_text())
        (root / "lvgl.h").write_text(LVGL)
        (root / "sdkconfig.h").write_text("#define CONFIG_MUSE_RECORDER 1\n")
        (root / "esp_err.h").write_text("#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_INVALID_STATE 1\n")
        (root / "esp_log.h").write_text("#include <stddef.h>\n#undef strlcpy\n#define strlcpy recorder_test_strlcpy\nsize_t recorder_test_strlcpy(char *, const char *, size_t);\n#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGI(...) ((void)0)\n")
        (root / "muse_state.h").write_text("void muse_state_set_caption(const char *, ...);\n")
        (root / "muse_voice.h").write_text("#include <stdbool.h>\nbool muse_voice_busy(void);\n")
        (root / "harness.c").write_text(HARNESS)
        cls.binary = root / "test_ui"
        compiled = subprocess.run(shlex.split(os.environ.get("CC", "cc")) + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(root), str(root / "harness.c"), "-o", str(cls.binary)], capture_output=True, text=True)
        if compiled.returncode:
            raise RuntimeError(compiled.stdout + compiled.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_missing_card_is_explicit_not_green_start(self): self.run_case("missing")
    def test_long_recording_click_persists_after_release(self): self.run_case("click-release")
    def test_initializing_and_short_voice_busy_are_disabled(self): self.run_case("initializing-busy")
    def test_pause_resume_and_marker_clicks(self): self.run_case("pause-marker")
    def test_wide_recorder_uses_right_lane_with_spaced_touch_targets(self): self.run_case("layout")
    def test_small_screen_keeps_legacy_recorder_layout(self): self.run_case("legacy")

if __name__ == "__main__": unittest.main()
