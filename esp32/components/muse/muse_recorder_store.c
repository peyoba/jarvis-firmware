/* SPDX-License-Identifier: Apache-2.0 */
#include "muse_recorder_store.h"
#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define REC_MAGIC 0x4245414eu
#define REC_VERSION 1u

static void put32(uint8_t *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(n >> (8u * i));
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint32_t muse_rec_crc32(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint32_t crc = UINT32_MAX;
    while (size--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
bool muse_rec_session_valid(const char *s)
{
    if (!s || !*s) return false;
    size_t n = 0;
    for (; *s; ++s, ++n) {
        if (n >= 63 || !((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
                         (*s >= '0' && *s <= '9') || *s == '-' || *s == '_')) return false;
    }
    return true;
}
bool muse_rec_wav_header(uint8_t out[44], uint32_t frames)
{
    if (!out || frames > MUSE_REC_MAX_FRAMES) return false;
    memset(out, 0, 44);
    memcpy(out, "RIFF", 4); put32(out + 4, 36u + frames * 2u);
    memcpy(out + 8, "WAVEfmt ", 8); put32(out + 16, 16);
    out[20] = 1; out[22] = 1;
    put32(out + 24, MUSE_REC_RATE); put32(out + 28, MUSE_REC_RATE * 2u);
    out[32] = 2; out[34] = 16;
    memcpy(out + 36, "data", 4); put32(out + 40, frames * 2u);
    return true;
}
static bool meta_valid(const muse_rec_meta_t *m)
{
    return m && muse_rec_session_valid(m->session) && m->frames <= MUSE_REC_MAX_FRAMES &&
           m->next_upload <= m->segments && m->markers_uploaded <= m->marker_count &&
           !(m->flags & ~(MUSE_REC_CLOSED | MUSE_REC_SYNCED | MUSE_REC_RECOVERED | MUSE_REC_FAILED)) &&
           (!(m->flags & MUSE_REC_SYNCED) || ((m->flags & MUSE_REC_CLOSED) && m->next_upload == m->segments));
}
bool muse_rec_meta_encode(uint8_t out[MUSE_REC_META_BYTES], const muse_rec_meta_t *m)
{
    if (!out || !meta_valid(m)) return false;
    memset(out, 0, MUSE_REC_META_BYTES);
    put32(out, REC_MAGIC); put32(out + 4, REC_VERSION); put32(out + 8, m->generation);
    put32(out + 12, m->frames); put32(out + 16, m->segments); put32(out + 20, m->next_upload);
    put32(out + 24, m->marker_count); put32(out + 28, m->markers_uploaded); put32(out + 32, m->flags);
    put32(out + 36, MUSE_REC_RATE); put32(out + 40, (uint32_t)m->created_unix_ms);
    put32(out + 44, (uint32_t)(m->created_unix_ms >> 32));
    memcpy(out + 48, m->session, strlen(m->session));
    size_t error_len = 0;
    while (error_len < sizeof(m->error) - 1 && m->error[error_len]) ++error_len;
    memcpy(out + 112, m->error, error_len);
    put32(out + 252, muse_rec_crc32(out, 252));
    return true;
}
bool muse_rec_meta_decode(const uint8_t in[MUSE_REC_META_BYTES], muse_rec_meta_t *m)
{
    if (!in || !m || get32(in) != REC_MAGIC || get32(in + 4) != REC_VERSION ||
        get32(in + 36) != MUSE_REC_RATE || get32(in + 252) != muse_rec_crc32(in, 252)) return false;
    if (!memchr(in + 48, 0, 64)) return false;
    memset(m, 0, sizeof(*m));
    m->generation = get32(in + 8); m->frames = get32(in + 12); m->segments = get32(in + 16);
    m->next_upload = get32(in + 20); m->marker_count = get32(in + 24);
    m->markers_uploaded = get32(in + 28); m->flags = get32(in + 32);
    m->created_unix_ms = get32(in + 40) | ((uint64_t)get32(in + 44) << 32);
    memcpy(m->session, in + 48, 64); memcpy(m->error, in + 112, 95);
    return meta_valid(m);
}
static int slot_path(char out[256], const char *directory, unsigned slot)
{
    int n = snprintf(out, 256, "%s/STATE%u.BIN", directory, slot);
    return n > 0 && n < 256 ? 0 : ENAMETOOLONG;
}
int muse_rec_meta_load(const char *directory, muse_rec_meta_t *meta)
{
    if (!directory || !meta) return EINVAL;
    bool found = false;
    for (unsigned slot = 0; slot < 2; ++slot) {
        char path[256]; uint8_t raw[MUSE_REC_META_BYTES]; muse_rec_meta_t current;
        int err = slot_path(path, directory, slot);
        if (err) return err;
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        size_t n = fread(raw, 1, sizeof(raw), f); int extra = fgetc(f); fclose(f);
        if (n != sizeof(raw) || extra != EOF || !muse_rec_meta_decode(raw, &current)) continue;
        if (!found || (int32_t)(current.generation - meta->generation) > 0) {
            *meta = current; found = true;
        }
    }
    return found ? 0 : ENOENT;
}
static int durable_file(FILE *f)
{
    if (fflush(f)) return errno ? errno : EIO;
    if (fsync(fileno(f))) return errno ? errno : EIO;
    return 0;
}
int muse_rec_meta_save(const char *directory, muse_rec_meta_t *meta)
{
    if (!directory || !meta) return EINVAL;
    muse_rec_meta_t next = *meta;
    ++next.generation;
    uint8_t raw[MUSE_REC_META_BYTES]; char path[256];
    if (!muse_rec_meta_encode(raw, &next)) return EINVAL;
    int err = slot_path(path, directory, next.generation & 1u);
    if (err) return err;
    FILE *f = fopen(path, "wb");
    if (!f) return errno ? errno : EIO;
    if (fwrite(raw, 1, sizeof(raw), f) != sizeof(raw)) err = errno ? errno : EIO;
    else err = durable_file(f);
    if (fclose(f) && !err) err = errno ? errno : EIO;
    if (!err) *meta = next;
    return err;
}
int muse_rec_wav_checkpoint(FILE *f, uint32_t frames)
{
    uint8_t header[44];
    if (!f || !muse_rec_wav_header(header, frames)) return EINVAL;
    if (fseek(f, 0, SEEK_SET) || fwrite(header, 1, sizeof(header), f) != sizeof(header)) return errno ? errno : EIO;
    int err = durable_file(f);
    if (fseek(f, 0, SEEK_END) && !err) err = errno ? errno : EIO;
    return err;
}
int muse_rec_wav_recover(const char *path, uint32_t *frames)
{
    if (!path || !frames) return EINVAL;
    struct stat st;
    if (stat(path, &st)) return errno ? errno : EIO;
    if (st.st_size < 44 || (uint64_t)(st.st_size - 44) / 2u > MUSE_REC_MAX_FRAMES) return EINVAL;
    FILE *f = fopen(path, "r+b");
    if (!f) return errno ? errno : EIO;
    uint8_t old[44]; int err = 0;
    if (fread(old, 1, sizeof(old), f) != sizeof(old) || memcmp(old, "RIFF", 4) ||
        memcmp(old + 8, "WAVEfmt ", 8) || get32(old + 16) != 16 || old[20] != 1 ||
        old[21] || old[22] != 1 || old[23] || get32(old + 24) != MUSE_REC_RATE ||
        old[32] != 2 || old[33] || old[34] != 16 || old[35] || memcmp(old + 36, "data", 4)) err = EINVAL;
    uint32_t count = (uint32_t)((uint64_t)(st.st_size - 44) / 2u);
    if (!err && ftruncate(fileno(f), (off_t)(44u + count * 2u))) err = errno ? errno : EIO;
    if (!err) err = muse_rec_wav_checkpoint(f, count);
    if (fclose(f) && !err) err = errno ? errno : EIO;
    if (!err) *frames = count;
    return err;
}

int muse_rec_wav_scan(const char *directory, uint32_t part_frames,
                      uint32_t committed_frames, uint32_t committed_segments,
                      uint32_t *frames, uint32_t *segments)
{
    if (!directory || !frames || !segments || !part_frames || part_frames > MUSE_REC_MAX_FRAMES ||
        committed_frames > MUSE_REC_MAX_FRAMES || committed_segments > MUSE_REC_MAX_FRAMES / part_frames + 1u) return EINVAL;
    uint32_t total = 0, count = 0;
    for (uint32_t seq = 0; seq <= MUSE_REC_MAX_FRAMES / part_frames; ++seq) {
        char path[256];
        int n = snprintf(path, sizeof(path), "%s/%04" PRIu32 ".WAV", directory, seq);
        if (n < 0 || n >= (int)sizeof(path)) return ENAMETOOLONG;
        struct stat st;
        if (stat(path, &st)) {
            if (errno != ENOENT || seq < committed_segments) return errno ? errno : EIO;
            break;
        }
        if (!S_ISREG(st.st_mode) || st.st_size < 44 || (uint64_t)(st.st_size - 44) > (uint64_t)part_frames * 2u + 1u) return EINVAL;
        uint32_t part = 0;
        int err = muse_rec_wav_recover(path, &part);
        if (err) return err;
        if (!part) break;
        if (part > part_frames || total > MUSE_REC_MAX_FRAMES - part) return EINVAL;
        total += part;
        ++count;
    }
    if (count < committed_segments || total < committed_frames) return EIO;
    *frames = total;
    *segments = count;
    return 0;
}
