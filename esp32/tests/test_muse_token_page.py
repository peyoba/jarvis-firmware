# SPDX-License-Identifier: Apache-2.0
"""Actual dedicated Token page C against HTTP/LVGL fakes, not the idle page."""
import json
import os
import re
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"
CJSON = ROOT / "managed_components/espressif__cjson/cJSON"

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
struct lv_obj { lv_obj_t *parent; char text[256]; unsigned flags; int bar_value;
    int x,y,w,h; void (*callback)(lv_event_t *); int event_code; };
#define LV_FONT_DECLARE(name) extern const lv_font_t name
extern const lv_font_t lv_font_montserrat_32, lv_font_montserrat_24;
#define LV_EVENT_CLICKED 1
#define LV_OBJ_FLAG_SCROLLABLE 1u
#define LV_OBJ_FLAG_CLICKABLE 2u
#define LV_OBJ_FLAG_HIDDEN 4u
#define LV_ALIGN_BOTTOM_LEFT 0
#define LV_ALIGN_TOP_RIGHT 1
#define LV_ALIGN_BOTTOM_MID 2
#define LV_ALIGN_OUT_RIGHT_MID 3
#define LV_OPA_90 230
#define LV_OPA_COVER 255
#define LV_ANIM_OFF 0
#define LV_PART_MAIN 0
#define LV_PART_INDICATOR 1
#define LV_LABEL_LONG_MODE_DOTS 0
static inline lv_obj_t *lv_obj_create(lv_obj_t *parent) {
    lv_obj_t *o = calloc(1,sizeof(*o)); o->parent=parent; return o;
}
#define lv_label_create lv_obj_create
#define lv_bar_create lv_obj_create
static inline void lv_label_set_text(lv_obj_t *o,const char *text) {
    size_t n=strlen(text); if(n>=sizeof(o->text))n=sizeof(o->text)-1;
    memcpy(o->text,text,n);o->text[n]=0;
}
static inline const char *lv_label_get_text(lv_obj_t *o){ return o->text; }
static inline void lv_obj_add_flag(lv_obj_t *o,unsigned f){o->flags|=f;}
static inline void lv_obj_remove_flag(lv_obj_t *o,unsigned f){o->flags&=~f;}
static inline bool lv_obj_has_flag(lv_obj_t *o,unsigned f){return !!(o->flags&f);}
static inline int lv_event_get_code(lv_event_t *e){return e->code;}
static inline void lv_obj_add_event_cb(lv_obj_t *o,void (*cb)(lv_event_t *),int code,void *data){
    o->callback=cb;o->event_code=code;(void)data;
}
static inline int lv_obj_send_event(lv_obj_t *o,int code,void *data){
    (void)data;lv_event_t e={.target=o,.code=code};
    if(o->callback && code==o->event_code)o->callback(&e);return 0;
}
static inline void lv_bar_set_value(lv_obj_t *o,int v,int a){o->bar_value=v;(void)a;}
#define lv_color_hex(c) (c)
#define style(o,v,s) ((void)(o),(void)(v),(void)(s))
#define lv_obj_set_style_radius style
#define lv_obj_set_style_shadow_width style
#define lv_obj_set_style_pad_all style
#define lv_obj_set_style_text_font style
#define lv_obj_set_style_text_color style
#define lv_obj_set_style_bg_color style
#define lv_obj_set_style_bg_opa style
#define lv_obj_set_style_border_width style
#define lv_obj_set_style_border_color style
#define lv_obj_set_size(o,a,b) ((o)->w=(a),(o)->h=(b))
#define lv_obj_set_pos(o,a,b) ((o)->x=(a),(o)->y=(b))
#define lv_obj_set_width(o,a) ((o)->w=(a))
#define lv_obj_align(o,a,x,y) ((void)(o),(void)(a),(void)(x),(void)(y))
#define lv_obj_align_to(o,t,a,x,y) ((void)(o),(void)(t),(void)(a),(void)(x),(void)(y))
#define lv_obj_center(o) ((void)(o))
#define lv_obj_remove_style_all(o) ((void)(o))
#define lv_obj_move_foreground(o) ((void)(o))
#define lv_obj_update_layout(o) ((void)(o))
#define lv_label_set_long_mode(o,m) ((void)(o),(void)(m))
#define lv_bar_set_range(o,a,b) ((void)(o),(void)(a),(void)(b))
#define lv_timer_create(cb,n,data) ((void)(cb),(void)(n),(void)(data))
'''

FREERTOS = r'''
#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef void *SemaphoreHandle_t;
typedef void *TaskHandle_t;
#define portMAX_DELAY 0xffffffffu
#define pdPASS 1
#define pdTRUE 1
#define pdMS_TO_TICKS(n) (n)
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void){return (void *)1;}
static inline int xSemaphoreTake(SemaphoreHandle_t s,unsigned n){(void)s;(void)n;return 1;}
static inline int xSemaphoreGive(SemaphoreHandle_t s){(void)s;return 1;}
static inline int xTaskCreate(void(*cb)(void*),const char*n,unsigned st,void*a,unsigned p,TaskHandle_t*out){
    (void)cb;(void)n;(void)st;(void)a;(void)p;*out=(void*)1;return pdPASS;
}
static inline unsigned ulTaskNotifyTake(int a,unsigned n){(void)a;(void)n;return 0;}
static inline void xTaskNotifyGive(TaskHandle_t t){(void)t;}
'''

HTTP = r'''
#pragma once
#include "esp_err.h"
#define HTTP_EVENT_ON_DATA 1
typedef struct {int event_id;void *data;int data_len;void *user_data;} esp_http_client_event_t;
typedef struct {const char *url;int timeout_ms;esp_err_t(*event_handler)(esp_http_client_event_t*);void *user_data;} esp_http_client_config_t;
typedef void *esp_http_client_handle_t;
extern esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t*);
extern esp_err_t esp_http_client_perform(esp_http_client_handle_t);
extern int esp_http_client_get_status_code(esp_http_client_handle_t);
extern void esp_http_client_cleanup(esp_http_client_handle_t);
'''

HARNESS = r'''
#include <assert.h>
#include "muse_token.c"
const lv_font_t muse_font_cjk_16=0,lv_font_montserrat_32=0,lv_font_montserrat_24=0;
static bool lock_board(int timeout){(void)timeout;return true;}
static void unlock_board(void){}
static muse_board_t board_info={.width=800,.height=480,.display_lock=lock_board,.display_unlock=unlock_board};
const muse_board_t *muse_board=&board_info;
char fake_host[65]="192.168.0.103";
int fake_mode=MUSE_MODE_IDLE;
static int64_t clock_us=1000000;
int64_t esp_timer_get_time(void){return clock_us;}
static esp_http_client_config_t http_cfg;
static char last_url[192];
static const char *response_body;
static const char *second_body;
static int response_status=200;
static esp_err_t response_error=ESP_OK;
static bool init_fail;
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg){
    http_cfg=*cfg;snprintf(last_url,sizeof(last_url),"%s",cfg->url);return init_fail?NULL:(void*)1;
}
esp_err_t esp_http_client_perform(esp_http_client_handle_t handle){
    (void)handle;
    for(int i=0;i<2;i++){
        const char *body=i?second_body:response_body;
        if(body){esp_http_client_event_t e={.event_id=HTTP_EVENT_ON_DATA,.data=(void*)body,
            .data_len=(int)strlen(body),.user_data=http_cfg.user_data};http_cfg.event_handler(&e);}
    }
    return response_error;
}
int esp_http_client_get_status_code(esp_http_client_handle_t h){(void)h;return response_status;}
void esp_http_client_cleanup(esp_http_client_handle_t h){(void)h;}
static const char *known="{\"total\":188459,\"total_str\":\"18.8万\",\"total_normalized\":43179,\"total_normalized_str\":\"4.3万\",\"date\":\"2026-11-16\",\"source\":\"OpenToken\",\"scope\":\"today_tools\",\"basis\":\"with_cache\",\"health\":\"partial\",\"incomplete\":true,\"pct\":0,\"labels\":[\"总计  18.8万\",\"hermes  18.8万\",\"空闲\",\"空闲\"]}";
static token_data_t make_known(void){token_data_t d;assert(parse_stats(known,&d));return d;}
static void build(void){lv_obj_t *face=lv_obj_create(NULL);muse_token_ui_build(face);muse_token_start();}
static void ready(void){build();token_data_t d=make_known();publish_fetch(&d,true);token_tick(NULL);}
int main(int argc,char **argv){
    assert(argc==2);const char *kind=argv[1];
    if(!strcmp(kind,"source")){
        token_data_t d={0};response_body=known;assert(fetch_once(&d));
        assert(!strcmp(last_url,"http://192.168.0.103:18888/token-stats?compact=1"));
        assert(d.http_status==200 && d.reply_bytes==strlen(known));
        assert(d.total==188459 && d.normalized==43179 && d.has_normalized);
        assert(!strcmp(d.date,"2026-11-16") && !strcmp(d.source,"OpenToken"));
    }else if(!strcmp(kind,"parser")){
        const char *bad[]={"{}","[]","{\"error\":\"failure\"}","{\"total\":-1}","{\"total\":true}",
            "{\"total\":0.5}","{\"total\":1e309}","{\"total\":9007199254740992}","{\"total\":"};
        token_data_t d={.total=77};
        for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);++i){assert(!parse_stats(bad[i],&d));assert(d.total==77);}
        assert(parse_stats("{\"total\":0}",&d) && d.valid && d.total==0);
        assert(parse_stats("{\"total\":3000000000,\"pct\":500}",&d));
        assert(d.total==UINT64_C(3000000000) && d.pct==100.0f);
        char number[32];format_thousands(d.total,number,sizeof(number));assert(!strcmp(number,"3,000,000,000"));
    }else if(!strcmp(kind,"overflow")){
        token_data_t d={0};char padding[TOKEN_BODY_MAX+8];memset(padding,' ',sizeof(padding)-1);padding[sizeof(padding)-1]=0;
        response_body=known;second_body=padding;assert(!fetch_once(&d));
        assert(d.http_error==ESP_ERR_INVALID_RESPONSE);
        second_body=NULL;init_fail=true;assert(!fetch_once(&d) && d.http_error==ESP_ERR_NO_MEM);
    }else if(!strcmp(kind,"page")){
        ready();assert(!s_visible && lv_obj_has_flag(s_page,LV_OBJ_FLAG_HIDDEN));
        assert(s_chip->x == 36 && s_chip->y == 348 && s_chip->w == 176 && s_chip->h == 32);
        assert(!strcmp(s_chip_lbl->text, "查看用量详情"));
        lv_obj_send_event(s_chip,LV_EVENT_CLICKED,NULL);token_tick(NULL);
        assert(s_visible && !lv_obj_has_flag(s_page,LV_OBJ_FLAG_HIDDEN));
        assert(!strcmp(lv_label_get_text(s_total_lbl),"188,459"));
        assert(strstr(lv_label_get_text(s_total_sub),"含缓存"));
        assert(!strcmp(lv_label_get_text(s_line1_lbl),"不含缓存 4.3万"));
        assert(strstr(lv_label_get_text(s_line2_lbl),"2026-11-16") && strstr(lv_label_get_text(s_line2_lbl),"本机采集"));
        assert(!strcmp(lv_label_get_text(s_state_lbl),"部分统计"));
        assert(!strcmp(lv_label_get_text(s_tool_name[0]),"hermes"));
        assert(!strcmp(lv_label_get_text(s_tool_value[0]),"18.8") && !strcmp(lv_label_get_text(s_tool_unit[0]),"万"));
        assert(strstr(lv_label_get_text(s_reference_lbl),"非余额") && strstr(lv_label_get_text(s_reference_lbl),"50,000,000"));
        lv_obj_send_event(s_page,LV_EVENT_CLICKED,NULL);assert(!s_visible);
        lv_obj_send_event(s_chip,LV_EVENT_CLICKED,NULL);fake_mode=MUSE_MODE_LISTENING;token_tick(NULL);assert(!s_visible);
    }else if(!strcmp(kind,"offline")){
        ready();token_data_t failure={.http_status=503,.http_error=ESP_OK};publish_fetch(&failure,false);
        lv_obj_send_event(s_chip,LV_EVENT_CLICKED,NULL);token_tick(NULL);
        assert(s_data.valid && !s_data.ok && s_data.total==188459);
        assert(!strcmp(lv_label_get_text(s_total_lbl),"188,459"));
        assert(strstr(lv_label_get_text(s_fresh_lbl),"上次记录"));
        s_data=(token_data_t){.http_status=404};++s_version;token_tick(NULL);
        assert(!strcmp(lv_label_get_text(s_total_lbl),"--"));
        assert(strstr(lv_label_get_text(s_line1_lbl),"不能视为0") && strstr(lv_label_get_text(s_fresh_lbl),"404"));
    }else if(!strcmp(kind,"basis")){
        build();token_data_t d;
        assert(parse_stats("{\"total\":17,\"total_normalized\":17,\"scope\":\"today_gateway\",\"source\":\"GatewayUsage\",\"basis\":\"known_usage\"}",&d));
        publish_fetch(&d,true);token_tick(NULL);
        assert(!strstr(lv_label_get_text(s_total_sub),"含缓存"));
        assert(!strstr(lv_label_get_text(s_line1_lbl),"不含缓存") && strstr(lv_label_get_text(s_line1_lbl),"网关已知"));
        strcpy(d.basis,"with_cache");d.has_normalized=false;publish_fetch(&d,true);token_tick(NULL);
        assert(strstr(lv_label_get_text(s_line1_lbl),"未提供"));
        char name[5],value[24];memset(name,0xa5,sizeof(name));
        split_label("工具名字很长  1.2万",name,sizeof(name),value,sizeof(value));
        assert(!strcmp(name,"工") && !strcmp(value,"1.2万"));
    }else if(!strcmp(kind,"console")){
        ready();assert(!muse_token_console("record.status",true));assert(!muse_token_console("token.open",false));
        assert(muse_token_console("token.open",true));assert(s_visible);
        assert(muse_token_console("token.close",true));assert(!s_visible);
    }else if(!strcmp(kind,"small")){
        board_info.width=320;board_info.height=240;build();assert(!s_page);
        assert(muse_token_console("token.open",true));
    }else return 2;
    return 0;
}
'''


class TokenPageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not (CJSON / "cJSON.c").is_file():
            raise unittest.SkipTest("cJSON managed component requires an IDF build")
        cls.temp = tempfile.TemporaryDirectory(prefix="muse-token-page-")
        cls.addClassCleanup(cls.temp.cleanup)
        base = Path(cls.temp.name)
        (base / "freertos").mkdir()
        for name in ("muse_token.c", "muse_token.h", "muse_dashboard_layout.h"):
            (base / name).write_text((MUSE / name).read_text())
        files = {
            "sdkconfig.h": "#define CONFIG_MUSE_HATCH 1\n",
            "lvgl.h": LVGL,
            "esp_err.h": '#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_NO_MEM 1\n#define ESP_ERR_INVALID_RESPONSE 2\nstatic inline const char *esp_err_to_name(esp_err_t e){return e?"ERROR":"ESP_OK";}\n',
            "esp_log.h": '#define ESP_LOGI(tag,...) ((void)(tag))\n#define ESP_LOGW(tag,...) ((void)(tag))\n#define ESP_LOGE(tag,...) ((void)(tag))\n',
            "esp_timer.h": '#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n',
            "esp_http_client.h": HTTP,
            "freertos/FreeRTOS.h": FREERTOS,
            "freertos/task.h": '#include "FreeRTOS.h"\n',
            "freertos/semphr.h": '#include "FreeRTOS.h"\n',
            "muse_board.h": '#pragma once\n#include <stdbool.h>\ntypedef struct {int width,height;bool(*display_lock)(int);void(*display_unlock)(void);} muse_board_t;\nextern const muse_board_t *muse_board;\n',
            "muse_settings.h": '#pragma once\n#include <string.h>\n#define MUSE_HOST_MAX 64\nextern char fake_host[65];\nstatic inline void muse_settings_hatch_host(char*out){strcpy(out,fake_host);}\n',
            "muse_state.h": '#pragma once\nenum {MUSE_MODE_IDLE,MUSE_MODE_LISTENING};\nextern int fake_mode;\nstatic inline int muse_state_mode(float*s){*s=0;return fake_mode;}\nstatic inline void muse_state_poke(void){}\n',
        }
        for name, contents in files.items():
            (base / name).write_text(contents)
        (base / "harness.c").write_text(HARNESS)
        cls.binary = base / "token_page_test"
        result = subprocess.run(shlex.split(os.environ.get("CC", "cc")) + [
            "-std=c11", "-Wall", "-Wextra", "-Werror", "-DCONFIG_MUSE_BOARD_KORVO_1=1",
            "-I", str(base), "-I", str(MUSE), "-I", str(CJSON),
            str(base / "harness.c"), str(CJSON / "cJSON.c"), "-lm", "-o", str(cls.binary),
        ], capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr)

    def case(self, kind):
        result = subprocess.run([str(self.binary), kind], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_source_is_unified_gateway_not_8080(self): self.case("source")
    def test_invalid_json_is_not_zero_and_large_counts_are_safe(self): self.case("parser")
    def test_oversized_response_cannot_publish_partial_json(self): self.case("overflow")
    def test_actual_page_click_callbacks_apply_the_usage_text(self): self.case("page")
    def test_disconnect_retains_value_not_false_zero(self): self.case("offline")
    def test_known_scope_and_missing_breakdown_are_honest(self): self.case("basis")

    def test_console_reports_real_labels_and_visibility(self):
        output = self.case("console")
        objects = [json.loads(line[7:]) for line in output.splitlines() if line.startswith("@token ")]
        self.assertEqual(len(objects), 2)
        self.assertTrue(objects[0]["visible"])
        self.assertFalse(objects[1]["visible"])
        self.assertEqual(objects[0]["total_label"], "188,459")
        self.assertEqual(objects[0]["source"], "OpenToken")
        self.assertEqual(objects[0]["date"], "2026-11-16")
        self.assertIn("4.3万", objects[0]["normalized_label"])
        self.assertFalse(objects[0]["value_hidden"])

    def test_small_board_reports_page_unavailable_safely(self): self.case("small")

    def test_new_chinese_labels_have_glyphs(self):
        font = (MUSE / "muse_font_cjk_16.c").read_text()
        points = set(range(32, 127)) | set(range(36129, 36146))
        for name, start in (("unicode_list_1", 183), ("unicode_list_3", 36148)):
            block = re.search(r"static const uint16_t " + name + r"\[\] = \{(.*?)\};", font, re.S).group(1)
            points.update(start + int(v, 16) for v in re.findall(r"0x([0-9a-fA-F]+)", block))
        labels = "估算已知用量部分统计当日缓存不含日期未提供来源取得不能视为请检查网关连接失败正在重试断中显示上次记录在线刚更新秒前分已累计参考比例非余额明细"
        self.assertEqual(set(labels) - {chr(p) for p in points}, set())


if __name__ == "__main__":
    unittest.main()
