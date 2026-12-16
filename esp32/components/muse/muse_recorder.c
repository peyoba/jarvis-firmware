/* SPDX-License-Identifier: Apache-2.0 */
/* Local-first recorder. Korvo SD pin map follows Espressif's Apache-2.0 BSP. */
#include "muse_recorder.h"
#include "muse_recorder_store.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

#include "muse_gateway.h"
#include "muse_mem.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_wifi.h"

#define MOUNT "/sdcard"
#define ROOT MOUNT "/BEANS"
#define PART_FRAMES (MUSE_REC_RATE * 30u)
#define CHECKPOINT_FRAMES (MUSE_REC_RATE * 5u)
#define PCM_BUFFER_BYTES (256u * 1024u)
#define IO_BYTES 8192u
#define RESPONSE_BYTES 16384u
#define RESERVE_BYTES (2u * 1024u * 1024u)

static const char *TAG = "muse_recorder";
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static muse_rec_status_t s_view;
static QueueHandle_t s_commands;
static SemaphoreHandle_t s_files;
static SemaphoreHandle_t s_control;
static StreamBufferHandle_t s_pcm;
static StaticStreamBuffer_t s_pcm_control;
static sdmmc_card_t *s_card;
static volatile bool s_scan_ready, s_sync_now;
static bool s_initialized, s_pause_pending, s_write_failed;
static uint8_t *s_io_buffer;
static unsigned s_feeding;
static char s_capture_error[96];

/* Only writer_task mutates the active session and its handles. */
static muse_rec_meta_t s_meta;
static char s_dir[96];
static FILE *s_wav;
static uint32_t s_part_frames, s_checkpoint, s_ui_frames;

typedef struct {
    muse_rec_action_t action;
    uint32_t at_frames;
    char label[64];
} rec_command_t;

static void io_lock(void) { xSemaphoreTake(s_files, portMAX_DELAY); }
static void io_unlock(void) { xSemaphoreGive(s_files); }

void muse_recorder_status(muse_rec_status_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_view;
    portEXIT_CRITICAL(&s_mux);
}

bool muse_recorder_owns_audio(void)
{
    muse_rec_status_t v;
    muse_recorder_status(&v);
    return v.state >= MUSE_REC_STARTING && v.state <= MUSE_REC_STOPPING;
}

static void state_set(muse_rec_state_t state, const char *stage, const char *error)
{
    portENTER_CRITICAL(&s_mux);
    s_view.state = state;
    strlcpy(s_view.stage, stage, sizeof(s_view.stage));
    if (error) strlcpy(s_view.error, error, sizeof(s_view.error));
    portEXIT_CRITICAL(&s_mux);
}

static void view_meta(const char *dir, const muse_rec_meta_t *m, const char *stage)
{
    portENTER_CRITICAL(&s_mux);
    if (!strcmp(s_view.session, m->session)) {
        s_view.saved_frames = m->frames;
        s_view.segments = m->segments;
        s_view.uploaded = m->next_upload;
        s_view.markers = m->marker_count;
        strlcpy(s_view.directory, dir, sizeof(s_view.directory));
        if (stage) strlcpy(s_view.stage, stage, sizeof(s_view.stage));
        if (m->error[0]) strlcpy(s_view.error, m->error, sizeof(s_view.error));
        else if (stage) s_view.error[0] = 0;
    }
    portEXIT_CRITICAL(&s_mux);
}

static void free_space(void)
{
    uint64_t total = 0, free_bytes = 0;
    io_lock();
    esp_err_t err = esp_vfs_fat_info(MOUNT, &total, &free_bytes);
    io_unlock();
    portENTER_CRITICAL(&s_mux);
    s_view.free_bytes = err == ESP_OK ? free_bytes : 0;
    portEXIT_CRITICAL(&s_mux);
}

static int meta_save(const char *dir, muse_rec_meta_t *m)
{
    io_lock();
    int err = muse_rec_meta_save(dir, m);
    io_unlock();
    return err;
}

static void part_path(char out[160], const char *dir, uint32_t seq)
{
    snprintf(out, 160, "%s/%04" PRIu32 ".WAV", dir, seq);
}

static bool bean_directory(const char *name)
{
    /* 8.3-compatible local directories; session IDs live in the journal. */
    if (strlen(name) != 8 || name[0] != 'B') return false;
    for (unsigned i = 1; i < 8; ++i) {
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'A' && name[i] <= 'F'))) return false;
    }
    return true;
}

static esp_err_t mount_card(void)
{
    if (s_card) return ESP_OK;
    /* Korvo: D0..D3=20..23, CLK=24, CMD=25, active-low SD power=39. */
    gpio_config_t power = {
        .pin_bit_mask = 1ULL << GPIO_NUM_39, .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&power);
    if (err != ESP_OK) return err;
    gpio_set_level(GPIO_NUM_39, 0);
    vTaskDelay(pdMS_TO_TICKS(30));
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;
    host.flags &= ~(SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_8BIT);
    host.flags |= SDMMC_HOST_FLAG_4BIT;
    host.unaligned_multi_block_rw_max_chunk_size = 8;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
#ifdef CONFIG_SOC_SDMMC_USE_GPIO_MATRIX
    slot.clk = GPIO_NUM_24; slot.cmd = GPIO_NUM_25;
    slot.d0 = GPIO_NUM_20; slot.d1 = GPIO_NUM_21;
    slot.d2 = GPIO_NUM_22; slot.d3 = GPIO_NUM_23;
#endif
    esp_vfs_fat_sdmmc_mount_config_t cfg = {
        .format_if_mount_failed = false, .max_files = 10,
        .allocation_unit_size = 16 * 1024,
    };
    io_lock();
    err = esp_vfs_fat_sdmmc_mount(MOUNT, &host, &slot, &cfg, &s_card);
    if (err == ESP_OK && mkdir(ROOT, 0700) && errno != EEXIST) err = ESP_FAIL;
    struct stat st;
    if (err == ESP_OK && (stat(ROOT, &st) || !S_ISDIR(st.st_mode))) err = ESP_FAIL;
    if (err != ESP_OK && s_card) {
        esp_vfs_fat_sdcard_unmount(MOUNT, s_card);
        s_card = NULL;
    }
    io_unlock();
    portENTER_CRITICAL(&s_mux);
    s_view.card_ready = err == ESP_OK;
    portEXIT_CRITICAL(&s_mux);
    if (err == ESP_OK) {
        free_space();
        ESP_LOGI(TAG, "TF mounted at %s; no automatic formatting or deletion", MOUNT);
        sdmmc_card_print_info(stdout, s_card);
    } else {
        ESP_LOGW(TAG, "TF mount failed: %s; insert a FAT-formatted card (not formatted by firmware)", esp_err_to_name(err));
    }
    return err;
}

/* Repairs only our own session files, never unrelated card contents. */
static int recover_session(const char *dir, muse_rec_meta_t *m)
{
    uint32_t frames = 0, segments = 0, count = 0;
    char path[160];
    io_lock();
    int err = muse_rec_wav_scan(dir, PART_FRAMES, m->frames, m->segments, &frames, &segments);
    if (err) {
        io_unlock();
        ESP_LOGW(TAG, "recovery of %s deferred (%d); no prefix/journal/markers committed", m->session, err);
        return err;
    }
    snprintf(path, sizeof(path), "%s/MARKS.JL", dir);
    FILE *marks = fopen(path, "r+b");
    if (!marks && (errno != ENOENT || m->marker_count)) err = errno ? errno : EIO;
    if (marks) {
        char line[512]; long good = 0;
        bool torn_tail = false;
        while (fgets(line, sizeof(line), marks)) {
            size_t len = strlen(line);
            if (!len || line[len - 1] != '\n') { torn_tail = true; break; }
            cJSON *j = cJSON_Parse(line);
            cJSON *at = j ? cJSON_GetObjectItemCaseSensitive(j, "at_ms") : NULL;
            cJSON *label = j ? cJSON_GetObjectItemCaseSensitive(j, "label") : NULL;
            /* A complete marker can outlive an unflushed audio tail. Preserve
             * it, even if its position is beyond the recovered audio length. */
            bool valid = cJSON_IsNumber(at) && at->valuedouble >= 0 &&
                         at->valuedouble <= MUSE_REC_MAX_FRAMES / 16u &&
                         at->valuedouble == (double)(uint32_t)at->valuedouble &&
                         (!label || cJSON_IsString(label));
            cJSON_Delete(j);
            if (!valid) { err = EINVAL; break; }
            good = ftell(marks); ++count;
        }
        if (ferror(marks) || count < m->marker_count) err = EIO;
        if (!err && torn_tail && ftruncate(fileno(marks), good)) err = errno ? errno : EIO;
        if (!err && fsync(fileno(marks))) err = errno ? errno : EIO;
        if (fclose(marks) && !err) err = errno ? errno : EIO;
    }
    if (!err) {
        muse_rec_meta_t next = *m;
        next.frames = frames; next.segments = segments; next.marker_count = count;
        next.flags |= MUSE_REC_CLOSED | MUSE_REC_RECOVERED;
        err = muse_rec_meta_save(dir, &next);
        if (!err) *m = next;
    }
    io_unlock();
    if (!err) ESP_LOGI(TAG, "recovered %s: %.2fs, %" PRIu32 " WAVs, %" PRIu32 " markers", m->session, frames / 16000.0, segments, count);
    else ESP_LOGW(TAG, "recovery of %s deferred (%d); originals retained", m->session, err);
    return err;
}

static void recover_all(void)
{
    io_lock(); DIR *d = opendir(ROOT); io_unlock();
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!bean_directory(e->d_name)) continue;
        char dir[96]; snprintf(dir, sizeof(dir), ROOT "/%s", e->d_name);
        muse_rec_meta_t m;
        io_lock(); int err = muse_rec_meta_load(dir, &m); io_unlock();
        if (!err && (!(m.flags & MUSE_REC_CLOSED) || ((m.flags & MUSE_REC_FAILED) && !(m.flags & MUSE_REC_SYNCED)))) {
            err = recover_session(dir, &m);
            portENTER_CRITICAL(&s_mux);
            if (!s_view.session[0]) {
                strlcpy(s_view.session, m.session, sizeof(s_view.session));
                s_view.frames = m.frames;
            }
            portEXIT_CRITICAL(&s_mux);
            view_meta(dir, &m, err ? "recovery_error" : "recovered");
            if (err) {
                portENTER_CRITICAL(&s_mux);
                if (!strcmp(s_view.session, m.session)) strlcpy(s_view.error, "TF恢复未完成 · 原文件保留 · 稍后重试", sizeof(s_view.error));
                portEXIT_CRITICAL(&s_mux);
            }
        } else if (err) {
            ESP_LOGW(TAG, "invalid journal in %s; files left untouched", dir);
        }
        vTaskDelay(1);
    }
    io_lock(); closedir(d); io_unlock();
    s_scan_ready = true;
}

esp_err_t muse_recorder_request(muse_rec_action_t action, const char *label)
{
    if (!__atomic_load_n(&s_initialized, __ATOMIC_ACQUIRE)) return ESP_ERR_INVALID_STATE;
    if (action < MUSE_REC_START || action > MUSE_REC_FILES) return ESP_ERR_INVALID_ARG;
    rec_command_t c = { .action = action };
    if (label) {
        if (strlen(label) >= sizeof(c.label)) return ESP_ERR_INVALID_ARG;
        for (const unsigned char *p = (const unsigned char *)label; *p; ++p) if (*p < 32 || *p == 127) return ESP_ERR_INVALID_ARG;
        strlcpy(c.label, label, sizeof(c.label));
    }
    if (xSemaphoreTake(s_control, pdMS_TO_TICKS(50)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (action == MUSE_REC_START && !muse_voice_recorder_claim()) { xSemaphoreGive(s_control); return ESP_ERR_INVALID_STATE; }
    portENTER_CRITICAL(&s_mux);
    muse_rec_state_t previous = s_view.state;
    bool valid = true;
    switch (action) {
    case MUSE_REC_START:
        valid = previous == MUSE_REC_IDLE || previous == MUSE_REC_ERROR;
        if (valid) { s_view.state = MUSE_REC_STARTING; s_view.error[0] = 0; }
        break;
    case MUSE_REC_PAUSE:
        valid = previous == MUSE_REC_RECORDING;
        if (valid) s_view.state = MUSE_REC_PAUSED;
        break;
    case MUSE_REC_RESUME:
        valid = previous == MUSE_REC_PAUSED;
        if (valid) s_view.state = MUSE_REC_RECORDING;
        break;
    case MUSE_REC_STOP:
        valid = previous >= MUSE_REC_STARTING && previous <= MUSE_REC_STOPPING;
        if (valid) s_view.state = MUSE_REC_STOPPING;
        break;
    case MUSE_REC_MARK:
        valid = previous == MUSE_REC_RECORDING || previous == MUSE_REC_PAUSED;
        break;
    case MUSE_REC_FILES:
        valid = previous == MUSE_REC_IDLE || previous == MUSE_REC_ERROR;
        break;
    default: break;
    }
    c.at_frames = s_view.frames;
    muse_rec_state_t requested = s_view.state;
    portEXIT_CRITICAL(&s_mux);
    bool queued = valid && xQueueSend(s_commands, &c, 0) == pdTRUE;
    if (!queued) {
        portENTER_CRITICAL(&s_mux);
        if (action <= MUSE_REC_STOP && s_view.state == requested) s_view.state = previous;
        portEXIT_CRITICAL(&s_mux);
    }
    xSemaphoreGive(s_control);
    if (!queued) {
        if (action == MUSE_REC_START) muse_voice_recorder_release();
        return valid ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_STATE;
    }
    muse_state_set_asleep(false); muse_state_poke();
    return ESP_OK;
}

static void capture_fault(const char *error)
{
    portENTER_CRITICAL(&s_mux);
    if (s_view.state >= MUSE_REC_RECORDING && s_view.state <= MUSE_REC_STOPPING) {
        strlcpy(s_capture_error, error, sizeof(s_capture_error));
        s_view.state = MUSE_REC_STOPPING;
    }
    portEXIT_CRITICAL(&s_mux);
}

void muse_recorder_audio_failed(void) { capture_fault("Microphone read failed; captured audio kept on TF"); }

void muse_recorder_capture(const int16_t *pcm, size_t frames)
{
    if (!pcm || !frames || !s_pcm) return;
    portENTER_CRITICAL(&s_mux);
    if (s_view.state != MUSE_REC_RECORDING) { portEXIT_CRITICAL(&s_mux); return; }
    uint32_t room = MUSE_REC_MAX_FRAMES - s_view.frames;
    if (frames > room) frames = room;
    ++s_feeding;
    portEXIT_CRITICAL(&s_mux);
    size_t sent = xStreamBufferSpacesAvailable(s_pcm) >= frames * 2 ? xStreamBufferSend(s_pcm, pcm, frames * 2, 0) : 0;
    portENTER_CRITICAL(&s_mux);
    s_view.frames += sent / 2;
    --s_feeding;
    bool limit = s_view.frames >= MUSE_REC_MAX_FRAMES;
    portEXIT_CRITICAL(&s_mux);
    if (sent != frames * 2) capture_fault("TF writer buffer full; stopped rather than silently losing audio");
    if (limit) {
        portENTER_CRITICAL(&s_mux);
        s_view.state = MUSE_REC_STOPPING;
        portEXIT_CRITICAL(&s_mux);
    }
}

static int open_part(void)
{
    char path[160]; part_path(path, s_dir, s_meta.segments);
    uint8_t header[44]; muse_rec_wav_header(header, 0);
    io_lock();
    s_wav = fopen(path, "wb");
    int err = !s_wav ? (errno ? errno : EIO) : 0;
    if (s_wav) setvbuf(s_wav, NULL, _IOFBF, IO_BYTES);
    if (!err && fwrite(header, 1, sizeof(header), s_wav) != sizeof(header)) err = EIO;
    io_unlock();
    s_part_frames = 0;
    return err;
}

static int checkpoint(void)
{
    io_lock();
    int err = s_wav ? muse_rec_wav_checkpoint(s_wav, s_part_frames) : 0;
    if (!err) err = muse_rec_meta_save(s_dir, &s_meta);
    io_unlock();
    if (!err) {
        s_checkpoint = s_meta.frames;
        view_meta(s_dir, &s_meta, NULL);
    }
    return err;
}

static int close_part(void)
{
    if (!s_wav) return 0;
    io_lock();
    int err = muse_rec_wav_checkpoint(s_wav, s_part_frames);
    if (fclose(s_wav) && !err) err = errno ? errno : EIO;
    s_wav = NULL;
    io_unlock();
    if (err == 0 && s_part_frames) ++s_meta.segments;
    s_part_frames = 0;
    return err;
}

static int write_pcm(const uint8_t *data, size_t bytes)
{
    while (bytes) {
        int err = s_wav ? 0 : open_part();
        if (err) return err;
        size_t frames = bytes / 2;
        if (frames > PART_FRAMES - s_part_frames) frames = PART_FRAMES - s_part_frames;
        io_lock(); size_t wrote = fwrite(data, 2, frames, s_wav); io_unlock();
        s_part_frames += wrote;
        s_meta.frames += wrote;
        data += wrote * 2; bytes -= wrote * 2;
        if (wrote != frames) return EIO;
        if (s_part_frames == PART_FRAMES) {
            err = close_part();
            if (!err) err = meta_save(s_dir, &s_meta);
            if (err) return err;
            s_checkpoint = s_meta.frames;
            free_space();
        }
    }
    return 0;
}

static int save_marker(uint32_t at_frames, const char *label)
{
    cJSON *j = cJSON_CreateObject();
    if (!j) return ENOMEM;
    cJSON_AddNumberToObject(j, "at_ms", at_frames / 16u);
    cJSON_AddStringToObject(j, "label", label && label[0] ? label : "重点");
    char *line = cJSON_PrintUnformatted(j); cJSON_Delete(j);
    if (!line) return ENOMEM;
    char path[160]; snprintf(path, sizeof(path), "%s/MARKS.JL", s_dir);
    io_lock(); FILE *f = fopen(path, "ab");
    int err = !f ? (errno ? errno : EIO) : 0;
    if (!err && (fprintf(f, "%s\n", line) < 0 || fflush(f) || fsync(fileno(f)))) err = errno ? errno : EIO;
    if (f && fclose(f) && !err) err = EIO;
    if (!err) { ++s_meta.marker_count; err = muse_rec_meta_save(s_dir, &s_meta); }
    io_unlock(); free(line);
    if (!err) {
        view_meta(s_dir, &s_meta, NULL);
        ESP_LOGI(TAG, "marker %" PRIu32 " at %.2fs", s_meta.marker_count, at_frames / 16000.0);
    }
    return err;
}

static int begin_session(void)
{
    if (mount_card() != ESP_OK) return ENODEV;
    if (!s_scan_ready) recover_all();
    free_space();
    muse_rec_status_t v; muse_recorder_status(&v);
    if (v.free_bytes < RESERVE_BYTES * 2u) return ENOSPC;
    memset(&s_meta, 0, sizeof(s_meta));
    uint8_t mac[6] = {0}; esp_read_mac(mac, ESP_MAC_WIFI_STA);
    struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
    s_meta.created_unix_ms = now.tv_sec > 1700000000 ? (uint64_t)now.tv_sec * 1000u + now.tv_nsec / 1000000u : 0;
    bool created = false;
    for (unsigned tries = 0; tries < 16 && !created; ++tries) {
        uint32_t random = esp_random();
        snprintf(s_dir, sizeof(s_dir), ROOT "/B%07" PRIX32, random & 0x0fffffffu);
        io_lock(); int made = mkdir(s_dir, 0700); int err = errno; io_unlock();
        if (!made) {
            snprintf(s_meta.session, sizeof(s_meta.session), "bean-%02x%02x%02x-%08" PRIx32 "-%08" PRIx32,
                     mac[3], mac[4], mac[5], (uint32_t)now.tv_sec, random);
            created = true;
        } else if (err != EEXIST) return err ? err : EIO;
    }
    if (!created) return EEXIST;
    s_part_frames = s_checkpoint = s_ui_frames = 0;
    xStreamBufferReset(s_pcm);
    s_capture_error[0] = 0;
    s_pause_pending = s_write_failed = false;
    int err = meta_save(s_dir, &s_meta);
    if (err) return err;
    portENTER_CRITICAL(&s_mux);
    s_view.frames = s_view.saved_frames = s_view.segments = s_view.uploaded = s_view.markers = 0;
    strlcpy(s_view.session, s_meta.session, sizeof(s_view.session));
    strlcpy(s_view.directory, s_dir, sizeof(s_view.directory));
    if (s_view.state == MUSE_REC_STARTING) s_view.state = MUSE_REC_RECORDING;
    strlcpy(s_view.stage, "recording", sizeof(s_view.stage));
    portEXIT_CRITICAL(&s_mux);
    muse_state_set_mode(MUSE_MODE_LISTENING);
    muse_state_set_caption("● 录音豆 0:00 · 存储卡本地保存");
    ESP_LOGI(TAG, "recording started: %s -> %s; 30s WAV parts; max 6h", s_meta.session, s_dir);
    return 0;
}

static void finish_session(const char *fault)
{
    int err = close_part();
    s_meta.flags |= MUSE_REC_CLOSED;
    if (fault && fault[0]) {
        s_meta.flags |= MUSE_REC_FAILED;
        strlcpy(s_meta.error, fault, sizeof(s_meta.error));
    } else if (err) {
        s_meta.flags |= MUSE_REC_FAILED;
        strlcpy(s_meta.error, "TF flush failed; inspect preserved WAV files", sizeof(s_meta.error));
    }
    if (meta_save(s_dir, &s_meta) && !s_meta.error[0]) {
        strlcpy(s_meta.error, "TF journal flush failed; recovery will inspect WAV files", sizeof(s_meta.error));
    }
    view_meta(s_dir, &s_meta, s_meta.error[0] ? "error" : "pending_sync");
    state_set(s_meta.error[0] ? MUSE_REC_ERROR : MUSE_REC_IDLE,
              s_meta.error[0] ? "error" : "pending_sync", s_meta.error);
    muse_voice_recorder_release();
    muse_state_set_level(0);
    muse_state_set_progress(0);
    muse_state_set_mode(MUSE_MODE_IDLE);
    muse_state_set_caption(s_meta.error[0] ? "录音异常 · 音频保留在存储卡" : "录音已存卡 · 后台同步中");
    ESP_LOGI(TAG, "recording closed: %s %.2fs, %" PRIu32 " parts, %" PRIu32 " markers%s",
             s_meta.session, s_meta.frames / 16000.0, s_meta.segments, s_meta.marker_count,
             s_meta.error[0] ? " (error; originals kept)" : "");
    s_sync_now = true;
    free_space();
}

static void print_status(esp_err_t result, const char *operation)
{
    muse_rec_status_t v; muse_recorder_status(&v);
    static const char *names[] = { "idle", "starting", "recording", "paused", "stopping", "error" };
    cJSON *j = cJSON_CreateObject();
    if (!j) { printf("@record {\"error\":\"out of memory\"}\n"); fflush(stdout); return; }
    cJSON_AddStringToObject(j, "operation", operation);
    cJSON_AddBoolToObject(j, "accepted", result == ESP_OK);
    if (result != ESP_OK) cJSON_AddStringToObject(j, "request_error", esp_err_to_name(result));
    cJSON_AddStringToObject(j, "state", names[v.state]);
    cJSON_AddStringToObject(j, "stage", v.stage);
    cJSON_AddBoolToObject(j, "card_ready", v.card_ready);
    cJSON_AddStringToObject(j, "session", v.session);
    cJSON_AddStringToObject(j, "directory", v.directory);
    cJSON_AddNumberToObject(j, "seconds", v.frames / 16000.0);
    cJSON_AddNumberToObject(j, "saved_seconds", v.saved_frames / 16000.0);
    cJSON_AddNumberToObject(j, "segments", v.segments);
    cJSON_AddNumberToObject(j, "uploaded", v.uploaded);
    cJSON_AddNumberToObject(j, "markers", v.markers);
    cJSON_AddNumberToObject(j, "pending", v.pending);
    cJSON_AddNumberToObject(j, "free_bytes", (double)v.free_bytes);
    cJSON_AddStringToObject(j, "error", v.error);
    char *json = cJSON_PrintUnformatted(j);
    if (json) { printf("@record %s\n", json); free(json); }
    cJSON_Delete(j); fflush(stdout);
}

bool muse_recorder_console(const char *line, bool whole)
{
    if (strncmp(line, "record.", 7)) return false;
    const char *op = line + 7;
    if (!strcmp(op, "status")) { print_status(ESP_OK, op); return true; }
    muse_rec_action_t action;
    const char *label = NULL;
    if (!strcmp(op, "start")) action = MUSE_REC_START;
    else if (!strcmp(op, "pause")) action = MUSE_REC_PAUSE;
    else if (!strcmp(op, "resume")) action = MUSE_REC_RESUME;
    else if (!strcmp(op, "stop")) action = MUSE_REC_STOP;
    else if (!strcmp(op, "mark") || !strncmp(op, "mark=", 5)) {
        action = MUSE_REC_MARK; label = op[4] ? op + 5 : NULL;
    } else if (!strcmp(op, "sync")) action = MUSE_REC_SYNC;
    else if (!strcmp(op, "files")) action = MUSE_REC_FILES;
    else { print_status(ESP_ERR_INVALID_ARG, op); return true; }
    print_status(whole ? muse_recorder_request(action, label) : ESP_ERR_INVALID_SIZE, op);
    return true;
}

static void list_sessions(void)
{
    io_lock(); DIR *d = opendir(ROOT); io_unlock();
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!bean_directory(e->d_name)) continue;
        char dir[96]; snprintf(dir, sizeof(dir), ROOT "/%s", e->d_name);
        muse_rec_meta_t m;
        io_lock(); int err = muse_rec_meta_load(dir, &m); io_unlock();
        if (!err) {
            printf("@record.file {\"session\":\"%s\",\"directory\":\"%s\",\"seconds\":%.2f,\"segments\":%" PRIu32
                   ",\"uploaded\":%" PRIu32 ",\"markers\":%" PRIu32 ",\"closed\":%s,\"synced\":%s,\"recovered\":%s}\n",
                   m.session, dir, m.frames / 16000.0, m.segments, m.next_upload, m.marker_count,
                   m.flags & MUSE_REC_CLOSED ? "true" : "false", m.flags & MUSE_REC_SYNCED ? "true" : "false",
                   m.flags & MUSE_REC_RECOVERED ? "true" : "false");
        }
        vTaskDelay(1);
    }
    io_lock(); closedir(d); io_unlock(); fflush(stdout);
}

static void writer_task(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&s_initialized, __ATOMIC_ACQUIRE)) vTaskDelay(1);
    esp_err_t mounted = mount_card();
    if (mounted == ESP_OK) recover_all();
    /* Do not overwrite a START accepted while mounting/recovering. */
    portENTER_CRITICAL(&s_mux);
    if (s_view.state == MUSE_REC_IDLE) {
        if (mounted == ESP_OK) strlcpy(s_view.stage, s_view.session[0] ? "recovered" : "ready", sizeof(s_view.stage));
        else {
            s_view.state = MUSE_REC_ERROR;
            strlcpy(s_view.stage, "no_card", sizeof(s_view.stage));
            strlcpy(s_view.error, "TF not mounted; insert a FAT-formatted card", sizeof(s_view.error));
        }
    }
    portEXIT_CRITICAL(&s_mux);
    for (;;) {
        rec_command_t c;
        while (xQueueReceive(s_commands, &c, 0) == pdTRUE) {
            int err = 0;
            if (c.action == MUSE_REC_START) {
                err = begin_session();
                if (err) {
                    const char *why = err == ENODEV ? "存储卡未就绪 · 插入受支持的卡后重试" :
                        err == ENOSPC ? "存储卡空间不足 · 未开始录音" : "存储卡写入失败 · 未开始录音";
                    state_set(MUSE_REC_ERROR, "error", why);
                    muse_state_set_mode(MUSE_MODE_IDLE); muse_state_set_caption("%s", why);
                    muse_voice_recorder_release();
                    ESP_LOGE(TAG, "recording start failed: errno %d", err);
                }
            } else if (c.action == MUSE_REC_MARK && s_dir[0] && !(s_meta.flags & MUSE_REC_CLOSED)) {
                err = save_marker(c.at_frames, c.label);
            } else if (c.action == MUSE_REC_PAUSE && s_dir[0] && !(s_meta.flags & MUSE_REC_CLOSED)) {
                s_pause_pending = true;
                muse_state_set_caption("录音已暂停 · 音频保留 · 点继续恢复");
            } else if (c.action == MUSE_REC_RESUME && s_dir[0] && !(s_meta.flags & MUSE_REC_CLOSED)) {
                s_pause_pending = false;
                muse_state_set_caption("● 录音豆 · 继续本地录音");
            } else if (c.action == MUSE_REC_SYNC) s_sync_now = true;
            else if (c.action == MUSE_REC_FILES) list_sessions();
            if (err && c.action != MUSE_REC_START) capture_fault("TF marker/checkpoint write failed; audio kept");
        }
        muse_rec_status_t v; muse_recorder_status(&v);
        bool active = s_dir[0] && !(s_meta.flags & MUSE_REC_CLOSED) && v.state >= MUSE_REC_RECORDING && v.state <= MUSE_REC_STOPPING;
        if (!active) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        size_t n = xStreamBufferReceive(s_pcm, s_io_buffer, IO_BYTES, pdMS_TO_TICKS(20));
        if (n && !s_write_failed && write_pcm(s_io_buffer, n)) {
            s_write_failed = true;
            capture_fault("TF audio write failed; captured files preserved (check recovery)");
        }
        if (!s_write_failed && s_meta.frames - s_checkpoint >= CHECKPOINT_FRAMES) {
            if (checkpoint()) capture_fault("TF checkpoint failed; audio files preserved");
            muse_recorder_status(&v);
            if (v.free_bytes < RESERVE_BYTES) capture_fault("TF card nearly full; stopped before exhausting space");
        }
        if (!s_write_failed && s_meta.frames - s_ui_frames >= MUSE_REC_RATE) {
            s_ui_frames = s_meta.frames;
            muse_recorder_status(&v);
            uint32_t seconds = v.frames / MUSE_REC_RATE;
            muse_state_set_caption("%s %u:%02u:%02u · 本地保存 · 重点%u", v.state == MUSE_REC_PAUSED ? "已暂停" : "• 录音豆",
                (unsigned)(seconds / 3600), (unsigned)(seconds / 60 % 60), (unsigned)(seconds % 60), (unsigned)v.markers);
            muse_state_set_progress((float)v.frames / MUSE_REC_MAX_FRAMES);
        }
        bool close = false, pause_flush = false;
        /* This gate serializes command publication with the final drain check.
         * Every accepted MARK is processed before the session can be closed. */
        if (xSemaphoreTake(s_control, 0) == pdTRUE) {
            portENTER_CRITICAL(&s_mux);
            muse_rec_state_t current = s_view.state;
            unsigned feeding = s_feeding;
            portEXIT_CRITICAL(&s_mux);
            bool drained = !feeding && !xStreamBufferBytesAvailable(s_pcm) && !uxQueueMessagesWaiting(s_commands);
            close = current == MUSE_REC_STOPPING && drained;
            pause_flush = current == MUSE_REC_PAUSED && s_pause_pending && drained;
            if (pause_flush) s_pause_pending = false;
            xSemaphoreGive(s_control);
        }
        if (pause_flush && checkpoint()) capture_fault("TF pause checkpoint failed; audio preserved");
        if (close) finish_session(s_capture_error);
    }
}

/* Streams a closed WAV's PCM body, not the whole meeting, through a bounded buffer. */
static int request_http(const muse_rec_meta_t *m, const char *query, FILE *file, uint32_t bytes,
                        const char *body, cJSON **out)
{
    *out = NULL;
    if (!muse_wifi_connected()) return -ENETDOWN;
    char path[192];
    snprintf(path, sizeof(path), "/record?session=%s&compact=1%s%s",
             m->session, query ? "&" : "", query ? query : "");
    char url[MUSE_GATEWAY_URL_MAX];
    if (!muse_gateway_url(path, url, sizeof(url))) return -EINVAL;
    esp_http_client_config_t cfg = {
        .url = url, .method = query ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = 15000, .buffer_size = 4096, .buffer_size_tx = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return -ENOMEM;
    char *response = heap_caps_malloc(RESPONSE_BYTES, MUSE_BIG_CAPS);
    uint8_t *block = heap_caps_malloc(4096, MUSE_BIG_CAPS);
    int result = -ENOMEM;
    if (!response || !block) goto done;
    if (muse_gateway_set_auth(client) != ESP_OK) goto done;
    esp_http_client_set_header(client, "Content-Type", body ? "application/json" : "audio/pcm; rate=16000; channels=1; format=s16le");
    if (body) bytes = strlen(body);
    if (esp_http_client_open(client, bytes) != ESP_OK) { result = -EIO; goto done; }
    uint32_t sent = 0;
    while (sent < bytes) {
        size_t count = bytes - sent;
        if (count > 4096) count = 4096;
        if (file) {
            io_lock(); size_t n = fread(block, 1, count, file); io_unlock();
            if (n != count) { result = -EIO; goto done; }
        } else if (body) memcpy(block, body + sent, count);
        else { result = -EINVAL; goto done; }
        size_t offset = 0;
        while (offset < count) {
            int wrote = esp_http_client_write(client, (char *)block + offset, count - offset);
            if (wrote <= 0) { result = -EIO; goto done; }
            offset += wrote;
        }
        sent += count;
        vTaskDelay(1);
    }
    if (esp_http_client_fetch_headers(client) < 0) { result = -EIO; goto done; }
    result = esp_http_client_get_status_code(client);
    size_t got = 0;
    for (;;) {
        if (got >= RESPONSE_BYTES - 1) { result = -EOVERFLOW; goto done; }
        int n = esp_http_client_read(client, response + got, RESPONSE_BYTES - 1 - got);
        if (n < 0) { result = -EIO; goto done; }
        if (!n) break;
        got += n;
    }
    response[got] = 0;
    *out = cJSON_Parse(response);
    if (!*out && result >= 200 && result < 300) result = -EBADMSG;
done:
    esp_http_client_close(client); esp_http_client_cleanup(client);
    free(response); free(block);
    return result;
}

static bool ack_sequence(cJSON *j, uint32_t maximum, uint32_t *seq)
{
    cJSON *n = j ? cJSON_GetObjectItemCaseSensitive(j, "expected_seq") : NULL;
    if (!cJSON_IsNumber(n) || n->valuedouble < 0 || n->valuedouble > maximum ||
        n->valuedouble != (double)(uint32_t)n->valuedouble) return false;
    *seq = (uint32_t)n->valuedouble;
    return true;
}

static void processing_view(const muse_rec_meta_t *m, cJSON *j)
{
    cJSON *p = j ? cJSON_GetObjectItemCaseSensitive(j, "processing_state") : NULL;
    const char *stage = cJSON_IsString(p) ? p->valuestring : "processing";
    cJSON *error = j ? cJSON_GetObjectItemCaseSensitive(j, "error") : NULL;
    portENTER_CRITICAL(&s_mux);
    if (!strcmp(s_view.session, m->session)) {
        strlcpy(s_view.stage, stage, sizeof(s_view.stage));
        if (cJSON_IsString(error) && error->valuestring[0]) strlcpy(s_view.error, error->valuestring, sizeof(s_view.error));
        else strlcpy(s_view.error, m->error, sizeof(s_view.error));
    }
    portEXIT_CRITICAL(&s_mux);
}

static int sync_session(const char *dir, muse_rec_meta_t *m)
{
    cJSON *reply = NULL;
    if (m->flags & MUSE_REC_SYNCED) {
        muse_rec_status_t v; muse_recorder_status(&v);
        if (strcmp(v.session, m->session) || !strcmp(v.stage, "ready") || !strcmp(v.stage, "error")) return 0;
        int code = request_http(m, NULL, NULL, 0, NULL, &reply);
        if (code == 200) processing_view(m, reply);
        cJSON_Delete(reply);
        return code == 200 ? 0 : code;
    }
    view_meta(dir, m, muse_wifi_connected() ? "uploading" : "waiting_wifi");
    int code = request_http(m, "open=1", NULL, 0, NULL, &reply);
    uint32_t expected = 0;
    if (code != 200 || !ack_sequence(reply, m->segments, &expected)) { cJSON_Delete(reply); return code == 200 ? -EBADMSG : code; }
    cJSON_Delete(reply); reply = NULL;
    if (expected < m->next_upload) m->markers_uploaded = 0;
    m->next_upload = expected;
    if (meta_save(dir, m)) return -EIO;
    for (uint32_t seq = expected; seq < m->segments; ++seq) {
        char path[160]; part_path(path, dir, seq);
        io_lock(); FILE *f = fopen(path, "rb"); struct stat st;
        int err = !f ? EIO : fstat(fileno(f), &st);
        if (!err && (st.st_size <= 44 || st.st_size > 44 + PART_FRAMES * 2u || (st.st_size - 44) % 2)) err = EINVAL;
        if (!err && fseek(f, 44, SEEK_SET)) err = EIO;
        io_unlock();
        if (err) { if (f) { io_lock(); fclose(f); io_unlock(); } return -EIO; }
        char query[32]; snprintf(query, sizeof(query), "seq=%" PRIu32, seq);
        code = request_http(m, query, f, (uint32_t)(st.st_size - 44), NULL, &reply);
        io_lock(); fclose(f); io_unlock();
        if (code != 200 || !ack_sequence(reply, m->segments, &expected) || expected != seq + 1) {
            cJSON_Delete(reply); return code == 200 ? -EBADMSG : code;
        }
        cJSON_Delete(reply); reply = NULL;
        m->next_upload = expected;
        if (meta_save(dir, m)) return -EIO;
        view_meta(dir, m, "uploading");
    }
    if (m->marker_count) {
        char path[160]; snprintf(path, sizeof(path), "%s/MARKS.JL", dir);
        io_lock(); FILE *f = fopen(path, "rb"); io_unlock();
        if (!f) return -EIO;
        char line[512]; uint32_t index = 0;
        for (;;) {
            io_lock(); char *read = fgets(line, sizeof(line), f); io_unlock();
            if (!read) break;
            if (index++ < m->markers_uploaded) continue;
            code = request_http(m, "mark=1", NULL, 0, line, &reply);
            cJSON_Delete(reply); reply = NULL;
            if (code != 200) { io_lock(); fclose(f); io_unlock(); return code; }
            m->markers_uploaded = index;
            if (meta_save(dir, m)) { io_lock(); fclose(f); io_unlock(); return -EIO; }
        }
        io_lock(); fclose(f); io_unlock();
        if (index != m->marker_count) return -EBADMSG;
    }
    code = request_http(m, "final=1", NULL, 0, NULL, &reply);
    if (code != 200 && code != 202) { cJSON_Delete(reply); return code; }
    m->flags |= MUSE_REC_SYNCED;
    if (meta_save(dir, m)) { cJSON_Delete(reply); return -EIO; }
    view_meta(dir, m, "processing");
    processing_view(m, reply); cJSON_Delete(reply);
    ESP_LOGI(TAG, "synced %s: %.2fs; gateway processing; TF originals retained", m->session, m->frames / 16000.0);
    return 0;
}

static void sync_task(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&s_initialized, __ATOMIC_ACQUIRE)) vTaskDelay(1);
    int64_t next = 0;
    for (;;) {
        if (!s_scan_ready || !s_card || muse_recorder_owns_audio()) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
        int64_t now = esp_timer_get_time();
        if (!s_sync_now && now < next) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
        s_sync_now = false;
        uint32_t pending = 0;
        bool failed = false;
        io_lock(); DIR *d = opendir(ROOT); io_unlock();
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!bean_directory(e->d_name)) continue;
            char dir[96]; snprintf(dir, sizeof(dir), ROOT "/%s", e->d_name);
            muse_rec_meta_t m;
            io_lock(); int err = muse_rec_meta_load(dir, &m); io_unlock();
            if (err) continue;
            bool repair = !(m.flags & MUSE_REC_CLOSED) || ((m.flags & MUSE_REC_FAILED) && !(m.flags & MUSE_REC_RECOVERED) && !(m.flags & MUSE_REC_SYNCED));
            if (repair && muse_recorder_owns_audio()) { ++pending; continue; }
            if (repair && recover_session(dir, &m)) { ++pending; failed = true; continue; }
            if (!m.segments) continue;
            bool was_pending = !(m.flags & MUSE_REC_SYNCED);
            if (was_pending) ++pending;
            int result = sync_session(dir, &m);
            if (result) {
                failed = true;
                ESP_LOGW(TAG, "sync %s deferred (%d); originals retained; retry in 30s", m.session, result);
                portENTER_CRITICAL(&s_mux);
                if (!strcmp(s_view.session, m.session)) {
                    strlcpy(s_view.stage, "pending_sync", sizeof(s_view.stage));
                    snprintf(s_view.error, sizeof(s_view.error), "Sync deferred (%d); TF originals kept; automatic retry", result);
                }
                portEXIT_CRITICAL(&s_mux);
            } else if (was_pending && (m.flags & MUSE_REC_SYNCED) && pending) --pending;
            vTaskDelay(1);
        }
        if (d) { io_lock(); closedir(d); io_unlock(); }
        portENTER_CRITICAL(&s_mux); s_view.pending = pending; portEXIT_CRITICAL(&s_mux);
        next = esp_timer_get_time() + (failed ? 30LL : 10LL) * 1000000;
    }
}

esp_err_t muse_recorder_init(void)
{
    if (__atomic_load_n(&s_initialized, __ATOMIC_ACQUIRE)) return ESP_OK;
    TaskHandle_t writer = NULL, sync = NULL;
    uint8_t *buffer = heap_caps_malloc(PCM_BUFFER_BYTES + 1, MUSE_BIG_CAPS);
    s_io_buffer = heap_caps_malloc(IO_BYTES, MUSE_BIG_CAPS);
    s_files = xSemaphoreCreateMutex();
    s_control = xSemaphoreCreateMutex();
    s_commands = xQueueCreate(16, sizeof(rec_command_t));
    if (!buffer || !s_io_buffer || !s_files || !s_control || !s_commands) goto fail;
    s_pcm = xStreamBufferCreateStatic(PCM_BUFFER_BYTES + 1, 1, buffer, &s_pcm_control);
    if (!s_pcm) goto fail;
    state_set(MUSE_REC_IDLE, "initializing", "");
    if (xTaskCreatePinnedToCoreWithCaps(writer_task, "bean_writer", 8192, NULL, 5, &writer, tskNO_AFFINITY, MUSE_BIG_CAPS) != pdPASS ||
        xTaskCreatePinnedToCoreWithCaps(sync_task, "bean_sync", 8192, NULL, 3, &sync, tskNO_AFFINITY, MUSE_BIG_CAPS) != pdPASS) goto fail;
    __atomic_store_n(&s_initialized, true, __ATOMIC_RELEASE);
    return ESP_OK;
fail:
    if (writer) vTaskDeleteWithCaps(writer);
    if (sync) vTaskDeleteWithCaps(sync);
    if (s_pcm) { vStreamBufferDelete(s_pcm); s_pcm = NULL; }
    if (s_commands) { vQueueDelete(s_commands); s_commands = NULL; }
    if (s_control) { vSemaphoreDelete(s_control); s_control = NULL; }
    if (s_files) { vSemaphoreDelete(s_files); s_files = NULL; }
    free(buffer); free(s_io_buffer); s_io_buffer = NULL;
    state_set(MUSE_REC_ERROR, "unavailable", "TF recorder init failed; short voice remains available");
    return ESP_ERR_NO_MEM;
}
