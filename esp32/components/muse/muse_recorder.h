/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

/* Long recordings never own the I2S reader: muse_voice feeds this module. */
typedef enum {
    MUSE_REC_IDLE, MUSE_REC_STARTING, MUSE_REC_RECORDING,
    MUSE_REC_PAUSED, MUSE_REC_STOPPING, MUSE_REC_ERROR,
} muse_rec_state_t;

typedef enum {
    MUSE_REC_START, MUSE_REC_PAUSE, MUSE_REC_RESUME,
    MUSE_REC_STOP, MUSE_REC_MARK, MUSE_REC_SYNC, MUSE_REC_FILES,
} muse_rec_action_t;

typedef struct {
    muse_rec_state_t state;
    bool card_ready;
    uint32_t frames, saved_frames, segments, uploaded, markers, pending;
    uint64_t free_bytes;
    char session[64], directory[96], stage[24], error[96];
} muse_rec_status_t;

#if CONFIG_MUSE_RECORDER
esp_err_t muse_recorder_init(void);
bool muse_recorder_owns_audio(void);
void muse_recorder_capture(const int16_t *pcm, size_t frames);
void muse_recorder_audio_failed(void);
esp_err_t muse_recorder_request(muse_rec_action_t action, const char *label);
void muse_recorder_status(muse_rec_status_t *out);
/* Handles record.* only; always prints a JSON acknowledgement/status. */
bool muse_recorder_console(const char *line, bool whole);
#else
static inline esp_err_t muse_recorder_init(void) { return ESP_OK; }
static inline bool muse_recorder_owns_audio(void) { return false; }
static inline void muse_recorder_capture(const int16_t *pcm, size_t frames) { (void)pcm; (void)frames; }
static inline void muse_recorder_audio_failed(void) {}
static inline esp_err_t muse_recorder_request(muse_rec_action_t action, const char *label)
{ (void)action; (void)label; return ESP_ERR_NOT_SUPPORTED; }
static inline void muse_recorder_status(muse_rec_status_t *out)
{ *out = (muse_rec_status_t){0}; }
static inline bool muse_recorder_console(const char *line, bool whole)
{ (void)line; (void)whole; return false; }
#endif
