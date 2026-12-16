/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * Bring up the display and build the UI: the avatar on the first tile,
 * settings one swipe to the left. Also owns screen sleep and brightness.
 */
esp_err_t muse_ui_start(void);

/* From any task: the screen has gone dark for sleep (and not yet woken). */
bool muse_ui_dark(void);

/* The functions below run in the LVGL task (or with the display lock held). */

/* Slide back to the face (e.g. when a talk starts). */
void muse_ui_show_face(void);

/* 输入模式变化后刷新板端标签；可从任意任务调用，内部加显示锁。 */
void muse_ui_refresh_mode(void);
/* Settings sub-pages turn off the tile swipe so they can use horizontal gestures. */
void muse_ui_set_swipe_enabled(bool enabled);
/* 触摸板双击面部空白处：静音 / 恢复。 */
void muse_ui_toggle_mute(void);
/* 取走待机页的上/下滑请求：+1 下一页，-1 上一页，0 没动。 */
int muse_ui_idle_swipe(void);
/* Temporarily applies a brightness while a slider is dragged. */
void muse_ui_preview_brightness(int pct);

/*
 * display.draw_url, from any task. An image covers the face until a tap, a
 * talk, the menu or muse_ui_image_hide(). Pixels are RGB565, high byte first.
 * The size is false without PSRAM for the image or before the UI is up.
 */
bool muse_ui_image_size(int *w, int *h);
bool muse_ui_image_draw(int x, int y, int w, int h, const uint16_t *pixels);
void muse_ui_image_hide(void);
/* Watcher camera mode: shows an on-screen shutter hint over the live image. */
void muse_ui_camera_hint(bool visible);

/*
 * 待机状态页，from any task：时钟 / 天气 / 用量。宽屏独立区域可与错误字幕并存；
 * 窄屏继续在空闲且无字幕时显示。line1 为空即撤掉；line2 可含换行或为 NULL。
 */
void muse_ui_idle_set(const char *line1, const char *line2);

/* Bench testing, from any task: streams the screen over USB serial. */
void muse_ui_request_snapshot(void);
/* 板凳自检，from any task：`>gesture=tap|up|down|ptt|pttlong` 喂一串假触摸点，
 * 手上没摸屏也能验双击静音、待机页上/下滑和底部说话键（短按只劝「按住」，
 * 长按真开录）。`>gesture=watch` 反过来：真手指按下时把驱动算出来的坐标打一行；
 * `>gesture=log` 把最近八次按下的坐标（真假点都记）倒出来，摸完再问它，
 * 就能定 GT1151 的方向有没有 swap/镜像。 */
void muse_ui_bench_touch(const char *what);
