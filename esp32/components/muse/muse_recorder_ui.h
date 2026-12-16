/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "sdkconfig.h"
#include "lvgl.h"
#if CONFIG_MUSE_RECORDER
void muse_recorder_ui_build(lv_obj_t *face);
bool muse_recorder_ui_hit(lv_obj_t *object);
#else
static inline void muse_recorder_ui_build(lv_obj_t *face) { (void)face; }
static inline bool muse_recorder_ui_hit(lv_obj_t *object) { (void)object; return false; }
#endif
