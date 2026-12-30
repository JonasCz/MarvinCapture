/*
 * Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * ctest: AUX-V (IEC 61834-11: the tape's timecode, recording date and rec start marks) end to end on
 * the replay device, on a tape as the Canon HV10 makes it: 00:00:00:00 in every GOP header, a camera
 * clock and a timecode that run on across a new recording, and only the date and the rec start mark to
 * tell it. The tape is hdv-repair.ts (6 s) with its GOP timecodes zeroed and an AUX-V pack put in for the
 * first picture of every GOP, 1 to 6 pictures behind it as a Canon sends them; at frame 70 the recording time jumps by 217 s.
 *   - the status shows the tape's timecode and the recording date;
 *   - with scene split two files, the second from frame 70 on;
 *   - MOV and MKV: the timecode of their first frame and the recording date in the file;
 *   - the repaired transport stream: the same bytes as the raw one, split and not.
 *
 * Usage: test_replay_hdv_auxv <hdv-repair.ts>
 */

#include "replay_test_util.h"

#include <libavformat/avformat.h>

#define TS 188
#define CUT 70          /* the first frame of the second recording: a GOP starts there */

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        fprintf(stderr, "no file %s\n", path);
    CHECK(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    CHECK(n > 0);
    uint8_t *d = malloc((size_t)n);
    CHECK(d && fread(d, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    *size = (size_t)n;
    return d;
}

static uint8_t bcd(int v) { return (uint8_t)(v / 10 << 4 | v % 10); }

/* One TS packet with the video frame pack for the pictures from dts on, tape frame n. */
static void auxv_packet(uint8_t *p, int64_t dts, int n, unsigned cc)
{
    memset(p, 0xFF, TS);
    p[0] = 0x47; p[1] = 0x48; p[2] = 0x11; p[3] = (uint8_t)(0x10 | (cc & 15));
    uint8_t *h = p + 4, *b = h + 6;     /* b[i]: byte i + 1 of Table 43 */
    h[0] = h[1] = 0; h[2] = 1; h[3] = 0xBF; h[4] = 0; h[5] = 59;
    memset(b, 0, 59);
    b[0] = 0x44; b[1] = 0x39; b[5] = 3; b[6] = 1;
    for (int i = 0; i < 5; i++)
        b[10 + i] = (uint8_t)(dts >> (8 * i));
    b[21] = 0x33;
    b[30] = 7;
    int t = 10 * 60 * 25 + n, clock = 16 * 3600 + 7 * 60 + (n + 10) / 25 + (n >= CUT ? 217 : 0);
    b[31] = (uint8_t)(0xC0 | bcd(t % 25));
    b[32] = (uint8_t)(0x80 | bcd(t / 25 % 60));
    b[33] = (uint8_t)(0x80 | bcd(t / 1500));
    b[34] = 0xC0;
    b[35] = 0xFF;
    b[36] = 0xC0 | 0x16; b[37] = 0xE2; b[38] = 0x08;
    b[39] = 0xFF;
    b[40] = (uint8_t)(0x80 | bcd(clock % 60));
    b[41] = (uint8_t)(0x80 | bcd(clock / 60 % 60));
    b[42] = (uint8_t)(0xC0 | bcd(clock / 3600));
    b[43] = n == CUT ? 0x10 : 0x30;
}

static void make_tape(const char *src, const char *out)
{
    size_t size;
    uint8_t *d = read_file(src, &size);
    FILE *f = fopen(out, "wb");
    CHECK(f);
    int frame = 0, gops = 0, due = -1;       /* due: pictures until the pack goes out */
    uint8_t a[TS];
    for (size_t i = 0; i + TS <= size; i += TS) {
        uint8_t *p = d + i;
        const uint8_t *h = p + 4 + ((p[3] & 0x20) ? 1 + p[4] : 0);
        if (((p[1] & 0x1F) << 8 | p[2]) == 0x810 && (p[1] & 0x40)) {
            uint8_t *g = NULL;
            for (uint8_t *q = p + 4; q + 8 <= p + TS && !g; q++)
                if (!q[0] && !q[1] && q[2] == 1 && q[3] == 0xB8)
                    g = q;
            if (due > 0 && --due == 0)
                CHECK(fwrite(a, 1, TS, f) == TS);
            if (g) {
                g[4] = 0; g[5] = 0x08; g[6] = 0; g[7] &= 0x7F;
                const uint8_t *t = (h[7] & 0x40) ? h + 14 : h + 9;
                int64_t dts = ((int64_t)(t[0] & 14) << 29) | (t[1] << 22) | ((t[2] & 254) << 14) | (t[3] << 7) | (t[4] >> 1);
                CHECK(due <= 0);
                auxv_packet(a, dts, frame, (unsigned)gops);
                due = 1 + gops++ % 6;
            }
            frame++;
        }
        CHECK(fwrite(p, 1, TS, f) == TS);
    }
    CHECK(frame == 150 && gops > 10);
    fclose(f);
    free(d);
}

static void capture(const char *tape, const char *base, marvin_format_t fmt, int split, marvin_status_snapshot_t *snap)
{
    marvin_session_t *s = marvin_test_open_replay(tape);
    marvin_test_prepare_dv(s);
    memset(snap, 0, sizeof(*snap));
    snap->size = sizeof(*snap);
    int is_hdv = 0;
    for (int i = 0; i < 100 && !is_hdv; i++) {
        marvin_get_status(s, snap);
        is_hdv = snap->stream_kind == MARVIN_KIND_HDV;
        if (!is_hdv)
            marvin_test_sleep_ms(50);
    }
    CHECK(is_hdv);
    CHECK(marvin_deck(s, MARVIN_DECK_CMD_REW) == MARVIN_OK);
    int stopped = 0;
    for (int i = 0; i < 300 && !stopped; i++) {
        marvin_test_sleep_ms(20);
        marvin_get_status(s, snap);
        stopped = snap->deck == MARVIN_DECK_STOPPED;
    }
    CHECK(stopped);
    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    snprintf(opts.path, sizeof(opts.path), "%s", base);
    opts.format_hdv = fmt;
    opts.scene_split = split;
    CHECK(marvin_deck(s, MARVIN_DECK_CMD_PLAY) == MARVIN_OK);
    CHECK(marvin_capture_start(s, &opts, 1) == MARVIN_OK);
    marvin_test_wait_capture_end(s, 30000, snap);
    CHECK(snap->state == MARVIN_STATE_READY);
    CHECK(snap->frames_error == 0);
    marvin_close(s);
}

/* A file's timecode and recording date tags. */
static void tags(const char *path, const char *date_key, char tc[32], char date[32])
{
    AVFormatContext *fc = NULL;
    CHECK(avformat_open_input(&fc, path, NULL, NULL) >= 0);
    CHECK(avformat_find_stream_info(fc, NULL) >= 0);
    tc[0] = date[0] = 0;
    const AVDictionaryEntry *e;
    for (unsigned i = 0; i < fc->nb_streams; i++)
        if ((e = av_dict_get(fc->streams[i]->metadata, "timecode", NULL, 0)))
            snprintf(tc, 32, "%s", e->value);
    if ((e = av_dict_get(fc->metadata, date_key, NULL, 0)))
        snprintf(date, 32, "%s", e->value);
    avformat_close_input(&fc);
    printf("%s: timecode \"%s\", recorded \"%s\"\n", path, tc, date);
}

static void same(const char *a, const char *b)
{
    size_t na, nb;
    uint8_t *da = read_file(a, &na), *db = read_file(b, &nb);
    printf("%s %zu bytes, %s %zu bytes\n", a, na, b, nb);
    CHECK(na == nb && memcmp(da, db, na) == 0);
    free(da);
    free(db);
}

int main(int argc, char **argv)
{
    marvin_test_setenv("MARVIN_REPLAY_FAST", "1");
    CHECK(argc == 2);
    marvin_test_require_fixture(argv[1]);
    static const char *const old[] = { "auxv.m2t", "auxv_r.m2t", "auxv_s-0001.m2t", "auxv_s-0002.m2t", "auxv_s-0003.m2t",
        "auxv_rs-0001.m2t", "auxv_rs-0002.m2t", "auxv_rs-0003.m2t", "auxv_m-0001.mov", "auxv_m-0002.mov", "auxv_m-0003.mov",
        "auxv_k-0001.mkv", "auxv_k-0002.mkv", "auxv_k-0003.mkv" };
    for (size_t i = 0; i < sizeof(old) / sizeof(old[0]); i++)
        remove(old[i]);
    const char *tape = "auxv_tape.ts";
    make_tape(argv[1], tape);
    marvin_status_snapshot_t st;

    capture(tape, "auxv_s", MARVIN_FMT_HDV_TS, 1, &st);
    printf("status at the end: timecode %s, recorded %s\n", st.timecode, st.rec_datetime);
    CHECK(strncmp(st.timecode, "00:10:05:", 9) == 0);
    CHECK(strncmp(st.rec_datetime, "2008-02-16 16:10:4", 18) == 0);
    CHECK(marvin_test_file_exists("auxv_s-0002.m2t") && !marvin_test_file_exists("auxv_s-0003.m2t"));
    {
        size_t n;
        uint8_t *d = read_file("auxv_s-0002.m2t", &n);
        /* where its first picture is on the tape, by the DTS */
        int64_t first = -1, tape0 = -1;
        size_t tn;
        uint8_t *t = read_file(tape, &tn);
        for (int k = 0; k < 2; k++) {
            const uint8_t *q = k ? t : d;
            for (size_t i = 0; i + TS <= (k ? tn : n); i += TS)
                if ((q[i + 1] & 0x5F) == 0x48 && q[i + 2] == 0x10) {
                    const uint8_t *h = q + i + 4 + ((q[i + 3] & 0x20) ? 1 + q[i + 4] : 0);
                    const uint8_t *c = (h[7] & 0x40) ? h + 14 : h + 9;
                    *(k ? &tape0 : &first) = ((int64_t)(c[0] & 14) << 29) | (c[1] << 22) | ((c[2] & 254) << 14) | (c[3] << 7) | (c[4] >> 1);
                    break;
                }
        }
        printf("the second file starts at frame %lld\n", (long long)(first - tape0) / 3600);
        CHECK_EQ_I((first - tape0) / 3600, CUT);
        free(d);
        free(t);
    }

    char tc[32], date[32];
    capture(tape, "auxv_m", MARVIN_FMT_HDV_MOV, 0, &st);
    CHECK(marvin_test_file_exists("auxv_m-0002.mov") && !marvin_test_file_exists("auxv_m-0003.mov"));
    tags("auxv_m-0001.mov", "date", tc, date);
    CHECK(strncmp(tc, "00:10:0", 7) == 0 && strncmp(date, "2008-02-16 16:07:0", 18) == 0);
    tags("auxv_m-0002.mov", "date", tc, date);
    CHECK(strncmp(tc, "00:10:0", 7) == 0 && strncmp(date, "2008-02-16 16:10:4", 18) == 0);
    capture(tape, "auxv_k", MARVIN_FMT_HDV_MKV, 0, &st);
    tags("auxv_k-0001.mkv", "DATE_RECORDED", tc, date);
    CHECK(strncmp(tc, "00:10:0", 7) == 0 && strncmp(date, "2008-02-16 16:07:0", 18) == 0);

    capture(tape, "auxv_rs", MARVIN_FMT_HDV_TS_REPAIR, 1, &st);
    CHECK(!marvin_test_file_exists("auxv_rs-0003.m2t"));
    same("auxv_s-0001.m2t", "auxv_rs-0001.m2t");
    same("auxv_s-0002.m2t", "auxv_rs-0002.m2t");
    capture(tape, "auxv", MARVIN_FMT_HDV_TS, 0, &st);
    capture(tape, "auxv_r", MARVIN_FMT_HDV_TS_REPAIR, 0, &st);
    CHECK(!marvin_test_file_exists("auxv_r-0001.m2t"));
    same("auxv.m2t", "auxv_r.m2t");
    printf("OK\n");
    return 0;
}
