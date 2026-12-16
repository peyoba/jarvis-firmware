/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <string.h>
#include "muse_dashboard_layout.h"

typedef struct {
    bool independent;
    int x, y, width, lines;
} muse_idle_layout_t;

/* A wide screen separates weather and Token cards from the recorder lane. */
static inline muse_idle_layout_t muse_idle_layout(int width, int height)
{
    muse_dashboard_layout_t d = muse_dashboard_layout(width, height);
    if (!d.enabled) return (muse_idle_layout_t){ .x = 16, .y = 70, .width = 224, .lines = 4 };
    return (muse_idle_layout_t){ .independent = d.enabled,
        .x = d.weather.x + 12, .y = d.weather.y + 40,
        .width = d.weather.w - 24,
        .lines = height >= 460 ? 3 : 2 };
}

/* Wide weather text is clock, summary, then the full attribution. */
static inline const char *muse_idle_split_weather_credit(char *text)
{
    char *summary = strchr(text, '\n');
    char *separator = summary ? strchr(summary + 1, '\n') : NULL;
    if (!separator) return NULL;
    *separator = '\0';
    return separator[1] ? separator + 1 : NULL;
}

static inline bool muse_idle_visible(bool has_text, bool idle, bool has_caption,
                                     bool independent)
{
    return has_text && idle && (independent || !has_caption);
}
