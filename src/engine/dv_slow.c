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

#include "dv_slow.h"
#include "dv_error.h"
#include "dv_subcode.h"

#include <stdlib.h>
#include <string.h>

enum { SPEED_UNKNOWN = 0, SPEED_SLOW, SPEED_OTHER };

#define IS_AUDIO(k) ((k) >= 6 && ((k) - 6) % 16 == 0)
#define IS_VIDEO(k) ((k) >= 6 && ((k) - 6) % 16 != 0)

static uint8_t *audio_block(uint8_t *f, int seq, int j)
{
    return f + (size_t)seq * DV_SEQ_SIZE + (size_t)(6 + j * 16) * DV_BLOCK_SIZE;
}
static const uint8_t *audio_block_c(const uint8_t *f, int seq, int j)
{
    return f + (size_t)seq * DV_SEQ_SIZE + (size_t)(6 + j * 16) * DV_BLOCK_SIZE;
}

/* The AAUX SOURCE CONTROL pack's PC3: direction (bit 7: forward) and speed, 0x20 normal, 0x7f
 * unknown (0x78 / 0x64 and their halves: the professional formats' coding). *copies: how often
 * a frame comes at that speed, 0 not known. */
static int speed_class(const uint8_t *f, int nseq, int *copies)
{
    *copies = 0;
    for (int i = 0; i < nseq; i++)
        for (int j = 0; j < 9; j++) {
            const uint8_t *b = audio_block_c(f, i, j);
            if (b[0] >> 5 != 3 || b[3] != DV_PACK_AAUX_SOURCE_CTRL)
                continue;
            int v = b[6] & 0x7f;
            if (v == 0x7f || v == 0)
                return SPEED_UNKNOWN;
            if (!(b[6] & 0x80))
                return SPEED_OTHER;
            if (v == 0x3c || v == 0x32)
                *copies = 2;
            else if (v < 0x20)
                *copies = (0x20 + v / 2) / v;
            return *copies ? SPEED_SLOW : SPEED_OTHER;
        }
    return SPEED_UNKNOWN;
}

static int timecode_of(const uint8_t *f, size_t len)
{
    dv_frame_info_t in;
    if (dv_subcode_parse_frame(f, len, &in) != 0 || !in.timecode.valid)
        return -1;
    return ((in.timecode.hour * 60 + in.timecode.minute) * 60 + in.timecode.second) * 32 + in.timecode.frame;
}

/* Percent of the video blocks that are the same. */
static int video_same(const uint8_t *a, const uint8_t *b, size_t len)
{
    unsigned same = 0, n = 0;
    for (size_t o = 0; o < len; o += DV_BLOCK_SIZE)
        if (IS_VIDEO(o / DV_BLOCK_SIZE % DV_SEQ_BLOCKS)) {
            n++;
            same += memcmp(a + o + 4, b + o + 4, DV_BLOCK_SIZE - 4) == 0;
        }
    return n ? (int)(same * 100 / n) : 0;
}

/* With both timecodes: they must agree, and the pictures not be altogether different (a timecode
 * that stands while the tape moves on). Without: most of the picture, damage allowed for. */
static int same_frame(const uint8_t *a, int tca, const uint8_t *b, int tcb, size_t len)
{
    if (tca >= 0 && tcb >= 0)
        return tca == tcb && video_same(a, b, len) >= 10;
    return video_same(a, b, len) >= 50;
}

int dv_slow_same_frame(const uint8_t *a, const uint8_t *b, size_t len)
{
    return same_frame(a, timecode_of(a, len), b, timecode_of(b, len), len);
}

/* The error code into one audio block, in the frame's sample size. */
static void block_mark_error(uint8_t *b, int bits)
{
    for (int i = 0; i < 72; i++)
        b[8 + i] = bits == 12 ? (i % 3 == 2 ? 0x00 : 0x80) : ((i & 1) ? 0x00 : 0x80);
}

static int block_is_error(const uint8_t *b, int bits)
{
    uint8_t e[DV_BLOCK_SIZE];
    block_mark_error(e, bits);
    return b[0] >> 5 != 3 || memcmp(b + 8, e + 8, 72) == 0;
}

/* Whether b has the sound of a: most of the audio blocks that are good in both. -1 no telling. */
static int same_sound(const uint8_t *a, const uint8_t *b, int nseq, int bits)
{
    int same = 0, n = 0;
    for (int i = 0; i < nseq; i++)
        for (int j = 0; j < 9; j++) {
            const uint8_t *x = audio_block_c(a, i, j), *y = audio_block_c(b, i, j);
            if (block_is_error(x, bits) || block_is_error(y, bits))
                continue;
            n++;
            same += memcmp(x + 8, y + 8, 72) == 0;
        }
    return n ? same * 2 > n : -1;
}

/* ---- the frame that is arriving ---------------------------------------------------------------- */

static int bufs(dv_slow_t *h)
{
    const size_t cap = (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE;
    if (!h->best) h->best = malloc(cap);
    if (!h->prev) h->prev = malloc(cap);
    if (!h->map) h->map = malloc(cap / DV_BLOCK_SIZE);
    if (!h->pcm) h->pcm = malloc(sizeof(*h->pcm) * DV_SLOW_COPIES * DV_AUDIO_MAX_PAIR_SAMPLES);
    return h->best && h->prev && h->map && h->pcm ? 0 : -1;
}

/* A copy's samples behind those of the copies before. */
static void pcm_add(dv_slow_t *h, const uint8_t *f)
{
    dv_audio_pcm_t *p = malloc(sizeof(*p));
    if (p && dv_audio_extract(f, h->len, p) == 0 && p->valid) {
        if (h->pcm_copies == DV_SLOW_COPIES) {
            int k = h->pcm_len[0];
            memmove(h->pcm, h->pcm + k, sizeof(*h->pcm) * (size_t)(h->pcm_n - k));
            memmove(h->pcm_len, h->pcm_len + 1, sizeof(h->pcm_len[0]) * (DV_SLOW_COPIES - 1));
            h->pcm_n -= k;
            h->pcm_copies--;
        }
        for (int i = 0; i < p->pair1_samples; i++) {
            int16_t *s = h->pcm[h->pcm_n + i];
            s[0] = p->pair1[2 * i];
            s[1] = p->pair1[2 * i + 1];
            s[2] = p->pair2[2 * i];
            s[3] = p->pair2[2 * i + 1];
        }
        h->pcm_n += p->pair1_samples;
        h->pcm_len[h->pcm_copies++] = p->pair1_samples;
    }
    free(p);
}

static int audio_bits(const uint8_t *f, size_t len, dv_frame_info_t *in)
{
    return dv_subcode_parse_frame(f, len, in) == 0 && in->audio.valid ? in->audio.bits : 0;
}

static void copy_add(dv_slow_t *h, const uint8_t *f, int first)
{
    const int nseq = (int)(h->len / DV_SEQ_SIZE);
    dv_frame_info_t in;
    int bits = audio_bits(f, h->len, &in);
    if (first) {
        memcpy(h->best, f, h->len);
        dv_error_block_map(h->best, h->len, NULL, 0, h->map);
        memset(h->aerr, 0, sizeof(h->aerr));
        h->copies = h->pcm_n = h->pcm_copies = h->same_sound = h->other_sound = h->done = 0;
    } else {
        uint8_t m[DV_SEQ_COUNT_PAL * DV_SEQ_BLOCKS];
        int bad = 0;
        for (size_t i = 0; i < h->len / DV_BLOCK_SIZE && !bad; i++)
            bad = h->map[i] > DV_BLOCK_SUSPECT;
        /* TODO: this loop and the one in merge_into() (pin_retry.c) could become one function next to the
         * grading (dv_error.h), something like dv_error_merge(best, map, other, other_map, len, audio);
         * audio: by block, all of it or none (the retry's audio_whole). */
        if (bad && dv_error_block_map(f, h->len, NULL, 0, m) >= 0)
            for (size_t i = 0; i < h->len / DV_BLOCK_SIZE; i++)
                if (m[i] < h->map[i]) {
                    memcpy(h->best + i * DV_BLOCK_SIZE, f + i * DV_BLOCK_SIZE, DV_BLOCK_SIZE);
                    h->map[i] = m[i];
                }
        int s = bits ? same_sound(h->prev, f, nseq, bits) : -1;
        h->same_sound += s == 1;
        h->other_sound += s == 0;
    }
    for (int i = 0; bits && i < nseq; i++)
        for (int j = 0; j < 9; j++)
            h->aerr[i][j] |= (uint8_t)block_is_error(audio_block_c(f, i, j), bits);
    pcm_add(h, f);
    memcpy(h->prev, f, h->len);
    h->copies++;
    h->copies_in++;
}

/* The packs as a play at normal speed has them: the speed, "no information" about the recording
 * and about the audio mode (a player may mute it), the FF / FS flags ("one field shown twice"). */
static void fix_packs(uint8_t *f, int nseq)
{
    for (int i = 0; i < nseq; i++) {
        for (int j = 0; j < 9; j++) {
            uint8_t *b = audio_block(f, i, j);
            if (b[0] >> 5 != 3)
                continue;
            if (b[3] == DV_PACK_AAUX_SOURCE_CTRL) {
                int v = b[6] & 0x7f;
                if (v == 0x3c || v == 0x32)
                    b[6] = (uint8_t)(0x80 | v * 2);
                else if (v < 0x20 || v == 0x7f)
                    b[6] = 0xa0;
                if (b[5] == 0xff)
                    b[5] = 0xcf;
            } else if (b[3] == DV_PACK_AAUX_SOURCE && (b[5] & 0x0f) == 0x0f && (b[6] & 0x1f) == 0) {
                b[5] = (uint8_t)((b[5] & 0xf0) | (i >= nseq / 2));  /* 2 channels: CH1, CH2 */
            }
        }
        for (int k = 3; k < 6; k++) {
            uint8_t *b = f + (size_t)i * DV_SEQ_SIZE + (size_t)k * DV_BLOCK_SIZE;
            for (int s = 0; b[0] >> 5 == 2 && s < DV_VAUX_PACKS_PER_BLOCK; s++)
                if (b[3 + 5 * s] == DV_PACK_VAUX_SOURCE_CTRL && !(b[3 + 5 * s + 3] & 0x80))
                    b[3 + 5 * s + 3] |= 0xC0;
        }
    }
}

/* ---- slowed sound --------------------------------------------------------------------------------- */

/* Which of every two samples from s on are means of their neighbours (0 or 1), -1 no telling (silence). */
static int means_at(const int16_t (*s)[4], int n)
{
    int hit[2] = { 0, 0 }, all = 0;
    for (int k = 1; k + 1 < n; k++)
        for (int c = 0; c < 2; c++) {
            int d = 2 * s[k][c] - s[k - 1][c] - s[k + 1][c];
            hit[k & 1] += d >= -2 && d <= 2;
            all += !(k & 1);
        }
    int diff = hit[0] - hit[1];
    return diff > all / 10 ? 0 : -diff > all / 10 ? 1 : -1;
}

/* The tape's samples from the last n copies: every n-th one. */
static void take_samples(dv_slow_t *h, int n)
{
    int from = 0;
    for (int i = 0; i < h->pcm_copies - n; i++)
        from += h->pcm_len[i];
    const int16_t (*s)[4] = (const int16_t (*)[4])(h->pcm + from);
    int cnt = h->pcm_n - from, at = 0;
    if (n == 2) {
        int m = means_at(s, cnt);
        if (m >= 0)
            h->parity = !m;
        at = h->parity;
    }
    const int cap = (int)(sizeof(h->fifo) / sizeof(h->fifo[0]));
    for (; at < cnt && h->fifo_n < cap; at += n)
        memcpy(h->fifo[h->fifo_n++], s[at], sizeof(h->fifo[0]));
    if (n == 2 && (cnt & 1))
        h->parity = !h->parity;     /* should the next copies tell nothing */
}

/* The sound of the last n copies into best. */
static void insert_sound(dv_slow_t *h, int n)
{
    const int nseq = (int)(h->len / DV_SEQ_SIZE);
    dv_frame_info_t in;
    int bits = audio_bits(h->best, h->len, &in), lo, hi;
    dv_audio_pcm_t *p = malloc(sizeof(*p));
    if (p && bits && dv_audio_sample_range(nseq == DV_SEQ_COUNT_PAL, in.audio.sample_rate, bits, &lo, &hi) == 0) {
        take_samples(h, n);
        int cnt = h->fifo_n < lo ? lo : h->fifo_n > hi ? hi : h->fifo_n;
        static const int16_t none[4];
        memset(p, 0, sizeof(*p));
        p->valid = 1;
        p->sample_rate = in.audio.sample_rate;
        p->four_channel = bits == 12 && in.audio.channels == 4;
        p->pair1_samples = cnt;
        p->pair2_samples = p->four_channel ? cnt : 0;
        for (int i = 0; i < cnt; i++) {
            const int16_t *s = i < h->fifo_n ? h->fifo[i] : h->fifo_n ? h->fifo[h->fifo_n - 1] : none;
            p->pair1[2 * i] = s[0];
            p->pair1[2 * i + 1] = s[1];
            p->pair2[2 * i] = s[2];
            p->pair2[2 * i + 1] = s[3];
        }
        int left = h->fifo_n > cnt ? h->fifo_n - cnt : 0;
        memmove(h->fifo[0], h->fifo[h->fifo_n - left], (size_t)left * sizeof(h->fifo[0]));
        h->fifo_n = left;
        if (dv_audio_insert(h->best, h->len, p) == 0)
            for (int i = 0; i < nseq; i++)
                for (int j = 0; j < 9; j++)
                    if (h->aerr[i][j])
                        block_mark_error(audio_block(h->best, i, j), bits);
    }
    free(p);
}

/* ---- a tape frame is complete ------------------------------------------------------------------- */

/* Copies per frame, the middle one of the last frames; 0 not known. */
static int typical_copies(const dv_slow_t *h)
{
    int n = h->nruns < DV_SLOW_RUNS ? h->nruns : DV_SLOW_RUNS, cnt[DV_SLOW_STILL + 1] = { 0 }, seen = 0;
    if (n < 3)
        return 0;
    for (int i = 0; i < n; i++)
        cnt[h->runs[i]]++;
    for (int k = 0; k <= DV_SLOW_STILL; k++)
        if ((seen += cnt[k]) * 2 >= n)
            return k;
    return 0;
}

static void finish(dv_slow_t *h, int at_end, dv_slow_out_fn out, void *user)
{
    if (!h->len || h->done)
        return;
    h->done = 1;
    int said, nseq = (int)(h->len / DV_SEQ_SIZE);
    int cls = speed_class(h->best, nseq, &said);
    if (h->copies > 1 && (h->same_sound || h->other_sound)) {
        dv_slow_audio_t a = h->same_sound >= h->other_sound ? DV_SLOW_AUDIO_REPEATED : DV_SLOW_AUDIO_SLOWED;
        if (a != h->audio) {
            h->fifo_n = 0;
            h->audio = a;
        }
    }
    int slow = cls == SPEED_SLOW || h->copies > 1 || (cls == SPEED_UNKNOWN && dv_slow_now(h));
    h->sound = DV_SLOW_SOUND_TAPE;
    if (!slow) {
        h->passed++;
    } else {
        /* (one copy at the start does not tell which sound it is, but that others are missing) */
        if (h->audio == DV_SLOW_AUDIO_SLOWED || (h->audio == DV_SLOW_AUDIO_UNKNOWN && said > h->copies)) {
            h->sound = DV_SLOW_SOUND_LATE;
            int n = said ? said : typical_copies(h);
            if (!n)
                n = h->copies < 2 ? 2 : h->copies > DV_SLOW_COPIES ? DV_SLOW_COPIES : h->copies;
            if (h->pcm_copies >= n) {
                insert_sound(h, n);
            } else {
                /* the last copies of one where the stream begins, or the first where it ends: no loss */
                if (at_end || !h->out)
                    return;
                dv_frame_info_t in;
                int bits = audio_bits(h->best, h->len, &in);
                for (int i = 0; bits && i < nseq; i++)
                    for (int j = 0; j < 9; j++)
                        block_mark_error(audio_block(h->best, i, j), bits);
                h->fifo_n = 0;
                h->incomplete++;
            }
        } else if (h->audio == DV_SLOW_AUDIO_UNKNOWN) {
            h->sound = DV_SLOW_SOUND_UNSURE;
        }
        fix_packs(h->best, nseq);
    }
    h->out++;
    out(user, h->best, h->len);
}

void dv_slow_push(dv_slow_t *h, const uint8_t *frame, size_t len, dv_slow_out_fn out, void *user)
{
    if ((len != DV_SEQ_COUNT_PAL * DV_SEQ_SIZE && len != DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE) || bufs(h) != 0) {
        dv_slow_flush(h, 0, out, user);
        h->sound = DV_SLOW_SOUND_TAPE;
        out(user, frame, len);   /* no whole frame: the session counts it */
        return;
    }
    int tc = timecode_of(frame, len);
    if (h->len == len && same_frame(h->prev, h->tc, frame, tc, len)) {
        if (h->copies >= DV_SLOW_STILL) {
            finish(h, 0, out, user);
            out(user, frame, len);
            return;
        }
        copy_add(h, frame, 0);
        if (h->tc < 0)
            h->tc = tc;
        return;
    }
    if (h->len) {
        finish(h, 0, out, user);
        /* the first frame's copies say little: a still picture until the deck moves, or some of them */
        if (h->nruns >= 0 && h->copies < DV_SLOW_STILL)
            h->runs[h->nruns % DV_SLOW_RUNS] = h->copies;
        if (h->copies < DV_SLOW_STILL && ++h->nruns >= 2 * DV_SLOW_RUNS)
            h->nruns = DV_SLOW_RUNS;
    }
    h->len = len;
    h->tc = tc;
    copy_add(h, frame, 1);
}

void dv_slow_flush(dv_slow_t *h, int at_end, dv_slow_out_fn out, void *user)
{
    finish(h, at_end, out, user);
}

double dv_slow_speed(const dv_slow_t *h)
{
    int n = h->nruns < DV_SLOW_RUNS ? h->nruns : DV_SLOW_RUNS, sum = 0;
    if (n < 3)
        return 0;
    for (int i = 0; i < n; i++)
        sum += h->runs[i];
    return (double)n / sum;
}

double dv_slow_speed_steady(const dv_slow_t *h)
{
    int sum = 0;
    if (h->nruns < DV_SLOW_STEADY + 2)
        return 0;
    for (int i = 1; i <= DV_SLOW_STEADY; i++)
        sum += h->runs[(h->nruns - i) % DV_SLOW_RUNS];
    return (double)DV_SLOW_STEADY / sum;
}

int dv_slow_now(const dv_slow_t *h)
{
    double v = dv_slow_speed(h);
    return v > 0 && v < 0.75;
}

void dv_slow_restart_speed(dv_slow_t *h)
{
    h->nruns = -1;
}

void dv_slow_reset(dv_slow_t *h)
{
    h->len = 0;
    h->done = h->copies = h->fifo_n = h->parity = 0;
    h->nruns = -1;
    h->audio = DV_SLOW_AUDIO_UNKNOWN;
    h->out = h->copies_in = h->passed = h->incomplete = 0;
}

void dv_slow_free(dv_slow_t *h)
{
    free(h->best);
    free(h->prev);
    free(h->map);
    free(h->pcm);
    memset(h, 0, sizeof(*h));
}
