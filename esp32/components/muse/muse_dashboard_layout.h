/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>

typedef struct { int x, y, w, h; } muse_dashboard_rect_t;
typedef struct {
    bool enabled;
    int avatar_px, ring_px;
    muse_dashboard_rect_t weather, tokens, token_button, recorder;
} muse_dashboard_layout_t;

static inline bool muse_dashboard_weather_detail(int width, int height)
{
    return width >= 800 && height >= 480 && width > height;
}

/* A symmetric landscape dashboard. The middle lane belongs to the avatar,
 * captions and PTT; side cards never cover it. Small/portrait screens keep
 * their existing layout and interaction policy. */
static inline muse_dashboard_layout_t muse_dashboard_layout(int width, int height)
{
    muse_dashboard_layout_t l = {0};
    l.enabled = width >= 640 && height >= 400 && width > height;
    if (!l.enabled) return l;
    l.avatar_px = height < 460 ? 192 : (width >= 720 ? 320 : 256);
    l.ring_px = l.avatar_px + 16;
    int column = (width - l.avatar_px - 80) / 2;
    if (column > 224) column = 224;
    int top = height >= 460 ? 88 : 72;
    int weather_h = height >= 460 ? 116 : 104;
    int token_h = height >= 460 ? 168 : 152;
    l.weather = (muse_dashboard_rect_t){24, top, column, weather_h};
    l.tokens = (muse_dashboard_rect_t){24, top + weather_h + 20, column, token_h};
    l.token_button = (muse_dashboard_rect_t){36, l.tokens.y + token_h - 44, column - 24, 32};
    l.recorder = (muse_dashboard_rect_t){width - 24 - column, top, column,
                                        weather_h + 20 + token_h};
    return l;
}
