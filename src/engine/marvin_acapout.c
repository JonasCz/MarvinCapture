/* Pinnacle Studio 500-USB open driver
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

/* Capture outputs of the acap / araw images: marvin_acapout.h. */

#include "marvin_acapout.h"
#include "marvin_acap.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ WAV */

static void put_le(uint8_t *p, uint32_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void wav_header(uint8_t h[44], unsigned rate, unsigned ch, uint32_t data_bytes)
{
    unsigned block = 2 * ch;
    memcpy(h, "RIFF", 4);
    put_le(h + 4, data_bytes > 0xffffffffu - 36 ? 0xffffffffu : data_bytes + 36, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16, 4);
    put_le(h + 20, 1, 2);                /* PCM */
    put_le(h + 22, ch, 2);
    put_le(h + 24, rate, 4);
    put_le(h + 28, rate * block, 4);
    put_le(h + 32, block, 2);
    put_le(h + 34, 16, 2);
    memcpy(h + 36, "data", 4);
    put_le(h + 40, data_bytes, 4);
}

int marvin_wav_open(marvin_wav_t *w, FILE *f, unsigned rate, unsigned channels)
{
    memset(w, 0, sizeof(*w));
    w->f = f;
    w->rate = rate;
    w->channels = channels ? channels : 2;
    uint8_t h[44];
    wav_header(h, rate, w->channels, 0);
    if (!f || fwrite(h, 1, sizeof(h), f) != sizeof(h)) {
        w->error = 1;
        return -1;
    }
    return 0;
}

int marvin_wav_write(marvin_wav_t *w, const int16_t *pcm, unsigned frames)
{
    uint8_t buf[4096];
    size_t n = (size_t)frames * w->channels, done = 0;
    if (w->error)
        return -1;
    while (done < n) {
        size_t k = n - done < sizeof(buf) / 2 ? n - done : sizeof(buf) / 2;
        for (size_t i = 0; i < k; i++) {
            uint16_t v = (uint16_t)pcm[done + i];
            buf[2 * i] = (uint8_t)v;
            buf[2 * i + 1] = (uint8_t)(v >> 8);
        }
        if (fwrite(buf, 1, 2 * k, w->f) != 2 * k) {
            w->error = 1;
            return -1;
        }
        done += k;
    }
    w->frames += frames;
    return 0;
}

int marvin_wav_close(marvin_wav_t *w)
{
    if (!w->f)
        return -1;
    uint64_t bytes = w->frames * 2 * w->channels;
    uint32_t data = bytes > 0xffffffffu - 36 ? 0xffffffffu - 36 : (uint32_t)bytes;
    uint8_t h[44];
    wav_header(h, w->rate, w->channels, data);
    if (fseek(w->f, 0, SEEK_SET) != 0 || fwrite(h, 1, sizeof(h), w->f) != sizeof(h) ||
        fseek(w->f, 0, SEEK_END) != 0 || fflush(w->f) != 0)
        w->error = 1;
    return w->error ? -1 : 0;
}

/* ------------------------------------------------------------------ pairs */

void marvin_acapout_swap_pairs(uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t i;
    for (i = 0; i + 1 < n; i += 2) {
        uint8_t a = src[i], b = src[i + 1];
        dst[i] = b;
        dst[i + 1] = a;
    }
    if (i < n)
        dst[i] = src[i];
}

/* ------------------------------------------------------------------ raw records -> .u8 */

#define HOLD_DEFAULT (16u << 20)

struct marvin_acapout_raw {
    FILE *f;
    size_t hold_max;
    uint8_t *hold;            /* two-byte records in VPO order while the phase is unknown */
    size_t hold_len, hold_cap;
    uint64_t hold_recs;
    uint64_t next;            /* next expected record index */
    uint8_t last[2];          /* the last pair, VPO order (decimated: last[0] = the last byte) */
    uint8_t *tmp;             /* swapping on the way out */
    size_t tmp_cap;
    uint8_t *vbuf;            /* a record back in VPO order; the fill pattern */
    size_t vbuf_cap;
    marvin_acapout_raw_stats_t st;
};

marvin_acapout_raw_t *marvin_acapout_raw_new(FILE *f, size_t hold_max)
{
    marvin_acapout_raw_t *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->f = f;
    w->hold_max = hold_max ? hold_max : HOLD_DEFAULT;
    w->last[0] = w->last[1] = 0x80;
    w->st.phase = -1;
    return w;
}

void marvin_acapout_raw_free(marvin_acapout_raw_t *w)
{
    if (!w)
        return;
    free(w->hold);
    free(w->tmp);
    free(w->vbuf);
    free(w);
}

const marvin_acapout_raw_stats_t *marvin_acapout_raw_stats(const marvin_acapout_raw_t *w)
{
    return &w->st;
}

static uint8_t *grow(uint8_t **buf, size_t *cap, size_t n)
{
    if (n > *cap) {
        uint8_t *t = realloc(*buf, n);
        if (!t)
            return NULL;
        *buf = t;
        *cap = n;
    }
    return *buf;
}

static uint8_t *tmp_get(marvin_acapout_raw_t *w, size_t n)
{
    return grow(&w->tmp, &w->tmp_cap, n);
}

static void out_bytes(marvin_acapout_raw_t *w, const uint8_t *p, size_t n)
{
    if (n && (!w->f || fwrite(p, 1, n, w->f) != n))
        w->st.write_error = 1;
    w->st.bytes += n;
}

/* VPO-order bytes out, Y first if swap */
static void out_vpo(marvin_acapout_raw_t *w, const uint8_t *p, size_t n, int swap)
{
    if (!swap) {
        out_bytes(w, p, n);
        return;
    }
    while (n) {
        size_t k = n < 65536 ? n : 65536;
        uint8_t *t = tmp_get(w, k);
        if (!t) {
            w->st.write_error = 1;
            return;
        }
        marvin_acapout_swap_pairs(t, p, k);
        out_bytes(w, t, k);
        p += k;
        n -= k;
    }
}

static void hold_flush(marvin_acapout_raw_t *w, int phase)
{
    if (!w->hold_len)
        return;
    out_vpo(w, w->hold, w->hold_len, phase == 1);
    if (phase < 0) {
        w->st.unknown += w->hold_recs;
        w->st.unknown_bytes += w->hold_len;
    } else {
        w->st.held += w->hold_recs;
    }
    w->hold_len = 0;
    w->hold_recs = 0;
}

static void emit_vpo(marvin_acapout_raw_t *w, const uint8_t *p, size_t n, unsigned recs)
{
    if (w->st.phase >= 0) {
        out_vpo(w, p, n, w->st.phase == 1);
        return;
    }
    if (w->hold_len + n > w->hold_max)
        hold_flush(w, -1);
    if (n > w->hold_max) {
        out_bytes(w, p, n);
        w->st.unknown += recs;
        w->st.unknown_bytes += n;
        return;
    }
    if (w->hold_len + n > w->hold_cap) {
        size_t cap = w->hold_cap ? w->hold_cap : 65536;
        while (cap < w->hold_len + n)
            cap *= 2;
        if (cap > w->hold_max)
            cap = w->hold_max;
        uint8_t *h = realloc(w->hold, cap);
        if (!h) {   /* no memory to hold: as it came */
            hold_flush(w, -1);
            out_bytes(w, p, n);
            w->st.unknown += recs;
            w->st.unknown_bytes += n;
            return;
        }
        w->hold = h;
        w->hold_cap = cap;
    }
    memcpy(w->hold + w->hold_len, p, n);
    w->hold_len += n;
    w->hold_recs += recs;
}

static void emit_plain(marvin_acapout_raw_t *w, const uint8_t *p, size_t n)
{
    hold_flush(w, w->st.phase);
    out_bytes(w, p, n);
}

void marvin_acapout_raw_record(marvin_acapout_raw_t *w, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    if (!w || !data || !len)
        return;
    if (rec < w->next) {
        w->st.out_of_order++;
        return;
    }
    int one = (flags & MARVIN_ACAP_RAW_DECIMATED) || (len & 1);
    if (rec > w->next) {
        /* lost records: repeats of the last pair (byte), so the time base stays right */
        uint64_t d = rec - w->next;
        uint8_t *pat = grow(&w->vbuf, &w->vbuf_cap, len);
        if (!pat) {
            w->st.write_error = 1;
            return;
        }
        for (unsigned i = 0; i < len; i++)
            pat[i] = one ? w->last[0] : w->last[i & 1];
        for (uint64_t k = 0; k < d; k++) {
            if (one)
                emit_plain(w, pat, len);
            else
                emit_vpo(w, pat, len, 0);
        }
        w->st.fill_records += d;
        w->st.fill_bytes += d * len;
    }
    w->next = rec + 1;
    w->st.records++;
    if (flags & MARVIN_ACAP_RAW_BADCODE)
        w->st.badcode++;
    if (one) {
        w->st.decimated++;
        emit_plain(w, data, len);
        w->last[0] = data[len - 1];
        return;
    }
    const uint8_t *vpo = data;
    if (flags & MARVIN_ACAP_RAW_SWAPPED) {
        /* marvin_acap put Y first: back to VPO order, one path for every record */
        uint8_t *t = grow(&w->vbuf, &w->vbuf_cap, len);
        if (!t) {
            w->st.write_error = 1;
            return;
        }
        marvin_acapout_swap_pairs(t, data, len);
        vpo = t;
    }
    if (!(flags & (MARVIN_ACAP_RAW_PHASE_UNKNOWN | MARVIN_ACAP_RAW_BADCODE))) {
        int ph = (flags & MARVIN_ACAP_RAW_SWAPPED) ? 1 : 0;
        if (w->st.phase < 0)
            w->st.phase_record = rec;
        else if (ph != w->st.phase)
            w->st.conflicts++;
        w->st.phase = ph;
        hold_flush(w, ph);
    }
    w->last[0] = vpo[len - 2];
    w->last[1] = vpo[len - 1];
    if (vpo != data && w->st.phase == 1) {
        out_bytes(w, data, len);   /* Y first already (the hold was flushed above) */
        return;
    }
    emit_vpo(w, vpo, len, 1);
}

int marvin_acapout_raw_finish(marvin_acapout_raw_t *w)
{
    if (!w)
        return -1;
    hold_flush(w, w->st.phase);
    if (w->f && fflush(w->f) != 0)
        w->st.write_error = 1;
    return w->st.write_error ? -1 : 0;
}

int marvin_acapout_write_txt(FILE *f, const marvin_acapout_txt_t *t, const marvin_acapout_raw_stats_t *s)
{
    unsigned lp = t->ntsc ? 858 : 864;
    int one = s->decimated && s->decimated == s->records;
    fprintf(f, "source: %s (SAA7113 ADC bypass, VIPB=1)\n", t->source ? t->source : "acap raw capture");
    fprintf(f, "input: %s\nstandard: %s\n", t->svideo ? "svideo" : "composite", t->ntsc ? "NTSC" : "PAL");
    fprintf(f, "video_file: %s.u8\nsample_format: u8 (8 bits on the USB)\n", t->base);
    fprintf(f, "sample_rate_hz: %d (line-locked: %u samples per line at the nominal rate)\n",
            one ? 13500000 : 27000000, lp * (one ? 1u : 2u));
    if (one)
        fprintf(f, "layout: one ADC phase per sample\n");
    else if (!t->svideo)
        fprintf(f, "layout: two bytes per ADC sample period (even/odd)\n");
    else
        fprintf(f, "layout: Y and C interleaved, Y first (even samples) where the phase was known\n");
    if (!one) {
        if (s->phase < 0)
            fprintf(f, "y_phase: unknown (no sync tips found: written as the bytes came on VPO)\n");
        else if (!s->unknown)
            fprintf(f, "y_phase: even (Y first in every record; on VPO Y was the %s byte, found from the sync tips "
                    "at record %llu)\n", s->phase ? "2nd" : "1st", (unsigned long long)s->phase_record);
        else
            fprintf(f, "y_phase: even except %llu records (%llu bytes) written as they came on VPO before the "
                    "phase was found (on VPO Y was the %s byte)\n", (unsigned long long)s->unknown,
                    (unsigned long long)s->unknown_bytes, s->phase ? "2nd" : "1st");
    }
    fprintf(f, "video_samples: %llu\nfilled_samples: %llu (lost records filled with repeats of the last pair)\n",
            (unsigned long long)s->bytes, (unsigned long long)s->fill_bytes);
    fprintf(f, "records: %llu (%u pairs each)\nlost_records: %llu\nbad_coded_records: %llu (0x80 filler from the "
            "first undecodable sample)\n", (unsigned long long)s->records, t->raw_pairs,
            (unsigned long long)s->fill_records, (unsigned long long)s->badcode);
    if (t->coder_reg & 3)
        fprintf(f, "line_coder: register 2a = %02x (level %u, %s chroma, Y %s byte); %llu coded records, "
                "%llu as 2-D, %.3fx (%llu -> %llu bytes), %llu without their reference\n", t->coder_reg,
                t->coder_reg & 3, (t->coder_reg & 4) ? "NTSC" : "PAL", (t->coder_reg & 8) ? "2nd" : "1st",
                (unsigned long long)t->coded, (unsigned long long)t->coded_2d,
                t->coded_bytes ? (double)t->coded_raw_bytes / (double)t->coded_bytes : 0.0,
                (unsigned long long)t->coded_raw_bytes, (unsigned long long)t->coded_bytes,
                (unsigned long long)t->noref);
    else
        fprintf(f, "line_coder: off\n");
    fprintf(f, "audio_file: %s.wav\naudio_frames: %llu\naudio_filled_frames: %llu (silence for lost records)\n",
            t->base, (unsigned long long)t->audio_frames, (unsigned long long)t->audio_fill);
    fprintf(f, "free_run: no, line-locked\n");
    if (t->pairs_per_sample > 0)
        fprintf(f, "pairs_per_audio_frame: %.5f (nominal 281.25: records x pairs / samples received)\n",
                t->pairs_per_sample);
    fprintf(f, "capture_seconds_host: %.3f\n", t->seconds);
    return ferror(f) ? -1 : 0;
}

/* ------------------------------------------------------------------ tally */

void marvin_acapout_tally_init(marvin_acapout_tally_t *t)
{
    memset(t, 0, sizeof(*t));
    t->fl_min[0] = t->fl_min[1] = ~0u;
    t->cur_f = -1;
}

void marvin_acapout_tally(marvin_acapout_tally_t *t, const uint8_t *p, unsigned len)
{
    if (!p || len < MARVIN_ACAP_HEADER)
        return;
    t->records++;
    if (p[0] & MARVIN_ACAP_H_RAW) {
        t->raw_records++;
        if (p[0] & MARVIN_ACAP_H_VDROP)
            t->vdrop++;
        return;
    }
    t->line_records++;
    if (p[0] & MARVIN_ACAP_H_PAYLOAD)
        t->payload++;
    else if (p[0] & MARVIN_ACAP_H_VDROP)
        t->vdrop++;
    else if (p[0] & MARVIN_ACAP_H_SYNTH)
        t->synth++;
    else
        t->stubs++;
    if (p[0] & MARVIN_ACAP_H_FSTART) {
        t->field_starts++;
        if (t->cur_f >= 0) {
            unsigned f = (unsigned)t->cur_f;
            if (t->cur_lines < t->fl_min[f])
                t->fl_min[f] = t->cur_lines;
            if (t->cur_lines > t->fl_max[f])
                t->fl_max[f] = t->cur_lines;
            t->fields_counted[f]++;
        }
        t->cur_f = p[0] & MARVIN_ACAP_H_F;
        t->cur_lines = 0;
    }
    if (t->cur_f >= 0)
        t->cur_lines++;
}

/* ------------------------------------------------------------------ registers */

size_t marvin_acapout_image_regs(const marvin_acapout_mode_t *m, uint8_t (*out)[2], size_t cap)
{
    unsigned mode;
    if (m->raw)
        mode = 0x01 | (m->decimate ? 0x08 : 0) | (m->decimate && m->keep_second ? 0x10 : 0);
    else
        mode = (m->test_pattern ? 0x02 : 0) | (m->test_pattern && m->ntsc ? 0x04 : 0);
    if (m->video_off)
        mode |= 0x20;
    unsigned line_len = 1440, lp = m->ntsc ? 858 : 864, rp = m->raw_pairs ? m->raw_pairs : 432;
    const uint8_t v[][2] = {
        { 0x20, (uint8_t)mode },
        { 0x21, (uint8_t)line_len }, { 0x22, (uint8_t)(line_len >> 8) },
        { 0x23, (uint8_t)lp }, { 0x24, (uint8_t)(lp >> 8) },
        { 0x25, 0 }, { 0x26, 0 },                     /* window: lines 0 .. */
        { 0x27, (uint8_t)2046 }, { 0x28, (uint8_t)(2046 >> 8) },   /* .. 2046, V = 0 lines, both fields */
        { 0x29, 0 },
        { 0x2b, (uint8_t)(rp / 4) },
        { 0x2a, 0 },                                  /* araw only: coder off (the host turns it on) */
    };
    size_t n = sizeof(v) / sizeof(v[0]) - !m->raw;
    for (size_t i = 0; i < n && i < cap; i++) {
        out[i][0] = v[i][0];
        out[i][1] = v[i][1];
    }
    return n;
}

const uint16_t marvin_acapout_ac97_init[][2] = {
    { 0x04, 0x8000 }, { 0x06, 0x8000 }, { 0x0a, 0x8000 }, { 0x1a, 0x0505 }, { 0x1c, 0x0000 },
    { 0x18, 0x8000 }, { 0x10, 0x0808 }, { 0x02, 0x0000 },
};
const unsigned marvin_acapout_ac97_init_n = sizeof(marvin_acapout_ac97_init) / sizeof(marvin_acapout_ac97_init[0]);

/* ------------------------------------------------------------------ codec bring-up */

void marvin_acapout_codec_init(marvin_acapout_codec_t *c)
{
    memset(c, 0, sizeof(*c));
    c->step = MARVIN_ACAPOUT_CODEC_CHECK;
}

marvin_acapout_codec_step_t marvin_acapout_codec_next(marvin_acapout_codec_t *c, uint8_t r30, unsigned poll_ms)
{
    int clk = (r30 & 0x04) != 0, ready = (r30 & 0x01) != 0;
    marvin_acapout_codec_step_t nx = c->step;
    switch (c->step) {
    case MARVIN_ACAPOUT_CODEC_CHECK:
        nx = clk ? MARVIN_ACAPOUT_CODEC_OPEN : MARVIN_ACAPOUT_CODEC_RESET;
        break;
    case MARVIN_ACAPOUT_CODEC_RESET:
        c->resets++;
        nx = MARVIN_ACAPOUT_CODEC_WAIT_CLK;
        break;
    case MARVIN_ACAPOUT_CODEC_WAIT_CLK:
        c->waited_ms += poll_ms;
        if (clk)
            nx = MARVIN_ACAPOUT_CODEC_OPEN;
        else if (c->waited_ms >= 1000)
            nx = MARVIN_ACAPOUT_CODEC_FAIL;
        break;
    case MARVIN_ACAPOUT_CODEC_OPEN:
        nx = MARVIN_ACAPOUT_CODEC_WAIT_READY;
        break;
    case MARVIN_ACAPOUT_CODEC_WAIT_READY:
        c->waited_ms += poll_ms;
        if (ready && clk) {
            nx = MARVIN_ACAPOUT_CODEC_DONE;
            c->skipped_reset = c->resets == 0;
        } else if (c->waited_ms >= 1000 || !clk) {
            nx = c->resets == 0 ? MARVIN_ACAPOUT_CODEC_RESET : MARVIN_ACAPOUT_CODEC_FAIL;
        }
        break;
    default:
        break;
    }
    if (nx != c->step)
        c->waited_ms = 0;
    c->step = nx;
    return nx;
}

/* ------------------------------------------------------------------ stall */

void marvin_acapout_stall_init(marvin_acapout_stall_t *s, unsigned limit_ms)
{
    memset(s, 0, sizeof(*s));
    s->limit_ms = limit_ms ? limit_ms : 300;
}

int marvin_acapout_stall_feed(marvin_acapout_stall_t *s, double t, uint64_t records)
{
    if (!s->have || records != s->last_records) {
        s->have = 1;
        s->last_records = records;
        s->last_t = t;
        s->in_stall = 0;
        return 0;
    }
    double gap = t - s->last_t;
    if (gap > s->longest)
        s->longest = gap;
    if (gap * 1000.0 >= s->limit_ms) {
        if (!s->in_stall) {
            s->in_stall = 1;
            if (s->stalls++ == 0)
                s->first_t = s->last_t;
        }
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ input present? */

void marvin_acapout_level_init(marvin_acapout_level_t *l, unsigned thr)
{
    memset(l, 0, sizeof(*l));
    l->thr = thr ? thr : 0x30;
    l->min = 0xff;
}

void marvin_acapout_level_feed(marvin_acapout_level_t *l, unsigned flags, const uint8_t *data, unsigned len)
{
    if (!data || !len || (flags & MARVIN_ACAP_RAW_BADCODE))
        return;
    unsigned tips = 0;
    uint8_t mn = l->min, mx = l->max;
    for (unsigned i = 0; i < len; i++) {
        uint8_t v = data[i];
        if (v < mn)
            mn = v;
        if (v > mx)
            mx = v;
        tips += v < l->thr;
    }
    l->min = mn;
    l->max = mx;
    l->records++;
    l->samples += len;
    l->tip_samples += tips;
    if (tips >= MARVIN_ACAPOUT_TIP_MIN)
        l->tip_records++;
}

int marvin_acapout_saa_locked(uint8_t r1f)
{
    return !(r1f & 0x40);
}

void marvin_acapout_saa_text(int r1f, char *buf, size_t cap)
{
    if (r1f < 0) {
        snprintf(buf, cap, "1f not read");
        return;
    }
    snprintf(buf, cap, "1f = %02x (%s, %s Hz, %s, RDCAP %u)", (unsigned)r1f,
             marvin_acapout_saa_locked((uint8_t)r1f) ? "locked" : "NOT LOCKED", (r1f & 0x20) ? "60" : "50",
             (r1f & 0x80) ? "interlaced" : "not interlaced", (unsigned)(r1f & 1));
}

int marvin_acapout_input_ok(int is_raw, int test_pattern, const marvin_acapout_level_t *l, int saa_start, int saa_end,
                            char *why, size_t cap)
{
    if (why && cap)
        why[0] = 0;
    if (is_raw) {
        if (!l || !l->samples) {
            if (why)
                snprintf(why, cap, "no raw samples");
            return 0;
        }
        if (!l->tip_records) {
            if (why)
                snprintf(why, cap, "no sync tips in the raw samples (%u..%u, none with %u below %u): no input",
                         l->min, l->max, MARVIN_ACAPOUT_TIP_MIN, l->thr);
            return 0;
        }
        return 1;
    }
    if (test_pattern)
        return 1;
    int ls = saa_start >= 0 && marvin_acapout_saa_locked((uint8_t)saa_start);
    int le = saa_end >= 0 && marvin_acapout_saa_locked((uint8_t)saa_end);
    if (!ls || !le) {
        if (why)
            snprintf(why, cap, "the SAA7113 was not locked at the %s: no input", !ls && !le ? "start and the end"
                     : !ls ? "start" : "end");
        return 0;
    }
    return 1;
}
