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
#include <stddef.h>
#include <stdint.h>

/*
 * 唤醒词（Korvo-1）：待机时把麦克风数据喂给乐鑫 esp-sr 的 WakeNet，听到唤醒词
 * 就报一声。模型装在独立的 model 分区里（partitions_muse.csv）。
 *
 * 只在 MUSE_MODE_IDLE 下工作：录音、播放、来电铃声都不该把机器叫醒。
 * 其它板子编进来是空实现，调用方不用加条件。
 */
void muse_wake_start(void);

/* 喂 16 kHz 单声道 PCM；返回 true 表示这一批数据里听到了唤醒词。 */
bool muse_wake_feed(const int16_t *pcm, size_t frames);

/* 唤醒词的名字（"Jarvis" 之类），没装模型时是空串，给日志和界面用。 */
const char *muse_wake_word(void);
