"""Compile the portable recorder journal/WAV code without IDF or hardware."""
import os
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
SOURCE = ROOT / "components" / "muse"
HARNESS = r'''
#include "muse_recorder_store.h"
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static unsigned u32(const unsigned char *p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24);
}
int main(int argc, char **argv) {
    assert(argc == 3);
    const char *kind = argv[1], *dir = argv[2];
    unsigned char raw[MUSE_REC_META_BYTES], header[44];
    if (!strcmp(kind, "format")) {
        assert(muse_rec_crc32("123456789", 9) == 0xcbf43926u);
        assert(muse_rec_session_valid("R123abcd-board"));
        assert(!muse_rec_session_valid("../escape"));
        assert(!muse_rec_session_valid(""));
        assert(muse_rec_wav_header(header, 16000));
        assert(!memcmp(header, "RIFF", 4) && !memcmp(header + 8, "WAVE", 4));
        assert(u32(header + 4) == 32036 && u32(header + 40) == 32000);
        assert(u32(header + 24) == 16000 && header[22] == 1 && header[34] == 16);
        assert(!muse_rec_wav_header(header, MUSE_REC_MAX_FRAMES + 1));
    } else if (!strcmp(kind, "journal")) {
        muse_rec_meta_t m = {.frames = 320, .segments = 1, .marker_count = 2,
                             .created_unix_ms = 1763200000123ULL};
        strcpy(m.session, "R123abcd-board");
        assert(muse_rec_meta_encode(raw, &m));
        muse_rec_meta_t n = {0};
        assert(muse_rec_meta_decode(raw, &n));
        assert(n.frames == 320 && n.marker_count == 2 && n.created_unix_ms == m.created_unix_ms);
        raw[50] ^= 1;
        assert(!muse_rec_meta_decode(raw, &n));
        m.next_upload = 2;
        assert(!muse_rec_meta_encode(raw, &m));
        m.next_upload = 0;
        assert(!muse_rec_meta_save(dir, &m));
        assert(m.generation == 1);
        m.frames = 640; m.next_upload = 1; m.markers_uploaded = 1;
        assert(!muse_rec_meta_save(dir, &m));
        assert(m.generation == 2);
        assert(!muse_rec_meta_load(dir, &n) && n.frames == 640 && n.next_upload == 1);
        char path[512]; snprintf(path, sizeof(path), "%s/STATE0.BIN", dir);
        FILE *f = fopen(path, "wb"); assert(f); assert(fwrite("torn", 1, 4, f) == 4); fclose(f);
        assert(!muse_rec_meta_load(dir, &n) && n.generation == 1 && n.frames == 320);
    } else if (!strcmp(kind, "wav")) {
        char path[512]; snprintf(path, sizeof(path), "%s/00000000.TMP", dir);
        assert(muse_rec_wav_header(header, 0));
        FILE *f = fopen(path, "wb"); assert(f);
        assert(fwrite(header, 1, 44, f) == 44);
        unsigned char pcm[27] = {0}; assert(fwrite(pcm, 1, sizeof(pcm), f) == sizeof(pcm)); fclose(f);
        unsigned frames = 0; assert(!muse_rec_wav_recover(path, &frames) && frames == 13);
        struct stat st; assert(!stat(path, &st) && st.st_size == 70);
        f = fopen(path, "rb"); assert(f); assert(fread(header, 1, 44, f) == 44); fclose(f);
        assert(u32(header + 40) == 26 && u32(header + 4) == 62);
        f = fopen(path, "r+b"); assert(f); fputc('X', f); fclose(f);
        assert(muse_rec_wav_recover(path, &frames) == EINVAL);
    } else if (!strcmp(kind, "scan") || !strcmp(kind, "scan_failure")) {
        char path[512];
        unsigned char pcm[640] = {0};
        for (unsigned seq = 0; seq < 2; ++seq) {
            snprintf(path, sizeof(path), "%s/%04u.WAV", dir, seq);
            FILE *f = fopen(path, "wb"); assert(f);
            if (seq == 1 && !strcmp(kind, "scan_failure")) {
                assert(fwrite("bad", 1, 3, f) == 3);
            } else {
                assert(muse_rec_wav_header(header, 0));
                assert(fwrite(header, 1, 44, f) == 44);
                assert(fwrite(pcm, 1, sizeof(pcm), f) == sizeof(pcm));
            }
            fclose(f);
        }
        unsigned frames = 77, segments = 88;
        if (!strcmp(kind, "scan_failure")) {
            assert(muse_rec_wav_scan(dir, 320, 320, 1, &frames, &segments) != 0);
            assert(frames == 77 && segments == 88); /* never publish a valid prefix */
        } else {
            assert(!muse_rec_wav_scan(dir, 320, 640, 2, &frames, &segments));
            assert(frames == 640 && segments == 2);
            frames = 77; segments = 88;
            assert(muse_rec_wav_scan(dir, 320, 960, 3, &frames, &segments) != 0);
            assert(frames == 77 && segments == 88); /* missing committed audio */
        }
    } else if (!strcmp(kind, "failure")) {
        muse_rec_meta_t m = {0}; strcpy(m.session, "valid");
        char path[512]; snprintf(path, sizeof(path), "%s/not-created", dir);
        assert(muse_rec_meta_save(path, &m) != 0 && m.generation == 0);
        assert(muse_rec_meta_load(path, &m) == ENOENT);
        m.flags = MUSE_REC_SYNCED;
        assert(!muse_rec_meta_encode(raw, &m));
    } else abort();
    return 0;
}
'''


class RecorderStoreTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="rec-store-", dir=os.environ.get("PI_SCRATCH_DIR"))
        cls.path = pathlib.Path(cls.temp.name)
        harness = cls.path / "test.c"
        harness.write_text(HARNESS)
        cls.binary = cls.path / "test-store"
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-Wall", "-Wextra", "-Werror",
                        "-I", str(SOURCE), str(harness), str(SOURCE / "muse_recorder_store.c"), "-o", str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, case):
        with tempfile.TemporaryDirectory(dir=self.path) as directory:
            subprocess.run([str(self.binary), case, directory], check=True)

    def test_pcm_format_and_session_validation(self):
        self.run_case("format")

    def test_alternating_journal_survives_torn_write(self):
        self.run_case("journal")

    def test_wav_length_repair_and_odd_tail(self):
        self.run_case("wav")

    def test_failed_commit_does_not_advance_generation(self):
        self.run_case("failure")

    def test_scan_repairs_all_parts_and_checks_durable_minimums(self):
        self.run_case("scan")

    def test_scan_failure_does_not_publish_audio_prefix(self):
        self.run_case("scan_failure")
