/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define MUSE_REC_RATE 16000u
#define MUSE_REC_MAX_FRAMES (MUSE_REC_RATE * 6u * 3600u)
#define MUSE_REC_META_BYTES 256u
#define MUSE_REC_CLOSED 1u
#define MUSE_REC_SYNCED 2u
#define MUSE_REC_RECOVERED 4u
#define MUSE_REC_FAILED 8u

typedef struct {
    uint32_t generation;
    uint32_t frames;
    uint32_t segments;
    uint32_t next_upload;
    uint32_t marker_count;
    uint32_t markers_uploaded;
    uint32_t flags;
    uint64_t created_unix_ms;
    char session[64];
    char error[96];
} muse_rec_meta_t;

uint32_t muse_rec_crc32(const void *data, size_t size);
bool muse_rec_session_valid(const char *session);
bool muse_rec_wav_header(uint8_t out[44], uint32_t frames);
bool muse_rec_meta_encode(uint8_t out[MUSE_REC_META_BYTES], const muse_rec_meta_t *meta);
bool muse_rec_meta_decode(const uint8_t in[MUSE_REC_META_BYTES], muse_rec_meta_t *meta);
/* Caller serializes file operations. An interrupted inactive slot leaves the other valid. */
int muse_rec_meta_load(const char *directory, muse_rec_meta_t *meta);
int muse_rec_meta_save(const char *directory, muse_rec_meta_t *meta);
/* Header checkpoints remain repairable from actual file length after a power loss. */
int muse_rec_wav_checkpoint(FILE *file, uint32_t frames);
int muse_rec_wav_recover(const char *path, uint32_t *frames);
/* Validates the entire numbered WAV sequence before publishing totals.
 * Outputs stay unchanged on failure; durable journal counts are minimums. */
int muse_rec_wav_scan(const char *directory, uint32_t part_frames,
                      uint32_t committed_frames, uint32_t committed_segments,
                      uint32_t *frames, uint32_t *segments);
