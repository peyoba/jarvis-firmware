/*
 * Copyright (c) 2026 Jarvis / Muse Dual-Mode Client
 * Token usage screen: polls the unified Jarvis gateway and displays
 * known usage with its date, source and cache basis on a full-screen page.
 */

#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the background poller. Safe before Wi-Fi is up: it retries. */
void muse_token_start(void);

/* Asks the poller to fetch now instead of at its next tick. */
void muse_token_request_refresh(void);

/* Builds the page and the face's TOKEN chip under `face`. Display lock held. */
void muse_token_ui_build(lv_obj_t *face);

/* True while the page covers the face. */
bool muse_token_ui_visible(void);

/* Local serial page diagnostics: token.open/close/refresh/status; aggregate-only. */
bool muse_token_console(const char *line, bool whole);

#ifdef __cplusplus
}
#endif
