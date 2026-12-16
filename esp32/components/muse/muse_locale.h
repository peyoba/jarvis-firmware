/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

/* The Korvo firmware ships a Simplified Chinese interface. Wire values and
 * the default copy for other supported boards are intentionally unchanged. */
#if defined(CONFIG_MUSE_BOARD_KORVO_1) && CONFIG_MUSE_BOARD_KORVO_1
#define MUSE_SCREEN_ZH 1
#define MUSE_ZH(en, zh) (zh)
#define MUSE_ZH_FONT(font) (&muse_font_cjk_16)
#else
#define MUSE_SCREEN_ZH 0
#define MUSE_ZH(en, zh) (en)
#define MUSE_ZH_FONT(font) (font)
#endif
