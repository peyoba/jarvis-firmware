/*
 * 待机状态页：轮询网关的 /status?summary=1，把时钟、天气、用量写在屏幕下方。
 *
 * 板子没有对时，时间也从网关的同一份 JSON 里拿，省一次 SNTP；网关不通就显示
 * 「网关离线 · 正在重连」，恢复后自动接上。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void idle_status_start(void);

#ifdef __cplusplus
}
#endif
