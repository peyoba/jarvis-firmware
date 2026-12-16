/*
 * 屏上图文推送：轮询网关的 /screen，有图就交给 image_fetch 下载并画到屏幕上。
 *
 * 网关侧（gateway/screen_push.py）画好 JPEG、把 URL 放进只有一格的队列；这里每 3 秒
 * 问一次，取到就显示。图会盖住表情，点一下屏幕（或用完一轮对话）就回到表情。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void screen_push_start(void);

#ifdef __cplusplus
}
#endif
