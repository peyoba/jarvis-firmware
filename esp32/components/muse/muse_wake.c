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

#include "muse_wake.h"

#include <string.h>

#include "esp_log.h"
#include "sdkconfig.h"

#include "muse_state.h"

#if CONFIG_MUSE_BOARD_KORVO_1

static const char *TAG = "muse_wake";

#include "esp_heap_caps.h"

#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"

#include "muse_audio.h"

static srmodel_list_t *s_models;
static const esp_wn_iface_t *s_iface;
static model_iface_data_t *s_mdl;
/* Chunks of 20 ms to skip: after a trigger, and while IDLE lets the speaker tail
 * die down (it would otherwise score as a false wake). */
#define CHUNKS(ms) ((int)((ms) / 20))

/* wn9 出厂 0.63 是按供应商的录音调的：本机麦克风（30 dB）下，TTS 和正常距离
 * 说话都落在 0.45–0.55，0.63 一次都不响。0.5 实测能醒，安静房间里也没被空调
 * 和键盘误触。 */
#define WAKE_THRESHOLD 0.5f

static int16_t *s_buf;        /* one model frame, ~32 ms */
static int s_chunk;           /* that frame's length in samples */
static size_t s_fill;
static char s_word[48] = "";

/*
 * 模型分区里可能不止一个唤醒词（乐鑫给的现成模型就那么几个），优先挑 Jarvis；
 * 没有就用手上第一个，总比干站着强。
 */
static char *pick_model(void)
{
    char *first = NULL;
    for (int i = 0; i < s_models->num; i++) {
        char *name = s_models->model_name[i];
        if (strncmp(name, "wn", 2) != 0) {
            continue;
        }
        if (strstr(name, "jarvis")) {
            return name;
        }
        if (!first) {
            first = name;
        }
    }
    return first;
}

void muse_wake_start(void)
{
    if (s_mdl) {
        return;
    }
    s_models = esp_srmodel_init("model");
    if (!s_models || s_models->num <= 0) {
        ESP_LOGW(TAG, "model 分区里没有唤醒词模型，唤醒词功能关着");
        return;
    }
    char *name = pick_model();
    s_iface = name ? esp_wn_handle_from_name(name) : NULL;
    if (!s_iface) {
        ESP_LOGW(TAG, "没有能用的 WakeNet 模型");
        return;
    }
    ESP_LOGI(TAG, "wake alloc: free int %u, largest %u before create",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    s_mdl = s_iface->create(name, DET_MODE_90);
    ESP_LOGI(TAG, "wake alloc: free int %u, largest %u after create (%p)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), s_mdl);
    if (!s_mdl) {
        ESP_LOGE(TAG, "WakeNet 起不来（内存不够？）");
        return;
    }
    s_chunk = s_iface->get_samp_chunksize(s_mdl);
    int rate = s_iface->get_samp_rate(s_mdl);
    if (s_chunk <= 0 || s_chunk > 4096 || rate != MUSE_AUDIO_RATE) {
        ESP_LOGE(TAG, "模型对不上：%d 帧一遍，%d Hz", s_chunk, rate);
        s_iface->destroy(s_mdl);
        s_mdl = NULL;
        return;
    }
    s_buf = heap_caps_malloc((size_t)s_chunk * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_buf) {
        ESP_LOGE(TAG, "没有内存给唤醒词缓冲");
        s_iface->destroy(s_mdl);
        s_mdl = NULL;
        return;
    }
    char *word = s_iface->get_word_name(s_mdl, 1);
    if (word) {
        strlcpy(s_word, word, sizeof(s_word));
    }
    s_iface->set_det_threshold(s_mdl, WAKE_THRESHOLD, 1);
    ESP_LOGI(TAG, "唤醒词就位：%s（%s，%d 帧一遍，%d Hz，阈值 %.2f）", s_word[0] ? s_word : "?",
             name, s_chunk, rate, (double)s_iface->get_det_threshold(s_mdl, 1));
}

static int s_skip;

bool muse_wake_feed(const int16_t *pcm, size_t frames)
{
    if (!s_mdl || !pcm || !frames) {
        return false;
    }
    /* 只有待机时才听：录音、放音、设置页都不该把机器叫醒。 */
    if (muse_state_mode(NULL) != MUSE_MODE_IDLE) {
        s_fill = 0;
        s_skip = CHUNKS(600);   /* just left a louder mode: ignore its tail */
        return false;
    }
    if (s_skip > 0) {
        s_skip--;
        s_fill = 0;
        return false;
    }
    while (frames > 0) {
        size_t room = (size_t)s_chunk - s_fill;
        size_t n = frames < room ? frames : room;
        memcpy(s_buf + s_fill, pcm, n * sizeof(int16_t));
        s_fill += n;
        pcm += n;
        frames -= n;
        if (s_fill < (size_t)s_chunk) {
            break;   /* 还没凑够一帧，等下一批 */
        }
        s_fill = 0;
        if (s_iface->detect(s_mdl, s_buf) == WAKENET_DETECTED) {
            ESP_LOGI(TAG, "听到「%s」", s_word[0] ? s_word : "唤醒词");
            /* clean() faults inside this wn9 model (dl_convq_queue_bzero), so a
             * short mute stands in: the tail must not trigger again, and the
             * caller leaves IDLE to record anyway. */
            s_fill = 0;
            s_skip = CHUNKS(500);
            return true;
        }
    }
    return false;
}

const char *muse_wake_word(void)
{
    return s_word;
}

#else /* !CONFIG_MUSE_BOARD_KORVO_1: 别的板子没有模型分区，功能关着。 */

void muse_wake_start(void)
{
}

bool muse_wake_feed(const int16_t *pcm, size_t frames)
{
    (void)pcm;
    (void)frames;
    return false;
}

const char *muse_wake_word(void)
{
    return "";
}

#endif
