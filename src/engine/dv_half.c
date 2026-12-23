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

#include "dv_half.h"
#include "dv_error.h"
#include "dv_subcode.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SLOW_MEMORY 25          /* frames without a pair after which the deck no longer counts as slow */
#define EXTRA_COPIES 8          /* that many more copies are dropped; then it is a still frame, which the
                                   session must see (pin_playdir.h) */

enum { SPEED_UNKNOWN = 0, SPEED_SLOW, SPEED_OTHER };

static uint8_t *audio_block(uint8_t *f, int seq, int j)
{
    return f + (size_t)seq * DV_SEQ_SIZE + (size_t)(6 + j * 16) * DV_BLOCK_SIZE;
}

/* The AAUX SOURCE CONTROL pack's PC3: direction (bit 7: forward) and speed. Normal is 0x20, and
 * 0x78 / 0x64 (4 per frame a second) in the professional formats' coding. */
static int speed_class(const uint8_t *f, int nseq)
{
    for (int i = 0; i < nseq; i++)
        for (int j = 0; j < 9; j++) {
            const uint8_t *b = f + (size_t)i * DV_SEQ_SIZE + (size_t)(6 + j * 16) * DV_BLOCK_SIZE;
            if (b[0] >> 5 != 3 || b[3] != DV_PACK_AAUX_SOURCE_CTRL)
                continue;
            int v = b[6] & 0x7f;
            if (v == 0x7f || v == 0)
                return SPEED_UNKNOWN;
            return (b[6] & 0x80) && (v < 0x20 || v == 0x3c || v == 0x32) ? SPEED_SLOW : SPEED_OTHER;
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

/* Most video blocks are the same (damage in one of the two allowed for). */
static int same_video(const uint8_t *a, const uint8_t *b, size_t len)
{
    unsigned same = 0, n = 0;
    for (size_t o = 0; o < len; o += DV_BLOCK_SIZE) {
        size_t k = o / DV_BLOCK_SIZE % DV_SEQ_BLOCKS;
        if (k < 6 || (k - 6) % 16 == 0)
            continue;
        n++;
        same += memcmp(a + o + 4, b + o + 4, DV_BLOCK_SIZE - 4) == 0;
    }
    return same * 2 > n;
}

/* ---- the audio ------------------------------------------------------------------------------- */

static void audio_restart(dv_half_t *h)
{
    h->layout = 0;
    h->odd = 0;
    h->hist_n = 0;
    h->fifo_n = 0;
}

/* Windowed sinc (Blackman) at a quarter of the sample rate, gain 1. */
static void make_taps(dv_half_t *h)
{
    const double pi = 3.14159265358979323846;
    const int mid = DV_HALF_TAPS / 2;
    double t[DV_HALF_TAPS], sum = 0;
    for (int i = 0; i < DV_HALF_TAPS; i++) {
        double x = (i - mid) / 2.0, w = 2 * pi * (i + 1) / (DV_HALF_TAPS + 1);
        t[i] = (i == mid ? 1.0 : sin(pi * x) / (pi * x)) * (0.42 - 0.5 * cos(w) + 0.08 * cos(2 * w));
        sum += t[i];
    }
    for (int i = 0; i < DV_HALF_TAPS; i++)
        h->taps[i] = (float)(t[i] / sum);
}

static void audio_feed(dv_half_t *h, const dv_audio_pcm_t *p)
{
    int chs = p->four_channel ? 4 : 2;
    if (h->taps[DV_HALF_TAPS / 2] == 0)
        make_taps(h);
    if (h->layout != p->sample_rate * 8 + chs) {
        audio_restart(h);
        h->layout = p->sample_rate * 8 + chs;
    }
    int cap = (int)(sizeof(h->fifo) / sizeof(h->fifo[0]));
    for (int n = 0; n < p->pair1_samples; n++) {
        int16_t s[4] = { p->pair1[2 * n], p->pair1[2 * n + 1], p->pair2[2 * n], p->pair2[2 * n + 1] };
        if (!h->hist_n) {   /* the stream begins: as if it had been at this level before */
            for (int i = 0; i < DV_HALF_TAPS; i++)
                memcpy(h->hist[i], s, sizeof(s));
            h->hist_n = DV_HALF_TAPS;
        }
        memmove(h->hist[0], h->hist[1], sizeof(h->hist) - sizeof(h->hist[0]));
        memcpy(h->hist[DV_HALF_TAPS - 1], s, sizeof(s));
        h->odd = !h->odd;
        if (!h->odd || h->fifo_n >= cap)
            continue;
        for (int c = 0; c < 4; c++) {
            float v = 0;
            if (c < chs)
                for (int i = 0; i < DV_HALF_TAPS; i++)
                    v += h->taps[i] * (float)h->hist[i][c];
            long r = lrintf(v);
            h->fifo[h->fifo_n][c] = (int16_t)(r > 32767 ? 32767 : r < -32767 ? -32767 : r);
        }
        h->fifo_n++;
    }
}

/* The error code into one audio block, in the frame's sample size. */
static void block_mark_error(uint8_t *b, int bits)
{
    for (int i = 0; i < 72; i++)
        b[8 + i] = bits == 12 ? (i % 3 == 2 ? 0x00 : 0x80) : ((i & 1) ? 0x00 : 0x80);
}

static int block_is_error(const uint8_t *b, int bits)
{
    uint8_t e[80];
    block_mark_error(e, bits);
    return b[0] >> 5 != 3 || memcmp(b + 8, e + 8, 72) == 0;
}

/* ---- frames ----------------------------------------------------------------------------------- */

static int buf_set(uint8_t **p, size_t *cap, const uint8_t *data, size_t len)
{
    if (*cap < len) {
        uint8_t *n = realloc(*p, len);
        if (!n)
            return -1;
        *p = n;
        *cap = len;
    }
    memcpy(*p, data, len);
    return 0;
}

/* Speed and FF flag as a play at normal speed has them. */
static void fix_packs(uint8_t *f, int nseq)
{
    for (int i = 0; i < nseq; i++) {
        for (int j = 0; j < 9; j++) {
            uint8_t *b = audio_block(f, i, j);
            if (b[0] >> 5 == 3 && b[3] == DV_PACK_AAUX_SOURCE_CTRL) {
                int v = b[6] & 0x7f;
                if (v < 0x20 || v == 0x3c || v == 0x32)
                    b[6] = (uint8_t)(0x80 | (v == 0x3c || v == 0x32 ? v * 2 : 0x20));
            }
        }
        for (int k = 3; k < 6; k++) {
            uint8_t *b = f + (size_t)i * DV_SEQ_SIZE + (size_t)k * DV_BLOCK_SIZE;
            for (int s = 0; b[0] >> 5 == 2 && s < DV_VAUX_PACKS_PER_BLOCK; s++)
                if (b[3 + 5 * s] == DV_PACK_VAUX_SOURCE_CTRL)
                    b[3 + 5 * s + 3] |= 0x80;
        }
    }
}

static void emit_pair(dv_half_t *h, const uint8_t *a, const uint8_t *b, size_t len, dv_half_out_fn out,
                      void *user)
{
    int nseq = (int)(len / DV_SEQ_SIZE);
    dv_frame_errors_t ea, eb;
    dv_error_analyze(a, len, &ea);
    dv_error_analyze(b, len, &eb);
    /* the one with less damage, on a tie the second (its flags are those of a normal play) */
    int first = ea.missing_blocks + ea.video_err + ea.video_concealed <
                eb.missing_blocks + eb.video_err + eb.video_concealed;
    const uint8_t *base = first ? a : b, *other = first ? b : a;
    if (buf_set(&h->out, &h->out_cap, base, len) != 0)
        return;
    uint8_t *f = h->out;
    dv_frame_errors_t *eo = first ? &ea : &eb;
    if ((eo->missing_blocks || eo->video_err || eo->video_concealed) && !eo->reencoded) {
        uint8_t mb[DV_SEQ_COUNT_PAL * DV_SEQ_BLOCKS], mo[DV_SEQ_COUNT_PAL * DV_SEQ_BLOCKS];
        if (dv_error_block_map(base, len, NULL, mb) >= 0 && dv_error_block_map(other, len, NULL, mo) >= 0)
            for (size_t i = 0; i < len / DV_BLOCK_SIZE; i++) {
                size_t k = i % DV_SEQ_BLOCKS;
                if ((k < 6 || (k - 6) % 16) && mo[i] < mb[i])
                    memcpy(f + i * DV_BLOCK_SIZE, other + i * DV_BLOCK_SIZE, DV_BLOCK_SIZE);
            }
    }

    int bits = 0;
    dv_frame_info_t info;
    if (dv_subcode_parse_frame(f, len, &info) == 0 && info.audio.valid)
        bits = info.audio.bits;
    dv_audio_pcm_t *p = malloc(sizeof(*p));
    int lo, hi;
    if (p && bits && dv_audio_sample_range(nseq == DV_SEQ_COUNT_PAL, info.audio.sample_rate, bits, &lo, &hi) == 0) {
        for (int k = 0; k < 2; k++)
            if (dv_audio_extract(k ? b : a, len, p) == 0 && p->valid)
                audio_feed(h, p);
        /* the block headers of an audio block lost in this copy, from the other */
        for (int i = 0; i < nseq; i++)
            for (int j = 0; j < 9; j++)
                if (audio_block(f, i, j)[0] >> 5 != 3)
                    memcpy(audio_block(f, i, j), other + (audio_block(f, i, j) - f), DV_BLOCK_SIZE);
        int n = h->fifo_n < lo ? lo : h->fifo_n > hi ? hi : h->fifo_n;
        p->valid = 1;
        p->sample_rate = info.audio.sample_rate;
        p->four_channel = bits == 12 && info.audio.channels == 4;
        p->pair1_samples = n;
        p->pair2_samples = p->four_channel ? n : 0;
        static const int16_t none[4];
        for (int i = 0; i < n; i++) {
            const int16_t *s = i < h->fifo_n ? h->fifo[i] : h->fifo_n ? h->fifo[h->fifo_n - 1] : none;
            p->pair1[2 * i] = s[0];
            p->pair1[2 * i + 1] = s[1];
            p->pair2[2 * i] = s[2];
            p->pair2[2 * i + 1] = s[3];
        }
        int left = h->fifo_n > n ? h->fifo_n - n : 0;
        memmove(h->fifo[0], h->fifo[n], (size_t)left * sizeof(h->fifo[0]));
        h->fifo_n = left;
        if (dv_audio_insert(f, len, p) == 0)
            /* as much of it is bad as was in either of the two */
            for (int i = 0; i < nseq; i++)
                for (int j = 0; j < 9; j++) {
                    size_t o = (size_t)(audio_block(f, i, j) - f);
                    if (block_is_error(a + o, bits) || block_is_error(b + o, bits))
                        block_mark_error(f + o, bits);
                }
    }
    free(p);
    fix_packs(f, nseq);
    h->pairs++;
    out(user, f, len);
}

/* A frame whose twin did not come. */
static void emit_single(dv_half_t *h, int at_end, dv_half_out_fn out, void *user)
{
    int slow = h->held_speed == SPEED_SLOW || (h->held_speed == SPEED_UNKNOWN && dv_half_slow(h));
    h->have = 0;
    if (!slow) {
        audio_restart(h);
        h->passed++;
        out(user, h->held, h->held_len);
        return;
    }
    /* the second of two where the stream begins, or the first where it ends: not a loss */
    if (at_end || !(h->pairs || h->singles || h->passed))
        return;
    int nseq = (int)(h->held_len / DV_SEQ_SIZE);
    dv_frame_info_t info;
    if (dv_subcode_parse_frame(h->held, h->held_len, &info) == 0 && info.audio.valid)
        for (int i = 0; i < nseq; i++)
            for (int j = 0; j < 9; j++)
                block_mark_error(audio_block(h->held, i, j), info.audio.bits);
    audio_restart(h);
    fix_packs(h->held, nseq);
    h->singles++;
    out(user, h->held, h->held_len);
}

void dv_half_push(dv_half_t *h, const uint8_t *frame, size_t len, dv_half_out_fn out, void *user)
{
    if (len != DV_SEQ_COUNT_PAL * DV_SEQ_SIZE && len != DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE) {
        dv_half_flush(h, 0, out, user);
        out(user, frame, len);   /* no whole frame: the session counts it */
        return;
    }
    int speed = speed_class(frame, (int)(len / DV_SEQ_SIZE));
    int tc = timecode_of(frame, len);
    if (h->since_pair < SLOW_MEMORY)
        h->since_pair++;
    if (h->have) {
        int twin = 0;
        if (h->held_len == len) {
            if (h->held_tc >= 0 && tc >= 0)
                twin = h->held_tc == tc;
            else
                twin = same_video(h->held, frame, len) ||
                       (h->held_tc < 0 && tc < 0 && speed == SPEED_SLOW && h->held_speed == SPEED_SLOW);
        }
        if (twin) {
            h->have = 0;
            h->since_pair = 0;
            if (tc != h->last_pair_tc)
                h->copies = 0;
            h->last_pair_tc = tc;
            emit_pair(h, h->held, frame, len, out, user);
            return;
        }
        emit_single(h, 0, out, user);
    } else if (h->pairs && tc >= 0 && tc == h->last_pair_tc && h->copies < EXTRA_COPIES) {
        h->copies++;
        h->extra++;
        return;
    }
    if (tc != h->last_pair_tc)
        h->last_pair_tc = -1;
    if (buf_set(&h->held, &h->held_cap, frame, len) != 0) {
        out(user, frame, len);
        return;
    }
    h->held_len = len;
    h->held_speed = speed;
    h->held_tc = tc;
    h->have = 1;
}

void dv_half_flush(dv_half_t *h, int at_end, dv_half_out_fn out, void *user)
{
    if (h->have)
        emit_single(h, at_end, out, user);
}

int dv_half_slow(const dv_half_t *h)
{
    return h->pairs && h->since_pair < SLOW_MEMORY;
}

void dv_half_reset(dv_half_t *h)
{
    h->have = 0;
    h->last_pair_tc = -1;
    h->copies = h->since_pair = 0;
    h->pairs = h->singles = h->passed = h->extra = 0;
    audio_restart(h);
}

void dv_half_free(dv_half_t *h)
{
    free(h->held);
    free(h->out);
    memset(h, 0, sizeof(*h));
}
