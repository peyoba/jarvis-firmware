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

#include "muse_voice.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "muse_adpcm.h"
#include "muse_audio.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "muse_input.h"
#include "muse_locale.h"
#include "muse_mem.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_wake.h"
#include "muse_recorder.h"
#include "muse_wifi.h"

static const char *TAG = "muse_voice";

#define MAX_SECS 60
#define TAIL_FRAMES (MUSE_AUDIO_RATE * 12 / 100)   /* capture lag + poll interval, stops before the release click */
#define MAX_FRAMES (MUSE_AUDIO_RATE * MAX_SECS)
#define MIN_HELD_FRAMES (MUSE_AUDIO_RATE * 3 / 10)   /* shorter presses are taps, not speech */
/* 自动断句（VAD）：说完了就不用一直按着，停嘴就收。按块（20 ms）算。 */
#define VAD_SPEECH_DB (-60.0f)      /* 高于这个电平算在说话：底噪约 -82 dBFS，正常说话 rms -51~-57 */
#define VAD_SPEECH_CHUNKS 12        /* 至少说满 0.24 秒才允许自动收尾 */
#define VAD_SILENCE_CHUNKS 60       /* 之后连续 1.2 秒没声就结束 */
/* 叫了唤醒词却一直不接着说：4 秒后收工，别把一屋子静音传上去。 */
#define AUTO_QUIET_FRAMES (MUSE_AUDIO_RATE * 4)
/* 按住键却全程只有底噪：8 秒就放弃。丢了解除键时不会一路录到 60 秒上限，
 * 也不会把一分钟静音 POST 上去让 Whisper 幻听一段话写进 Obsidian。
 * 门限比 VAD_SPEECH_DB 低 8 dB：说得小声也算有人，只有真死寂才放弃。 */
#define VAD_SOUND_DB (-68.0f)
#define SILENT_ABANDON_FRAMES (MUSE_AUDIO_RATE * 8)
#if CONFIG_MUSE_BOARD_M5STACK_CARDPUTER_ADV
#define PRE_CHUNKS 6                                   /* 120 ms; a 320 ms upload burst stalls on the ADV */
#else
#define PRE_CHUNKS 16                                  /* 320 ms of audio kept from before the press */
#endif
#define SETTLE_CHUNKS 10   /* after Muse makes a sound, 200 ms of capture is its own tail */
#define REST_BACKSTOP_MS 60000

#if CONFIG_MUSE_HATCH
/* A note recorded while Hatch is out of reach is saved in PSRAM, and goes once it's back. */
#define HOLD_NOTES 1
#else
#define HOLD_NOTES 0   /* no PSRAM: a press needs Hatch */
#endif
#define HELD_MAX 4
#define HELD_TRIES 8                            /* then a saved note is dropped */
#define HELD_POLL_MS 5000                       /* resting with notes saved: check for Wi-Fi this often */
#define HELD_KEEP_US (30LL * 60 * 1000000)      /* muse_voice_notes_waiting() */
#define RETRY_MIN_US (15LL * 1000000)
#define RETRY_MAX_US (120LL * 1000000)
#define STALL_US (30LL * 1000000)               /* Hatch took none of a note this long: give up */
#define ACK_WAIT_US (30LL * 1000000)            /* asleep, waiting for the VM to have a note */

/*
 * 录音豆：按着说满 6 秒就当一段长录音，松手不停，再按一下才结束。
 * 它一直直播给 Hatch，所以能比留在本机的副本长：驱动那头最多收两分钟。
 * 门槛宁高不低：短按问一句（三四秒）必须还是普通问答，不能被吞成录音豆。
 */
#define NOTE_HOLD_FRAMES (MUSE_AUDIO_RATE * 6)
#define NOTE_MAX_FRAMES (MUSE_AUDIO_RATE * 120)
/* 录音豆里人走开了：连着这么久没声就收工，省得对着空气录满两分钟。 */
#define NOTE_SILENCE_CHUNKS 1000   /* 20 s */


static QueueHandle_t s_queue;
static volatile bool s_monitor;
static volatile float s_monitor_db = -100.0f;
static volatile bool s_chirp;
static volatile bool s_loopback;
static volatile bool s_mp3test;

/* 0=idle, 1=short turn/reply, 2=TF recorder. CAS closes start/press races. */
static int s_audio_owner;
static bool claim_short(void)
{
    int idle = 0;
    return __atomic_compare_exchange_n(&s_audio_owner, &idle, 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
static void release_short(void)
{
    int short_turn = 1;
    __atomic_compare_exchange_n(&s_audio_owner, &short_turn, 0, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
bool muse_voice_busy(void) { return __atomic_load_n(&s_audio_owner, __ATOMIC_SEQ_CST) == 1; }
bool muse_voice_recorder_claim(void)
{
    int idle = 0;
    return __atomic_compare_exchange_n(&s_audio_owner, &idle, 2, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
void muse_voice_recorder_release(void)
{
    int recorder = 2;
    __atomic_compare_exchange_n(&s_audio_owner, &recorder, 0, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/*
 * Pre-roll: while idle the mic keeps running into this ring, so a recording
 * can start a little before the press. People start talking as they press,
 * and the power key reports the press late.
 */
typedef struct {
#if MUSE_LOW_MEM
    muse_adpcm_t start;   /* encoder state before this chunk, to decode it alone */
    uint8_t adpcm[MUSE_AUDIO_CHUNK / 2];
#else
    int16_t pcm[MUSE_AUDIO_CHUNK];
#endif
} pre_chunk_t;

static pre_chunk_t *s_pre;   /* PRE_CHUNKS, a ring */
static size_t s_pre_next, s_pre_fill;
#if MUSE_LOW_MEM
static muse_adpcm_t s_pre_enc;
#endif
static int16_t s_chunk[MUSE_AUDIO_CHUNK];
static int s_settle;

/*
 * The note being recorded (HOLD_NOTES), kept whole in case it can't go now.
 * Streaming, Hatch has had s_sent frames of it.
 */
static int16_t *s_rec;   /* MAX_FRAMES */
static size_t s_rec_n, s_sent;
static bool s_live = true;
static bool s_tried;     /* it went to Hatch */
static bool s_note;      /* this turn is a 录音豆: the host files it instead of answering */
static bool s_direct;    /* straight to Hatch, unkept: a long note outruns s_rec */

typedef struct {
    int16_t *pcm;
    size_t frames;
    int64_t at_us;   /* when it was recorded */
    int tries;
    bool note;       /* a 录音豆, filed by the host */
} held_note_t;

static int s_held_count;
static volatile bool s_waiting;        /* muse_voice_notes_waiting() */
#if HOLD_NOTES
static held_note_t s_held[HELD_MAX];   /* oldest first */
static int64_t s_next_send_us;
static int64_t s_send_backoff_us = RETRY_MIN_US;
#endif

/* The i-th oldest pre-roll chunk, into out. */
static void pre_get(size_t i, int16_t *out)
{
    const pre_chunk_t *c = &s_pre[(s_pre_next + PRE_CHUNKS - s_pre_fill + i) % PRE_CHUNKS];
#if MUSE_LOW_MEM
    muse_adpcm_t dec = c->start;
    muse_adpcm_decode_block(&dec, c->adpcm, MUSE_AUDIO_CHUNK, out);
#else
    memcpy(out, c->pcm, sizeof(c->pcm));
#endif
}

/* Call after Muse plays anything: its own sound must not become pre-roll. */
static void pre_reset(void)
{
    s_pre_fill = 0;
    s_settle = SETTLE_CHUNKS;
}

/*
 * One 20 ms idle read: feeds the wake word, the pre-roll ring and the settings
 * mic meter. Returns true when the wake word was heard in this chunk.
 */
static bool idle_capture(void)
{
    if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(20));
        return false;
    }
    if (s_monitor) {
        float db = muse_audio_dbfs(s_chunk, MUSE_AUDIO_CHUNK);
        s_monitor_db = db > s_monitor_db ? db : s_monitor_db * 0.9f + db * 0.1f;
    }
    if (s_settle > 0) {
        s_settle--;   /* 自己刚出的声音，别拿去认唤醒词 */
        return false;
    }
    bool woke = muse_wake_feed(s_chunk, MUSE_AUDIO_CHUNK);
    pre_chunk_t *c = &s_pre[s_pre_next];
#if MUSE_LOW_MEM
    c->start = s_pre_enc;
    muse_adpcm_encode_block(&s_pre_enc, s_chunk, MUSE_AUDIO_CHUNK, c->adpcm);
#else
    memcpy(c->pcm, s_chunk, sizeof(c->pcm));
#endif
    s_pre_next = (s_pre_next + 1) % PRE_CHUNKS;
    s_pre_fill = s_pre_fill < PRE_CHUNKS ? s_pre_fill + 1 : PRE_CHUNKS;
    return woke;
}

/* Non-blocking: returns true if an event of `type` arrived (others dropped). */
static bool got_event(muse_ptt_t type)
{
    muse_input_event_t ev;
    bool hit = false;
    while (xQueueReceive(s_queue, &ev, 0) == pdTRUE) {
        muse_state_poke();
        hit |= ev.type == type;
    }
    return hit;
}

/* Level stats of a recording, gathered chunk by chunk for the log. */
typedef struct {
    double acc;
    size_t frames;
    int peak, clipped;
    float floor_db;
    float tail_db[25];   /* the last 0.5 s, to see where speech ends and the release click lands */
    size_t chunks;
} rec_stats_t;

/* Adds one captured chunk (up to MUSE_AUDIO_CHUNK frames) to the stats. */
static void keep(rec_stats_t *st, const int16_t *pcm, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int v = abs(pcm[i]);
        st->peak = v > st->peak ? v : st->peak;
        st->clipped += v >= 32000;
        st->acc += (double)pcm[i] * pcm[i];
    }
    st->frames += n;
    if (n == MUSE_AUDIO_CHUNK) {
        float db = muse_audio_dbfs(pcm, n);
        st->floor_db = db < st->floor_db ? db : st->floor_db;
        st->tail_db[st->chunks++ % 25] = db;
    }
}

/* Gives Hatch what it has room for of the note being recorded. */
static void feed_live(void)
{
#if HOLD_NOTES
    if (s_live && s_sent < s_rec_n) {
        s_sent += muse_hatch_turn_audio_wait(s_rec + s_sent, s_rec_n - s_sent, 0);
    }
#endif
}

/* Streams the note being recorded from its start, then the rest as it comes. */
static void go_live(void)
{
    muse_hatch_turn_begin();
    s_live = s_tried = true;
    s_sent = 0;
    feed_live();
}

/* One chunk of speech: into the stats, and on to Hatch, by way of the kept note if there is one. */
static void take(rec_stats_t *st, const int16_t *pcm)
{
    keep(st, pcm, MUSE_AUDIO_CHUNK);
    if (!s_rec || s_direct) {   /* a long note goes straight out; s_rec holds only its start */
        if (s_live) {
            muse_hatch_turn_audio(pcm, MUSE_AUDIO_CHUNK);
        }
        return;
    }
    memcpy(s_rec + s_rec_n, pcm, MUSE_AUDIO_CHUNK * sizeof(int16_t));
    s_rec_n += MUSE_AUDIO_CHUNK;
    feed_live();
}

static void drop_rec(void);

/*
 * Records speech until release or MAX_SECS, starting with the pre-roll; *held
 * gets the part after the press. It streams to Hatch as it goes if it can.
 * If not, the note is kept in s_rec to send later, and streams from partway
 * if Hatch comes within reach. Returns false if Hatch failed the turn with no
 * kept note to fall back on (why says what failed). There is no start chirp:
 * anything played now would land on top of the first words.
 *
 * auto_turn: the wake word started this, not a button. Nobody has to release
 * it, so a silent wait gives up on its own instead of holding the mic.
 */
static bool record(bool barge_in, bool auto_turn, size_t *held, char *why, size_t cap)
{
    muse_state_set_mode(MUSE_MODE_LISTENING);
    muse_state_set_progress(0);
    s_rec_n = s_sent = 0;
    s_live = s_tried = false;
    s_note = s_direct = false;
    if (!s_rec || (muse_hatch_ready() && !s_held_count)) {
        go_live();
    }
    muse_state_set_caption(s_live ? MUSE_ZH("LISTENING...", "正在聆听…") : MUSE_ZH("RECORDING...", "正在录音…"));
    bool heard = false, ok = true;
    bool gave_up = false;   /* Hatch failed this note: it's kept, and goes later */
    bool auto_end = false;  /* 说完自动收尾，不是松手 */
    bool silent = false;    /* 叫了唤醒词，可后面一个字没说 */
    bool abandoned = false; /* 按住键，可后面一个字没说 */
    bool noting = false;    /* 这一轮已经变成录音豆了 */
    int said = 0, quiet = 0;
    int activity = 0;   /* 高于 VAD_SOUND_DB 的块数：判「是不是真没人」 */
    char text[96];
    rec_stats_t st = { 0 };

    size_t n = 0;
    if (barge_in) {
        /* Pressed during playback: the queued tail of the reply is still sounding. */
        for (int i = 0; i < SETTLE_CHUNKS; i++) {
            muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK);
        }
    } else {
        for (size_t i = 0; i < s_pre_fill; i++) {
            pre_get(i, s_chunk);
            take(&st, s_chunk);
            n += MUSE_AUDIO_CHUNK;
        }
    }
    size_t pre = n;
    bool released = false;
    size_t stop_at = MAX_FRAMES;
    while (n + MUSE_AUDIO_CHUNK <= stop_at) {
        if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) != ESP_OK) {
            break;
        }
        muse_state_set_level(muse_audio_level(s_chunk, MUSE_AUDIO_CHUNK));
        take(&st, s_chunk);
        /* 已经开过口了，就盯着静音：满 VAD_SILENCE_CHUNKS 块没声就当说完了。 */
        float db = muse_audio_dbfs(s_chunk, MUSE_AUDIO_CHUNK);
        if (db > VAD_SOUND_DB && activity < 100000) {
            activity++;
        }
        if (db > VAD_SPEECH_DB) {
            if (said < 1000) said++;
            quiet = 0;
        } else if (said >= VAD_SPEECH_CHUNKS && ++quiet >= VAD_SILENCE_CHUNKS) {
            if (!noting) {
                auto_end = true;   /* 录音豆不看这一条：要人再按一下才收 */
            }
        }
        /* Live transcript as the caption. A failure stops the streaming; the
         * kept note goes later, or without one the failure is the caption. */
        muse_hatch_ev_t ev;
        while (s_live && (ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            if (ev == MUSE_HATCH_EV_HEARD && text[0]) {
                heard = true;
                muse_state_set_caption("%s", text);
            } else if (ev == MUSE_HATCH_EV_ERROR) {
                ESP_LOGW(TAG, "muse: %s", text);
                muse_hatch_turn_cancel();
                s_live = false;
                gave_up = true;
                if (noting) {   /* the long note can't go on: cut it here, keep what there is */
                    noting = false;
                    s_direct = false;
                    stop_at = n + TAIL_FRAMES < MAX_FRAMES ? n + TAIL_FRAMES : MAX_FRAMES;
                }
                if (!s_rec) {
                    ok = false;
                    strlcpy(why, text, cap);
                    muse_state_set_caption("%s", text);
                }
            }
        }
        n += MUSE_AUDIO_CHUNK;
        bool tick = n % (MUSE_AUDIO_CHUNK * 5) == 0;
        /*
         * 录音豆：按着说满 6 秒就算一段长录音。松手不停，再按一下才结束；
         * 它一直直播给 Hatch，所以能一直录到两分钟的上限。
         */
#if !CONFIG_MUSE_RECORDER
        if (!noting && !released && !barge_in && !auto_turn && !gave_up && s_live
            && said >= VAD_SPEECH_CHUNKS && n >= pre + NOTE_HOLD_FRAMES) {
            noting = s_note = s_direct = true;
            stop_at = NOTE_MAX_FRAMES;
            ESP_LOGI(TAG, "录音豆：继续说，再按一下就结束（最多 %d 秒）", NOTE_MAX_FRAMES / MUSE_AUDIO_RATE);
            muse_state_set_caption("● 录音豆 0:00 · 再按一下结束");
        }
#endif
        if (tick && s_rec && !s_live && !gave_up && !noting && !s_held_count && muse_hatch_ready()) {
            ESP_LOGI(TAG, "Muse in reach: streaming the note so far");
            go_live();
        }
        muse_state_set_progress((float)n / (noting ? NOTE_MAX_FRAMES : MAX_FRAMES));
        size_t secs = n / MUSE_AUDIO_RATE;
        if (noting && tick) {
            muse_state_set_caption("● 录音豆 %d:%02d · 再按一下结束", (int)(secs / 60), (int)(secs % 60));
        } else if (!heard && ok && tick) {
            muse_state_set_caption(MUSE_ZH("%s %.1fs", "%s %.1f 秒"),
                                   s_live ? MUSE_ZH("LISTENING", "正在聆听") : MUSE_ZH("RECORDING", "正在录音"),
                                   (double)n / MUSE_AUDIO_RATE);
        }
        /*
         * Capture runs 60-80 ms behind real time and people let go on their
         * last syllable, so keep going briefly after release.
         */
        if (!noting && !released && got_event(MUSE_PTT_UP)) {
            released = true;
            stop_at = n + TAIL_FRAMES < MAX_FRAMES ? n + TAIL_FRAMES : MAX_FRAMES;
        }
        if (noting && got_event(MUSE_PTT_DOWN)) {   /* 再按一下：这才收工 */
            noting = false;
            released = true;
            stop_at = n + TAIL_FRAMES < NOTE_MAX_FRAMES ? n + TAIL_FRAMES : NOTE_MAX_FRAMES;
            ESP_LOGI(TAG, "录音豆：按停，%.1f 秒", (double)n / MUSE_AUDIO_RATE);
        }
        if (noting && quiet >= NOTE_SILENCE_CHUNKS) {   /* 人走开了：别对着空气录满两分钟 */
            noting = false;
            released = true;
            stop_at = n + TAIL_FRAMES < NOTE_MAX_FRAMES ? n + TAIL_FRAMES : NOTE_MAX_FRAMES;
            ESP_LOGI(TAG, "录音豆：静了 %d 秒，先收工",
                     NOTE_SILENCE_CHUNKS * MUSE_AUDIO_CHUNK / MUSE_AUDIO_RATE);
        }
        if (auto_end) {
            break;
        }
        /* 叫了名字却没接着说：4 秒内没达到有效说话帧数就收工，避免瞬态噪声锁死 60 秒。 */
        if (auto_turn && said < VAD_SPEECH_CHUNKS && n >= AUTO_QUIET_FRAMES) {
            silent = true;
            break;
        }
        /* 按着键却一直没声：松手键丢了也不至于录满 60 秒。 */
        if (!noting && !released && !auto_turn && said == 0
            && activity == 0 && n >= pre + SILENT_ABANDON_FRAMES) {
            abandoned = true;
            break;
        }
    }
    if (abandoned) {
        ESP_LOGI(TAG, "按了 %.1f 秒没声，收工", (double)(n - pre) / MUSE_AUDIO_RATE);
        muse_hatch_turn_cancel();
        drop_rec();
        muse_state_set_level(0);
        *held = 0;
        strlcpy(why, MUSE_ZH("NOTHING HEARD", "没有听清"), cap);
        return false;
    }
    if (silent) {
        ESP_LOGI(TAG, "叫了唤醒词，后面没说话，收工");
        muse_hatch_turn_cancel();
        drop_rec();
        muse_state_set_level(0);
        *held = 0;
        strlcpy(why, MUSE_ZH("NOTHING HEARD", "没有听清"), cap);
        return false;
    }
    if (auto_end) {
        ESP_LOGI(TAG, "自动断句：说了 %.1f 秒，静了 %.1f 秒",
                 (double)(said * MUSE_AUDIO_CHUNK) / MUSE_AUDIO_RATE,
                 (double)(quiet * MUSE_AUDIO_CHUNK) / MUSE_AUDIO_RATE);
    }
    if (s_note && !released) {
        ESP_LOGW(TAG, "录音豆到了 %d 秒上限，先收工", NOTE_MAX_FRAMES / MUSE_AUDIO_RATE);
    }
    muse_state_set_level(0);
    *held = n - pre;

    char tail[160];
    int tl = 0;
    size_t shown = st.chunks < 25 ? st.chunks : 25;
    for (size_t i = st.chunks - shown; i < st.chunks; i++) {
        tl += snprintf(tail + tl, sizeof(tail) - tl, " %.0f", st.tail_db[i % 25]);
    }
    ESP_LOGI(TAG, "end levels:%s", tail);
    float rms_db = st.frames ? 10.0f * log10f((float)(st.acc / st.frames / (32768.0 * 32768.0)) + 1e-10f) : -100.0f;
    ESP_LOGI(TAG, "recorded %.2fs%s: rms %.1f dBFS, peak %.1f dBFS, floor %.1f dBFS, %d clipped, gain %d dB",
             (double)n / MUSE_AUDIO_RATE, released ? "" : (auto_end ? " (auto)" : " (max)"),
             rms_db < -100.0f ? -100.0f : rms_db,
             20.0 * log10((st.peak + 1) / 32768.0), st.floor_db, st.clipped, muse_settings_mic_gain());
    return ok;
}

static void go_idle(const char *caption);

/*
 * Plays Hatch's reply as it arrives, with its text as the caption. Returns
 * true if interrupted by a new press. *delivered: the VM has the note.
 */
static bool hatch_reply(bool *delivered)
{
    muse_state_set_mode(MUSE_MODE_THINKING);
    muse_state_set_caption(MUSE_ZH("SENDING VOICE NOTE", "正在发送语音"));
    static int16_t buf[MUSE_AUDIO_CHUNK];
    static const int16_t silence[MUSE_AUDIO_CHUNK];
    static char text[MUSE_CAPTION_MAX];
    static char page[MUSE_CAPTION_MAX];
    bool done = false, speaking = false, replied = false;
    size_t played = 0;
    int64_t t0 = esp_timer_get_time();
    *delivered = false;
    for (;;) {
        muse_hatch_ev_t ev;
        while ((ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            switch (ev) {
            case MUSE_HATCH_EV_HEARD:
                if (!speaking && !replied) {
                    muse_state_set_caption("\"%s\"", text);
                }
                break;
            case MUSE_HATCH_EV_SENT:
                *delivered = true;
                if (!speaking && !replied) {
                    muse_state_set_caption(MUSE_ZH("NOTE SENT - WAITING FOR MUSE", "语音已发送 · 等待回复"));
                }
                break;
            case MUSE_HATCH_EV_REPLY:
                replied = *delivered = true;
                /* Once speech starts, the caption follows it. The event only
                 * has room for the page's start; the page itself comes below. */
                if (!speaking && !muse_hatch_turn_caption(played, page, sizeof(page))) {
                    muse_state_set_caption("%s", text);
                }
                break;
            case MUSE_HATCH_EV_DONE:
                done = *delivered = true;
                break;
            case MUSE_HATCH_EV_ERROR:
                ESP_LOGW(TAG, "muse: %s", text);
                muse_state_set_level(0);
                go_idle(text);
                return false;
            default:
                break;
            }
        }
        if (got_event(MUSE_PTT_DOWN)) {
            ESP_LOGI(TAG, "reply interrupted");
            muse_hatch_turn_cancel();
            muse_state_set_level(0);
            return true;
        }
        size_t n = muse_hatch_turn_read(buf, MUSE_AUDIO_CHUNK, speaking || done ? 0 : 20);
        if (n) {
            if (!speaking) {
                speaking = true;
                muse_state_set_mode(MUSE_MODE_SPEAKING);
                ESP_LOGI(TAG, "reply audio after %.2fs", (esp_timer_get_time() - t0) / 1e6);
            }
            muse_state_set_level(muse_audio_level(buf, n));
            muse_audio_write(buf, n);
            played += n;
        } else if (done) {
            break;
        } else if (speaking) {
            /* Between messages: keep the speaker fed so it doesn't replay stale DMA. */
            muse_state_set_level(0);
            muse_audio_write(silence, MUSE_AUDIO_CHUNK);
        }
        /* The page being said, or before the speech the reply's opening page. */
        if ((speaking || replied) && muse_hatch_turn_caption(played, page, sizeof(page))) {
            muse_state_set_caption("%s", page);
        }
    }
    muse_state_set_level(0);
    ESP_LOGI(TAG, "muse reply: %.2fs of audio, %.2fs total", (double)played / MUSE_AUDIO_RATE,
             (esp_timer_get_time() - t0) / 1e6);
    if (!played) {
        /* No speech (TTS unavailable): leave the reply text up for a moment. */
        vTaskDelay(pdMS_TO_TICKS(2500));
    }
    return false;
}

static void go_idle(const char *caption)
{
    muse_state_set_progress(0);
    muse_state_set_mode(MUSE_MODE_IDLE);
    muse_state_set_caption("%s", caption);
}

/* Why a press can't go to Hatch; voice notes only go there. */
static const char *not_ready_reason(void)
{
    muse_hatch_status_t st;
    muse_hatch_status(&st);
    switch (st.state) {
    case MUSE_HATCH_NOT_SET: return MUSE_ZH("SET UP MUSE FIRST", "请先配置语音服务");
    case MUSE_HATCH_OFFLINE: return MUSE_ZH("NO WI-FI", "无线网络未连接");
    default: return MUSE_ZH("CAN'T REACH MUSE", "无法连接语音服务");
    }
}

static volatile bool s_resting;

/*
 * Asleep on battery with nothing to do: power the codecs down (the loop rests
 * Wi-Fi alongside). They come back within one wait on waking, and a talk press
 * that woke Muse is kept for the loop (a note may follow). On USB power
 * nothing changes asleep.
 */
static void set_resting(bool rest)
{
    if (rest == s_resting) {
        return;
    }
    s_resting = rest;
    muse_audio_power(!rest);
    muse_hatch_set_resting(rest);
    if (rest) {
        /* Presses from before sleeping are stale, but not one that just woke Muse. */
        muse_input_event_t ev;
        while (xQueueReceive(s_queue, &ev, 0) == pdTRUE) {
            if (ev.wake) {
                xQueueSendToFront(s_queue, &ev, 0);
                break;
            }
        }
    } else {
        pre_reset();
    }
    ESP_LOGI(TAG, "%s", rest ? "resting: codecs off, Wi-Fi modem sleep" : "awake: codecs on");
}

/*
 * A press that woke the screen: listen from now, into the pre-roll, and
 * record only if it's still held after a tap's length. False if it was let
 * go sooner: it only woke Muse.
 */
static bool held_on_waking(void)
{
    s_settle = 0;   /* nothing played: no tail of Muse's own to skip */
    for (size_t n = 0; n < MIN_HELD_FRAMES; n += MUSE_AUDIO_CHUNK) {
        if (got_event(MUSE_PTT_UP)) {
            return false;
        }
        idle_capture();
    }
    return !got_event(MUSE_PTT_UP);
}

static void drop_rec(void)
{
    free(s_rec);
    s_rec = NULL;
}

#if HOLD_NOTES
/* True if a press is queued, left there for the loop; releases ahead of it are dropped. */
static bool press_waiting(void)
{
    muse_input_event_t ev;
    while (xQueuePeek(s_queue, &ev, 0) == pdTRUE) {
        if (ev.type == MUSE_PTT_DOWN) {
            return true;
        }
        xQueueReceive(s_queue, &ev, 0);
    }
    return false;
}

static void back_off(void)
{
    s_next_send_us = esp_timer_get_time() + s_send_backoff_us;
    s_send_backoff_us = s_send_backoff_us * 2 > RETRY_MAX_US ? RETRY_MAX_US : s_send_backoff_us * 2;
}

/* Saves the note just recorded to send later. `tried`: Hatch failed it, so it waits out the backoff. */
static void hold_rec(bool tried)
{
    if (s_rec_n == 0) {
        drop_rec();
        go_idle(MUSE_ZH("NOTHING HEARD", "没有听清"));
        return;
    }
    if (s_held_count >= HELD_MAX) {   /* can_record() leaves room: not expected */
        drop_rec();
        go_idle(MUSE_ZH("COULDN'T SAVE THE NOTE", "语音保存失败"));
        return;
    }
    int16_t *pcm = heap_caps_realloc(s_rec, s_rec_n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_held[s_held_count++] = (held_note_t){
        .pcm = pcm ? pcm : s_rec,
        .frames = s_rec_n,
        .at_us = esp_timer_get_time(),
        .tries = tried,
        .note = s_note,
    };
    s_rec = NULL;
    if (tried) {
        back_off();
    }
    ESP_LOGI(TAG, "saved a %.1fs note to send later (%d waiting)", (double)s_rec_n / MUSE_AUDIO_RATE, s_held_count);
    go_idle(tried ? MUSE_ZH("SAVED, WILL TRY AGAIN", "已保存 · 稍后重试")
                  : MUSE_ZH("SAVED, SENDS WHEN ONLINE", "已保存 · 联网后发送"));
}

static void drop_oldest(void)
{
    free(s_held[0].pcm);
    s_held_count--;
    memmove(s_held, s_held + 1, s_held_count * sizeof(s_held[0]));
    if (!s_held_count) {
        s_next_send_us = 0;
        s_send_backoff_us = RETRY_MIN_US;
    }
}

typedef enum {
    FED,
    FEED_FAILED,    /* the turn failed, or Hatch stopped taking audio */
    FEED_PRESSED,   /* a press is queued: it goes first */
} feed_t;

/*
 * Gives Hatch a note from *sent on, waiting for room as it goes, then ends
 * the turn. Stops for a press only if `yield`.
 */
static feed_t feed_rest(const int16_t *pcm, size_t frames, size_t *sent, bool yield)
{
    char text[96];
    int64_t moved = esp_timer_get_time();
    for (;;) {
        muse_hatch_ev_t ev;
        while ((ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            if (ev == MUSE_HATCH_EV_ERROR) {
                ESP_LOGW(TAG, "muse: %s", text);
                return FEED_FAILED;
            }
        }
        if (*sent == frames) {
            break;
        }
        if (yield && press_waiting()) {
            return FEED_PRESSED;
        }
        size_t n = muse_hatch_turn_audio_wait(pcm + *sent, frames - *sent, 100);
        *sent += n;
        int64_t now = esp_timer_get_time();
        if (n) {
            moved = now;
        } else if (now - moved > STALL_US) {
            ESP_LOGW(TAG, "Muse stopped taking the note");
            return FEED_FAILED;
        }
    }
    muse_hatch_turn_end();
    return FED;
}

/* Asleep: waits for the VM to have the note just sent. */
static bool wait_delivered(void)
{
    char text[96];
    int64_t give_up = esp_timer_get_time() + ACK_WAIT_US;
    while (esp_timer_get_time() < give_up) {
        muse_hatch_ev_t ev;
        while ((ev = muse_hatch_turn_event(text, sizeof(text))) != MUSE_HATCH_EV_NONE) {
            if (ev == MUSE_HATCH_EV_SENT || ev == MUSE_HATCH_EV_REPLY || ev == MUSE_HATCH_EV_DONE) {
                return true;
            }
            if (ev == MUSE_HATCH_EV_ERROR) {
                ESP_LOGW(TAG, "muse: %s", text);
                return false;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(TAG, "no word that the note arrived");
    return false;
}

/*
 * Sends the oldest saved note. Awake, it's a turn like any other, reply and
 * all; asleep (quiet), it's done once the VM has the note, and the reply
 * waits in the app. A press while it goes up comes first, and the note stays
 * saved. Returns true if a press interrupted the reply.
 */
static bool send_held(bool quiet)
{
    held_note_t *h = &s_held[0];
    ESP_LOGI(TAG, "sending a saved note%s: %.1fs, from %llds ago, try %d", quiet ? " (asleep)" : "",
             (double)h->frames / MUSE_AUDIO_RATE, (long long)((esp_timer_get_time() - h->at_us) / 1000000),
             h->tries + 1);
    if (!quiet) {
        muse_state_set_mode(MUSE_MODE_THINKING);
        muse_state_set_caption(MUSE_ZH("SENDING SAVED NOTE", "正在发送已保存的语音"));
    }
    muse_hatch_turn_begin();
    muse_hatch_turn_note(h->note);   /* a saved 录音豆 is still filed, not answered */
    size_t sent = 0;
    feed_t fed = feed_rest(h->pcm, h->frames, &sent, true);
    bool delivered = false, interrupted = false;
    if (fed == FED && quiet) {
        delivered = wait_delivered();
    } else if (fed == FED) {
        interrupted = hatch_reply(&delivered);
    }
    if (fed != FED || quiet) {
        muse_hatch_turn_cancel();   /* asleep, the reply is left for the app */
    }
    if (fed == FEED_PRESSED) {
        if (!quiet) {
            go_idle("");
        }
        return false;
    }
    const char *caption;
    if (delivered || interrupted) {
        drop_oldest();
        s_next_send_us = 0;   /* the next one right away */
        s_send_backoff_us = RETRY_MIN_US;
        if (quiet) {
            muse_state_set_caption(MUSE_ZH("SAVED NOTE SENT", "已保存的语音已发送"));
        }
        return interrupted;
    } else if (++h->tries >= HELD_TRIES) {
        ESP_LOGW(TAG, "giving up on a saved note after %d tries", h->tries);
        drop_oldest();
        caption = MUSE_ZH("COULDN'T SEND A SAVED NOTE", "未能发送已保存的语音");
    } else {
        back_off();
        caption = MUSE_ZH("SAVED NOTE: WILL TRY AGAIN", "语音已保存 · 稍后重试");
    }
    if (quiet) {
        muse_state_set_caption("%s", caption);
    } else {
        go_idle(caption);
    }
    return false;
}

/*
 * Whether to send a saved note now: Hatch within reach and the backoff over.
 * Coming within reach starts the backoff over. Keeps s_waiting too.
 */
static bool held_due(void)
{
    static bool was_ready = true;
    if (!s_held_count) {
        was_ready = true;
        s_waiting = false;
        return false;
    }
    int64_t now = esp_timer_get_time();
    s_waiting = now - s_held[0].at_us < HELD_KEEP_US;
    bool ready = muse_hatch_ready();
    if (ready && !was_ready) {
        s_next_send_us = 0;
        s_send_backoff_us = RETRY_MIN_US;
    }
    was_ready = ready;
    return ready && now >= s_next_send_us;
}
#endif

/*
 * After the release: the rest of the note goes to Hatch and the reply plays,
 * or if it can't go now it's saved to send later. Returns true if a press
 * interrupted the reply.
 */
static bool finish_note(void)
{
    bool delivered;
    if (s_note) {
        muse_hatch_turn_note(true);   /* 录音豆: the host files it instead of answering */
    }
#if HOLD_NOTES
    if (s_rec) {
        bool fed = false, interrupted = false;
        delivered = false;
        if (s_live && s_sent == s_rec_n) {
            muse_hatch_turn_end();   /* before the chirp, which takes ~90 ms */
            fed = true;
        }
        muse_audio_chirp(0);
        if (s_live && !fed) {
            /* Hatch is behind (still connecting, say): the rest from the kept note. */
            muse_state_set_mode(MUSE_MODE_THINKING);
            muse_state_set_caption(MUSE_ZH("SENDING VOICE NOTE", "正在发送语音"));
            fed = feed_rest(s_rec, s_rec_n, &s_sent, false) == FED;
            if (!fed) {
                muse_hatch_turn_cancel();
            }
        }
        if (fed) {
            interrupted = hatch_reply(&delivered);
        }
        if (delivered || interrupted) {
            drop_rec();
        } else {
            hold_rec(s_tried);
        }
        return interrupted;
    }
#endif
    muse_hatch_turn_end();   /* before the chirp, which takes ~90 ms */
    muse_audio_chirp(0);
    return hatch_reply(&delivered);
}

/*
 * Whether a press can record: Hatch within reach, or (HOLD_NOTES) set up
 * with room to save the note. If not, the caption says why.
 */
static bool can_record(void)
{
    if (!muse_wifi_connected()) {
        muse_wifi_apply();   /* retry now, not after the backoff */
    }
    bool ready = muse_hatch_ready();
#if HOLD_NOTES
    muse_hatch_status_t st;
    muse_hatch_status(&st);
    if (st.state == MUSE_HATCH_NOT_SET) {
        go_idle(MUSE_ZH("SET UP MUSE FIRST", "请先配置语音服务"));
        return false;
    }
    if ((!ready || s_held_count) && s_held_count >= HELD_MAX) {
        go_idle(MUSE_ZH("NOTES STILL WAITING TO SEND", "还有语音待发送"));
        return false;
    }
    if (ready && s_held_count) {
        s_next_send_us = 0;   /* the saved ones go first, right after */
    }
    s_rec = heap_caps_malloc(MAX_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_rec) {
        ESP_LOGE(TAG, "no memory to keep a note");
    }
#endif
    if (!ready && !s_rec) {
        go_idle(not_ready_reason());
        return false;
    }
    return true;
}

static void voice_task(void *arg)
{
    bool pending_down = false;
    muse_audio_selftest();
    bool was_long = false;
    for (;;) {
        if (muse_recorder_owns_audio()) {
            set_resting(false);
            muse_wifi_power(MUSE_WIFI_FULL);
            pending_down = false;
            if (!was_long) pre_reset();
            was_long = true;
            if (muse_audio_read(s_chunk, MUSE_AUDIO_CHUNK) == ESP_OK) {
                muse_recorder_capture(s_chunk, MUSE_AUDIO_CHUNK);
                muse_state_set_level(muse_audio_level(s_chunk, MUSE_AUDIO_CHUNK));
            } else {
                muse_recorder_audio_failed();
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            muse_input_event_t mark;
            while (xQueueReceive(s_queue, &mark, 0) == pdTRUE) {
                if (mark.type == MUSE_PTT_DOWN) muse_recorder_request(MUSE_REC_MARK, "重点");
            }
            continue;
        }
        if (was_long) { pre_reset(); was_long = false; }
        bool wake = false;
        bool auto_turn = false;   /* 唤醒词开的这一轮，不用松手 */
        if (!pending_down) {
            muse_input_event_t ev;
            bool asleep = muse_state_asleep();
            bool battery = muse_state_on_battery();
            bool rest = asleep && battery && !s_chirp && !s_mp3test && !s_loopback;
#if HOLD_NOTES
            /* A press goes first: send_held() leaves it queued and returns
             * without backing off, so retrying before it's read would spin. */
            if (held_due() && !press_waiting() && claim_short()) {
                set_resting(false);   /* full power while it goes, even asleep */
                muse_wifi_power(MUSE_WIFI_FULL);
                pending_down = send_held(asleep);
                release_short();
                pre_reset();
                if (!pending_down && !asleep && muse_state_mode(NULL) != MUSE_MODE_IDLE) {
                    muse_state_make_happy();
                    go_idle("");
                }
                continue;
            }
#endif
            set_resting(rest);
            /* On battery Wi-Fi rests with the codecs, and between turns dozes
             * between beacons as xiaozhi's idle does; a press wakes it fully. */
            muse_wifi_power(rest ? MUSE_WIFI_REST : battery ? MUSE_WIFI_DOZE : MUSE_WIFI_FULL);
            if (rest) {
                /* Wait for waking, USB power or a bench request without
                 * polling (the timeout is only a backstop, or a look for
                 * Wi-Fi to send saved notes), so the CPU can stay asleep. */
                muse_state_wait_awake(s_waiting ? HELD_POLL_MS : REST_BACKSTOP_MS);
                continue;
            }
            if (s_chirp) {
                s_chirp = false;
                muse_audio_chirp(1);
                pre_reset();
            }
            if (s_mp3test) {
                s_mp3test = false;
                int16_t *pcm = NULL;
                size_t n = muse_hatch_mp3_selftest(&pcm);
                for (size_t i = 0; i < n; i += MUSE_AUDIO_CHUNK) {
                    muse_audio_write(pcm + i, n - i < MUSE_AUDIO_CHUNK ? n - i : MUSE_AUDIO_CHUNK);
                }
                free(pcm);
                pre_reset();
            }
            if (s_loopback) {
                s_loopback = false;
                muse_audio_loopback_test(muse_settings_volume());
                pre_reset();
            }
            /* The 20 ms read paces this loop. */
            bool woke = idle_capture();
            bool pressed = xQueueReceive(s_queue, &ev, 0) == pdTRUE;
            if (pressed) {
                muse_state_poke();
            }
            if (!pressed || ev.type != MUSE_PTT_DOWN) {
                if (!woke) {
                    continue;
                }
                /* 叫了名字：响一声就开录，不用按。这一声的尾巴算在静音里。 */
                muse_audio_chirp(1);
                pre_reset();
                pending_down = true;
                auto_turn = true;
            } else {
                wake = ev.wake;
            }
        }
        if (!claim_short()) { pending_down = false; continue; }
        if (wake && !held_on_waking()) {
            release_short();
            continue;   /* a tap: it only woke Muse */
        }
        muse_wifi_power(MUSE_WIFI_FULL);
        if (!can_record()) {
            release_short();
            pending_down = false;
            continue;
        }
        size_t held;
        char why[96];
        bool ok = record(pending_down, auto_turn, &held, why, sizeof(why));
        pending_down = false;
        if (held < MIN_HELD_FRAMES && !wake && !auto_turn) {
            release_short();
            muse_hatch_turn_cancel();
            drop_rec();
            pre_reset();
            go_idle(MUSE_ZH("HOLD LONGER TO TALK", "请按住久一点再说话"));
            continue;
        }
        if (!ok) {
            release_short();
            pre_reset();
            go_idle(why);   /* Hatch failed it while recording */
            continue;
        }
        pending_down = finish_note();
        release_short();
        pre_reset();
        if (!pending_down && muse_state_mode(NULL) != MUSE_MODE_IDLE) {
            muse_state_make_happy();
            go_idle("");
        }
    }
}

esp_err_t muse_voice_start(QueueHandle_t queue)
{
    s_queue = queue;
    ESP_LOGI("muse_voice", "mem: free int %u, largest %u before wake",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    /* Codec first: its I2S DMA descriptors need a contiguous internal block,
       which the wake word model would otherwise fragment. */
    esp_err_t audio = muse_audio_init(muse_settings_volume(), muse_settings_mic_gain());
    ESP_LOGI("muse_voice", "mem: free int %u, largest %u after audio",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    muse_wake_start();   /* 唤醒词模型就位，语音任务一起来就能听 */
    ESP_LOGI("muse_voice", "mem: free int %u, largest %u after wake",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    s_pre = heap_caps_malloc(PRE_CHUNKS * sizeof(pre_chunk_t), MUSE_BIG_CAPS);
    if (!s_pre || audio != ESP_OK) {
        muse_state_set_mode(MUSE_MODE_ERROR);
        muse_state_set_caption(MUSE_ZH("AUDIO INIT FAILED", "音频初始化失败"));
        return ESP_FAIL;
    }
    esp_err_t recorder = muse_recorder_init();
    if (recorder != ESP_OK) ESP_LOGW(TAG, "TF recorder init failed: %s (short voice remains available)", esp_err_to_name(recorder));
    /* Stack in PSRAM if there is any (this task never writes flash) to spare internal RAM for Wi-Fi/BLE. */
    if (xTaskCreatePinnedToCoreWithCaps(voice_task, "muse_voice", 6144, NULL, 6, NULL, MUSE_AUDIO_CORE,
                                        MUSE_BIG_CAPS) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void muse_voice_set_monitor(bool on)
{
    s_monitor_db = -100.0f;
    s_monitor = on;
}

float muse_voice_monitor_db(void)
{
    return s_monitor_db;
}

void muse_voice_request_chirp(void)
{
    s_chirp = true;
    muse_state_nudge();
}

void muse_voice_request_loopback(void)
{
    s_loopback = true;
    muse_state_nudge();
}

void muse_voice_request_mp3test(void)
{
    s_mp3test = true;
    muse_state_nudge();
}

bool muse_voice_resting(void)
{
    return s_resting;
}

bool muse_voice_notes_waiting(void)
{
    return s_waiting;
}
