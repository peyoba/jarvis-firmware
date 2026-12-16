"""Compile the real idle layout/format policy without ESP-IDF or LVGL fakes."""
import os
import pathlib
import re
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
HARNESS = r'''
#include "muse_idle_policy.h"
#include "idle_status_view.h"
#include <assert.h>
#include <stdlib.h>

static idle_status_info_t known(void) {
    return (idle_status_info_t){.online = true, .date = "2026-11-15", .clock = "21:52",
        .weather = "武汉 17度 阵雨", .tokens = "5827.9万", .tokens_norm = "242.7万",
        .source = "OpenToken", .scope = "today_tools", .health = "partial", .basis = "with_cache", .turns = 4};
}
int main(int argc, char **argv) {
    assert(argc == 2);
    const char *kind = argv[1];
    if (!strcmp(kind, "wide")) {
        muse_idle_layout_t layout = muse_idle_layout(800, 480);
        assert(layout.independent && layout.x == 36 && layout.y == 128 && layout.width == 176);
        muse_dashboard_layout_t d = muse_dashboard_layout(800, 480);
        assert(d.weather.x == 24 && d.weather.y == 88 && d.weather.w == 200);
        assert(d.weather.y + d.weather.h + 20 == d.tokens.y);
        assert(d.recorder.x == 576 && d.recorder.h == 304);
        assert(layout.lines == 3 && d.weather.h == 116);
        assert(!muse_dashboard_weather_detail(720, 400));
        assert(d.weather.x + d.weather.w < (800 - d.ring_px) / 2);
        assert((800 + d.ring_px) / 2 < d.recorder.x);
        assert(muse_idle_visible(true, true, true, layout.independent)); /* TF caption */
        assert(!muse_idle_visible(true, false, true, layout.independent)); /* recording/reply */
        assert(!muse_idle_visible(false, true, true, layout.independent));
    } else if (!strcmp(kind, "dashboard")) {
        const int sizes[][2] = {{640,400},{720,400},{800,480},{1024,600}};
        for (unsigned i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) {
            int w = sizes[i][0], h = sizes[i][1];
            muse_dashboard_layout_t d = muse_dashboard_layout(w, h);
            assert(d.enabled && d.weather.w == d.recorder.w);
            assert(d.weather.x + d.weather.w < (w - d.ring_px) / 2);
            assert((w + d.ring_px) / 2 < d.recorder.x);
            assert(d.tokens.y + d.tokens.h <= h - 40);
            assert(d.recorder.y + d.recorder.h <= h - 40);
            assert(d.token_button.x >= d.tokens.x);
            assert(d.token_button.x + d.token_button.w <= d.tokens.x + d.tokens.w);
            assert(d.token_button.y + d.token_button.h < d.tokens.y + d.tokens.h);
        }
    } else if (!strcmp(kind, "small")) {
        const int sizes[][2] = {{128,128},{320,240},{466,466},{80,160},{240,280},{480,800}};
        for (unsigned i = 0; i < sizeof(sizes)/sizeof(sizes[0]); ++i)
            assert(!muse_idle_layout(sizes[i][0], sizes[i][1]).independent);
        assert(muse_idle_visible(true, true, false, false));
        assert(!muse_idle_visible(true, true, true, false)); /* never cover a caption */
    } else if (!strcmp(kind, "format")) {
        idle_status_info_t info = known();
        char a[80], b[128];
        for (int page = 0; page < 3; ++page) {
            idle_status_format(&info, true, page, a, sizeof(a), b, sizeof(b));
            assert(strstr(a, "21:52") && strstr(a, "武汉"));
            assert(strchr(a, '\n')); /* weather is separate from the clock */
            assert(strstr(b, "11-15 词元") && strstr(b, "本机采集") && strstr(b, "部分"));
            assert(strstr(b, page == 1 ? "242.7万" : "5827.9万"));
            assert(strstr(b, page == 1 ? "非缓存" : "含缓存"));
            assert(strlen(a) + strlen(b) + 2 <= 192);
        }
        const char *detail = "武汉 24.89度 多云 17:30\n和风天气 https://developer.qweather.com/attribution.html";
        char wide[sizeof(info.clock) + sizeof(info.weather) + 1];
        idle_status_copy(info.weather, sizeof(info.weather), detail);
        idle_status_format(&info, true, 0, wide, sizeof(wide), b, sizeof(b));
        assert(!strcmp(wide, "21:52\n武汉 24.89度 多云 17:30\n和风天气 https://developer.qweather.com/attribution.html"));
        const char *credit = muse_idle_split_weather_credit(wide);
        assert(credit && !strcmp(credit, "和风天气 https://developer.qweather.com/attribution.html"));
        assert(!strcmp(wide, "21:52\n武汉 24.89度 多云 17:30"));
        assert(!muse_idle_split_weather_credit(wide));
        assert(!strcmp(wide, "21:52\n武汉 24.89度 多云 17:30"));
        info.online = false;
        idle_status_format(&info, true, 0, a, sizeof(a), b, sizeof(b));
        assert(strstr(b, "11-15 词元 5827.9万") && strstr(b, "离线"));
        info.online = true; strcpy(info.health, "stale");
        idle_status_format(&info, true, 0, a, sizeof(a), b, sizeof(b));
        assert(strstr(b, "缓存"));
    } else if (!strcmp(kind, "local")) {
        idle_status_info_t info = known();
        strcpy(info.scope, "today_gateway"); strcpy(info.source, "GatewayUsage");
        strcpy(info.basis, "known_usage"); strcpy(info.health, "local");
        char a[80], b[128];
        idle_status_format(&info, true, 1, a, sizeof(a), b, sizeof(b));
        assert(strstr(b, "5827.9万") && strstr(b, "网关 已知"));
        assert(!strstr(b, "242.7万") && !strstr(b, "含缓存"));
        strcpy(info.scope, "gateway_session");
        idle_status_format(&info, false, 0, a, sizeof(a), b, sizeof(b));
        assert(strstr(b, "会话"));
        idle_status_format(&info, false, 2, a, sizeof(a), b, sizeof(b));
        assert(!strcmp(b, "在线 · 对话 4 轮"));
    } else if (!strcmp(kind, "rollover")) {
        idle_status_info_t old = known(), next = {.online = true, .date = "2026-11-16"};
        idle_status_keep_missing(&old, &next);
        assert(!next.tokens[0] && !next.tokens_norm[0] && !next.weather[0]);
        next = (idle_status_info_t){.online = true, .date = "2026-11-15", .scope = "today_gateway", .basis = "known_usage"};
        idle_status_keep_missing(&old, &next);
        assert(!next.tokens[0] && !next.tokens_norm[0]); /* no cross-scope cache */
        next = (idle_status_info_t){.online = true, .date = "2026-11-15", .health = "stale"};
        idle_status_keep_missing(&old, &next);
        assert(!strcmp(next.tokens, old.tokens) && !strcmp(next.tokens_norm, old.tokens_norm));
        assert(!strcmp(next.health, "stale") && !strcmp(next.scope, "today_tools"));
    } else abort();
    return 0;
}
'''


class IdleStatusTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="muse-idle-")
        cls.addClassCleanup(cls.temp.cleanup)
        base = pathlib.Path(cls.temp.name)
        source = base / "idle_policy.c"
        source.write_text(HARNESS)
        cls.binary = base / "idle_policy"
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-DCONFIG_MUSE_BOARD_KORVO_1=1",
                        "-I", str(MUSE), "-I", str(ROOT / "main"), str(source), "-o", str(cls.binary)], check=True)

    def check(self, kind):
        subprocess.run([str(self.binary), kind], check=True)

    def test_wide_stats_remain_visible_under_tf_caption(self):
        self.check("wide")

    def test_dashboard_lanes_are_disjoint_and_buttons_stay_in_bounds(self):
        self.check("dashboard")

    def test_small_screens_keep_caption_priority(self):
        self.check("small")

    def test_dated_token_row_persists_on_every_wide_page(self):
        self.check("format")

    def test_local_known_usage_is_not_claimed_as_cache_breakdown(self):
        self.check("local")

    def test_missing_fields_do_not_reuse_yesterday_or_another_scope(self):
        self.check("rollover")

    def test_assistant_name_is_visible_without_replacing_active_mode_states(self):
        ui = (MUSE / "muse_ui.c").read_text()
        table = re.search(r"MODE_NAMES\[MUSE_MODE_COUNT\] = \{(.*?)\};", ui, re.S).group(1)
        self.assertIn('[MUSE_MODE_IDLE] = MUSE_ZH("Aistone", "小团子")', table)
        for state, zh in (("LISTENING", "正在聆听"), ("THINKING", "正在思考"),
                          ("SPEAKING", "正在回答"), ("ERROR", "发生异常")):
            self.assertIn(f'[MUSE_MODE_{state}] = MUSE_ZH("{state}", "{zh}")', table)
        self.assertIn('return MODE_NAMES[MUSE_MODE_IDLE];', ui)

    def test_new_labels_exist_in_the_committed_cjk_font(self):
        font = (MUSE / "muse_font_cjk_16.c").read_text()
        codepoints = set(range(32, 127)) | set(range(36129, 36146))
        for name, start in (("unicode_list_1", 183), ("unicode_list_3", 36148)):
            block = re.search(r"static const uint16_t " + name + r"\[\] = \{(.*?)\};", font, re.S).group(1)
            codepoints.update(start + int(value, 16) for value in re.findall(r"0x([0-9a-fA-F]+)", block))
        labels = "Token OpenToken Aistone 非缓存含缓存会话估算已知离线部分未同步 · 天气时钟来源用量查看详情录音豆"
        self.assertEqual(set(labels) - {chr(c) for c in codepoints}, set())

    def test_korvo_screen_strings_are_covered_by_both_fonts(self):
        fonts = [(MUSE / name).read_text() for name in ("muse_font_cjk_16.c", "muse_font_zh_extra.c")]
        glyphs = {chr(int(code, 16)) for font in fonts for code in re.findall(r"/\* U\+([0-9A-F]+) ", font)}
        self.assertIn(".fallback = &muse_font_zh_extra", fonts[0])
        self.assertIn(".fallback = &lv_font_montserrat_14", fonts[1])
        paths = [MUSE / f"muse_{name}.c" for name in (
            "app", "chat_jarvis", "input", "recorder", "recorder_ui", "settings_ui", "token", "ui", "voice",
        )] + [ROOT / "main/idle_status_view.h"]
        for path in paths:
            text = "".join(re.findall(r'"((?:\\.|[^"\\\n])*)"', path.read_text()))
            text = re.sub(r"\\u([0-9a-fA-F]{4})", lambda m: chr(int(m.group(1), 16)), text)
            used = set(re.findall(r"[\u3400-\u9fff\u3000-\u303f\uff01-\uff60\u2026]", text))
            self.assertEqual(used - glyphs, set(), path.name)


if __name__ == "__main__":
    unittest.main()
