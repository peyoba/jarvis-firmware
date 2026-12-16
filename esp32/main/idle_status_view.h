/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    bool online;
    char clock[8];
    char date[11];
    char weather[144];  /* Opt-in /idle?weather=2: up to 143 UTF-8 bytes plus NUL. */
    char tokens[24];
    char tokens_norm[24];
    char source[24];
    char scope[24];
    char health[16];
    char basis[17];
    int turns;
} idle_status_info_t;

static inline void idle_status_copy(char *out, size_t cap, const char *text)
{
    if (!cap) return;
    size_t len = strlen(text);
    if (len >= cap) len = cap - 1;
    memcpy(out, text, len);
    out[len] = 0;
}

/* Missing fields may retain a value only for the same date and statistical view.
 * In particular a new day's empty response cannot resurrect yesterday's Tokens. */
static inline void idle_status_keep_missing(const idle_status_info_t *old, idle_status_info_t *next)
{
    bool same_day = !old->date[0] || !next->date[0] || !strcmp(old->date, next->date);
    bool same_view = same_day
        && (!old->scope[0] || !next->scope[0] || !strcmp(old->scope, next->scope))
        && (!old->basis[0] || !next->basis[0] || !strcmp(old->basis, next->basis));
    if (!next->date[0]) idle_status_copy(next->date, sizeof(next->date), old->date);
    if (same_day) {
        if (!next->clock[0]) idle_status_copy(next->clock, sizeof(next->clock), old->clock);
        if (!next->weather[0]) idle_status_copy(next->weather, sizeof(next->weather), old->weather);
    }
    if (same_view) {
        if (!next->tokens[0]) idle_status_copy(next->tokens, sizeof(next->tokens), old->tokens);
        if (!next->tokens_norm[0]) idle_status_copy(next->tokens_norm, sizeof(next->tokens_norm), old->tokens_norm);
        if (!next->source[0]) idle_status_copy(next->source, sizeof(next->source), old->source);
        if (!next->scope[0]) idle_status_copy(next->scope, sizeof(next->scope), old->scope);
        if (!next->health[0]) idle_status_copy(next->health, sizeof(next->health), old->health);
        if (!next->basis[0]) idle_status_copy(next->basis, sizeof(next->basis), old->basis);
    }
}

static inline void idle_status_format(const idle_status_info_t *info, bool independent, int page,
                                      char *line1, size_t cap1, char *line2, size_t cap2)
{
    if (info->clock[0] && info->weather[0]) {
        snprintf(line1, cap1, independent ? "%s\n%s" : "%s  %s", info->clock, info->weather);
    } else if (info->clock[0]) {
        idle_status_copy(line1, cap1, info->clock);
    } else {
        idle_status_copy(line1, cap1, info->online ? "网关在线" : "网关离线 · 正在重连");
    }

    bool tools = !strcmp(info->scope, "today_tools");
    bool with_cache = tools && !strcmp(info->basis, "with_cache");
    bool normalized = with_cache && info->tokens_norm[0] && ((page % 3 + 3) % 3 == 1);
    const char *value = normalized ? info->tokens_norm : info->tokens;
    const char *metric = with_cache ? (normalized ? "非缓存" : "含缓存")
        : (!strcmp(info->scope, "gateway_session") ? "会话"
           : (!strcmp(info->source, "LocalEstimator") ? "估算" : "已知"));
#if defined(CONFIG_MUSE_BOARD_KORVO_1) && CONFIG_MUSE_BOARD_KORVO_1
    const char *source = tools ? "本机采集" : "网关";
    const char *daily_format = "%s 词元 %s\n%s %s%s";
#else
    const char *source = tools ? "OpenToken" : "Aistone";
    const char *daily_format = "%s Token %s\n%s %s%s";
#endif
    const char *health = !info->online ? " · 离线"
        : (!strcmp(info->health, "stale") ? " · 缓存"
           : (!strcmp(info->health, "partial") ? " · 部分"
              : (!strcmp(info->health, "degraded") ? " · 未同步" : "")));
    const char *day = strlen(info->date) == 10 ? info->date + 5 : "--";

    if (independent) {
        /* Always retain the dated Token row, even on the online/turns page or
         * while reconnecting. The extra line fits the separate four-line area. */
        snprintf(line2, cap2, daily_format, day, value[0] ? value : "--", source, metric, health);
    } else if ((page % 3 + 3) % 3 == 2 && info->online) {
        snprintf(line2, cap2, "在线 · 对话 %d 轮", info->turns);
    } else {
        snprintf(line2, cap2, "%s %s %s%s", day, metric, value[0] ? value : "--", health);
    }
}
