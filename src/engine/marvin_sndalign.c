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

#include "marvin_sndalign.h"
#include "dv_audio.h"
#include "dv_subcode.h"

#include <stdlib.h>
#include <string.h>

#define PROBES 64       /* samples looked at first at each place */

static int sequences(size_t len)
{
    int nseq = (int)(len / DV_SEQ_SIZE);
    return len % DV_SEQ_SIZE == 0 && (nseq == DV_SEQ_COUNT_PAL || nseq == DV_SEQ_COUNT_NTSC) ? nseq : 0;
}

static size_t audio_at(int seq, int j)
{
    return (size_t)seq * DV_SEQ_SIZE + (size_t)(6 + j * 16) * DV_BLOCK_SIZE;
}

static int id_ok(const uint8_t *b, int seq, int j)
{
    return b[0] >> 5 == 3 && b[1] >> 4 == seq && (b[1] & 7) == 7 && b[2] == j;
}

int marvin_snd_layout(const uint8_t *frame, size_t len, marvin_snd_layout_t *out)
{
    dv_frame_info_t in;
    int lo, hi, nseq = sequences(len);
    memset(out, 0, sizeof(*out));
    if (!nseq || dv_subcode_parse_frame(frame, len, &in) != 0 || !in.audio.valid ||
        (in.audio.bits != 16 && in.audio.bits != 12) ||
        dv_audio_sample_range(nseq == DV_SEQ_COUNT_PAL, in.audio.sample_rate, in.audio.bits, &lo, &hi) != 0 ||
        lo + in.audio.smpls > hi)
        return 0;
    out->rate = in.audio.sample_rate;
    out->bits = in.audio.bits;
    out->four = in.audio.bits == 12 && in.audio.channels == 4;
    out->n = lo + in.audio.smpls;
    return 1;
}

int marvin_snd_same_kind(const marvin_snd_layout_t *a, const marvin_snd_layout_t *b)
{
    return a->rate == b->rate && a->bits == b->bits && a->four == b->four;
}

int marvin_snd_group_channels(const marvin_snd_layout_t *l, int group, int ch[2])
{
    if (l->bits == 16) {
        ch[0] = group;
        return 1;
    }
    if (group && !l->four)
        return 0;
    ch[0] = 2 * group;
    ch[1] = 2 * group + 1;
    return 2;
}

void marvin_snd_mute(uint8_t *frame, size_t len)
{
    marvin_snd_layout_t l;
    int nseq = sequences(len);
    marvin_snd_layout(frame, len, &l);
    for (int i = 0; i < nseq; i++)
        for (int j = 0; j < 9; j++) {
            uint8_t *d = frame + audio_at(i, j) + 8;
            for (int k = 0; k < 72; k++)
                d[k] = l.bits == 12 ? (k % 3 == 2 ? 0x00 : 0x80) : (k & 1) ? 0x00 : 0x80;
        }
}

void marvin_snd_headers(const uint8_t *frame, size_t len, uint8_t hdr[MARVIN_SND_AUDIO_BLOCKS][8])
{
    int nseq = sequences(len);
    memset(hdr, 0, MARVIN_SND_AUDIO_BLOCKS * 8);
    for (int i = 0; i < nseq; i++)
        for (int j = 0; j < 9; j++)
            memcpy(hdr[i * 9 + j], frame + audio_at(i, j), 8);
}

marvin_snd_match_t marvin_snd_match(const int16_t *ref, int n, const int16_t *slow, int lo, int hi, int from, int to,
                                    int *at)
{
    int best = -1, best_miss = 0;
    if (from < lo)
        from = lo;
    if (to > hi - n)
        to = hi - n;
    if (n < PROBES)
        return MARVIN_SND_NONE;
    for (int p = from; p <= to; p++) {
        /* a few samples from all over: nearly every wrong place goes at once */
        int miss = 0, k;
        for (k = 0; k < PROBES; k++) {
            int i = (int)((long)(k * 37 % PROBES) * n / PROBES);
            miss += ref[i] != slow[p + i];
            if (k == 15 && miss >= 15)
                break;
        }
        if (k < PROBES || miss > PROBES * 3 / 4)
            continue;
        miss = 0;
        for (int i = 0; i < n && miss <= n / 2; i++)
            miss += ref[i] != slow[p + i];
        if (miss > n / 2)
            continue;
        if (best >= 0)
            return MARVIN_SND_AMBIGUOUS;
        best = p;
        best_miss = miss;
    }
    if (best < 0 || best_miss > n / 20)
        return MARVIN_SND_NONE;
    *at = best;
    return MARVIN_SND_MATCH;
}

int marvin_snd_put(uint8_t *frame, size_t len, int group, const uint8_t (*hdr)[8], const int16_t *a,
                   const int16_t *b, int n)
{
    int nseq = sequences(len), ch[2], rc = -1;
    if (!nseq)
        return -1;
    uint8_t *f = malloc(len);
    dv_audio_pcm_t *p = malloc(sizeof(*p));
    marvin_snd_layout_t l;
    if (!f || !p)
        goto out;
    memcpy(f, frame, len);
    int had = marvin_snd_layout(frame, len, &l);
    for (int i = 0; i < nseq; i++)
        for (int j = 0; j < 9; j++) {
            const size_t o = audio_at(i, j);
            if (had && id_ok(f + o, i, j))
                continue;
            if (!hdr || !id_ok(hdr[i * 9 + j], i, j)) {
                if (i / (nseq / 2) == group)
                    goto out;
                continue;
            }
            memcpy(f + o, hdr[i * 9 + j], 8);
        }
    if (!marvin_snd_layout(f, len, &l) || dv_audio_extract(f, len, p) != 0 || !p->valid)
        goto out;
    int nch = marvin_snd_group_channels(&l, group, ch);
    if (nch != (a ? b ? 2 : 1 : 0))
        goto out;
    p->pair1_samples = n;
    p->pair2_samples = p->four_channel ? n : 0;
    for (int c = 0; c < nch; c++) {
        const int16_t *s = c ? b : a;
        int16_t *d = ch[c] >= 2 ? p->pair2 : p->pair1;
        for (int i = 0; i < n && i < DV_AUDIO_MAX_PAIR_SAMPLES; i++)
            d[2 * i + (ch[c] & 1)] = s[i];
    }
    if (dv_audio_insert(f, len, p) != 0)
        goto out;
    for (int i = 0; i < nseq; i++)
        for (int j = 0; j < 9; j++) {
            const size_t o = audio_at(i, j);
            if (i / (nseq / 2) == group) {
                if (!nch)
                    memset(f + o + 8, 0, 72);
                memcpy(frame + o, f + o, DV_BLOCK_SIZE);
            } else if (id_ok(frame + o, i, j)) {
                memcpy(frame + o, f + o, 8);    /* the sample count, or a pack where there was none */
            }
        }
    rc = 0;
out:
    free(f);
    free(p);
    return rc;
}
