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

#include "pin_acap.h"

#include <stdlib.h>
#include <string.h>

#define LINE_MAX_LEN 2047
#define FS_LEN 13          /* field start record */
#define AUDIO_MAX_N 255
#define FILL_FRAMES 1024   /* silence buffer, stereo frames */

typedef struct {
    uint8_t *pix;
    uint8_t *rows;
    pin_acap_frame_info_t info;
    uint64_t slot;
    int used;
} fbuf_t;

struct pin_acap {
    pin_acap_config_t c;
    unsigned h;
    size_t fsize;
    pin_acap_stats_t st;

    /* vt extension to 64 bits (shared by all records: one counter) */
    int have_vt;
    int have_aref;             /* an audio stamp seen: aref_idx / aref_vt */
    uint32_t aref_idx;
    int64_t aref_vt;
    int64_t vt_last;

    /* line being reassembled */
    int ln_active;
    unsigned ln_key;           /* F | fc5 << 1 | li << 6 */
    unsigned ln_F, ln_fc5, ln_li;
    unsigned ln_seg_len, ln_got, ln_next;
    uint8_t ln_buf[LINE_MAX_LEN + 1];
    int orph_valid;
    unsigned orph_key;

    /* current field */
    int have_field;
    unsigned cur_F;
    uint32_t cur_fc16;
    int64_t cur_vt;

    /* frame being assembled (asmb holds its pixels and row status) */
    int fr_open;
    int fr_has_first, fr_has_second;
    uint32_t fr_fc16;          /* field counter of the frame's first field */
    int64_t fr_vt;
    int fr_vt_exact;
    unsigned fr_filled, fr_flagged;
    fbuf_t asmb;
    fbuf_t last;               /* last good frame (black before) */
    int have_last;
    fbuf_t *pend;
    unsigned npend;
    uint64_t next_slot;

    /* audio */
    uint64_t aud_next_idx;     /* next expected sample index (extended) */
    uint64_t aud_out;          /* samples emitted = the slot clock */
    int have_ref;
    uint64_t ref_pos;
    int64_t ref_vt;
    int16_t abuf[AUDIO_MAX_N * 2];

    /* raw */
    int have_raw;
};

static const int16_t g_silence[FILL_FRAMES * 2];

static uint32_t rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t gray_decode32(uint32_t g)
{
    g ^= g >> 16;
    g ^= g >> 8;
    g ^= g >> 4;
    g ^= g >> 2;
    g ^= g >> 1;
    return g;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int64_t floordiv(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b) != 0 && ((a < 0) != (b < 0)))
        q--;
    return q;
}

/* ------------------------------------------------------------------ config */

void pin_acap_config_pal(pin_acap_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->line_len = 1440;
    /* BT.656 625: F changes on the EAV of lines 1 and 313; active lines 23-310 and 336-623 */
    c->field_first[0] = 22;
    c->field_first[1] = 23;
    c->field_lines[0] = 288;
    c->field_lines[1] = 288;
    c->field_total[0] = 312;
    c->field_total[1] = 313;
    c->pairs_per_line = 864;
    c->top_f = 0;
    c->first_f = 0;
    c->spf_num = 1920;
    c->spf_den = 1;
    c->pps_num = 1125;
    c->pps_den = 4;
    c->slot_offset = 0;
    c->latency = 2880;
    c->max_bad_rows = 0;
    c->max_audio_gap = 480000;
}

void pin_acap_config_ntsc(pin_acap_config_t *c)
{
    pin_acap_config_pal(c);
    /* (guess) BT.656 525 as the image's generator makes it: F = 0 on lines 4-265 (F changes on the
     * EAV of lines 4 and 266), active from line 20 (F = 0) and 283 (F = 1), 240 lines each, F = 1
     * on the even rows. To be confirmed on hardware with the SAA7113. */
    c->field_first[0] = 16;
    c->field_first[1] = 17;
    c->field_lines[0] = 240;
    c->field_lines[1] = 240;
    c->field_total[0] = 262;
    c->field_total[1] = 263;
    c->pairs_per_line = 858;
    c->top_f = 1;     /* (guess) */
    c->first_f = 0;   /* (guess) */
    c->spf_num = 8008;
    c->spf_den = 5;
    c->latency = 2402;
}

/* ------------------------------------------------------------------ setup */

static void fill_black(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (i & 1) ? 0x10 : 0x80;
}

static int fbuf_alloc(fbuf_t *b, size_t fsize, unsigned h)
{
    b->pix = malloc(fsize);
    b->rows = malloc(h);
    return b->pix && b->rows;
}

static void fbuf_free(fbuf_t *b)
{
    free(b->pix);
    free(b->rows);
}

pin_acap_t *pin_acap_new(const pin_acap_config_t *cfg)
{
    pin_acap_config_t c;
    if (cfg)
        c = *cfg;
    else
        pin_acap_config_pal(&c);
    unsigned top = c.top_f & 1, bot = top ^ 1;
    if (c.line_len < 1 || c.line_len > LINE_MAX_LEN || c.field_lines[0] < 1 || c.field_lines[1] < 1 ||
        !(c.field_lines[top] == c.field_lines[bot] || c.field_lines[top] == c.field_lines[bot] + 1) ||
        c.field_first[0] > 2046 || c.field_first[1] > 2046 || c.spf_num == 0 || c.spf_den == 0 ||
        c.pps_num == 0 || c.pps_den == 0 || c.first_f > 1 || c.top_f > 1)
        return NULL;
    pin_acap_t *a = calloc(1, sizeof(*a));
    if (!a)
        return NULL;
    a->c = c;
    a->h = c.field_lines[0] + c.field_lines[1];
    a->fsize = (size_t)a->h * c.line_len;
    uint64_t spf = c.spf_num / c.spf_den + 1;
    a->npend = c.pending ? c.pending : (unsigned)(c.latency / spf) + 3;
    a->pend = calloc(a->npend, sizeof(fbuf_t));
    int ok = a->pend && fbuf_alloc(&a->asmb, a->fsize, a->h) && fbuf_alloc(&a->last, a->fsize, a->h);
    for (unsigned i = 0; ok && i < a->npend; i++)
        ok = fbuf_alloc(&a->pend[i], a->fsize, a->h);
    if (!ok) {
        pin_acap_free(a);
        return NULL;
    }
    fill_black(a->last.pix, a->fsize);
    memset(a->last.rows, PIN_ACAP_ROW_MISSING, a->h);
    return a;
}

void pin_acap_free(pin_acap_t *a)
{
    if (!a)
        return;
    fbuf_free(&a->asmb);
    fbuf_free(&a->last);
    if (a->pend)
        for (unsigned i = 0; i < a->npend; i++)
            fbuf_free(&a->pend[i]);
    free(a->pend);
    free(a);
}

const pin_acap_stats_t *pin_acap_stats(const pin_acap_t *a)
{
    return &a->st;
}

unsigned pin_acap_height(const pin_acap_t *a)
{
    return a->h;
}

uint64_t pin_acap_slot_start(const pin_acap_t *a, uint64_t k)
{
    return k * a->c.spf_num / a->c.spf_den;
}

/* ------------------------------------------------------------------ vt */

static int64_t vt_extend(pin_acap_t *a, uint32_t v)
{
    if (!a->have_vt) {
        a->have_vt = 1;
        a->vt_last = v;
        return a->vt_last;
    }
    int32_t d = (int32_t)(v - (uint32_t)a->vt_last);
    a->vt_last += d;
    return a->vt_last;
}

/* Slot of a frame whose first field is at vt: floor((pos + offset) / spf), pos from the latest
 * audio stamp. Exact: everything in units of 1 / (pps_num * spf_num). */
static int64_t slot_of(const pin_acap_t *a, int64_t vt)
{
    const pin_acap_config_t *c = &a->c;
    int64_t num = ((int64_t)a->ref_pos + c->slot_offset) * (int64_t)c->pps_num + (vt - a->ref_vt) * (int64_t)c->pps_den;
    return floordiv(num * (int64_t)c->spf_den, (int64_t)c->pps_num * c->spf_num);
}

/* ------------------------------------------------------------------ frames and slots */

static void emit(pin_acap_t *a, const fbuf_t *b, unsigned flags)
{
    pin_acap_stats_t *s = &a->st;
    s->slots++;
    if (flags & PIN_ACAP_FRAME_BLACK)
        s->slots_black++;
    else if (flags & PIN_ACAP_FRAME_REPEATED)
        s->slots_repeated++;
    else if (flags & PIN_ACAP_FRAME_DAMAGED)
        s->slots_damaged++;
    else
        s->slots_good++;
    if (a->c.on_frame) {
        pin_acap_frame_info_t info = b->info;
        info.row_status = b->rows;
        a->c.on_frame(a->c.user, a->next_slot, b->pix, a->c.line_len, a->h, flags,
                      (flags & PIN_ACAP_FRAME_BLACK) ? NULL : &info);
    }
}

static void frame_close(pin_acap_t *a)
{
    if (!a->fr_open)
        return;
    a->fr_open = 0;
    pin_acap_stats_t *s = &a->st;
    unsigned missing = a->h - a->fr_filled, flagged = a->fr_flagged;
    s->frames++;
    if (missing)
        s->frames_incomplete++;
    else if (flagged)
        s->frames_flagged++;
    else
        s->frames_good++;
    if (missing + flagged > a->c.max_bad_rows) {
        s->frames_rejected++;
        return;
    }
    if (!a->have_ref) {
        s->frames_unplaced++;
        return;
    }
    int64_t slot = slot_of(a, a->fr_vt);
    if (slot < 0 || (uint64_t)slot < a->next_slot) {
        s->frames_late++;
        return;
    }
    fbuf_t *free_e = NULL;
    for (unsigned i = 0; i < a->npend; i++) {
        if (a->pend[i].used && a->pend[i].slot == (uint64_t)slot) {
            s->frames_extra++;
            return;
        }
        if (!a->pend[i].used && !free_e)
            free_e = &a->pend[i];
    }
    if (!free_e) {
        s->frames_unplaced++;
        return;
    }
    /* missing rows: from the previous accepted frame (still held, or the last emitted; black
     * before any) */
    if (missing) {
        const fbuf_t *prev = &a->last;
        for (unsigned i = 0; i < a->npend; i++)
            if (a->pend[i].used && (prev == &a->last || a->pend[i].slot > prev->slot))
                prev = &a->pend[i];
        for (unsigned r = 0; r < a->h; r++)
            if (a->asmb.rows[r] == PIN_ACAP_ROW_MISSING)
                memcpy(a->asmb.pix + (size_t)r * a->c.line_len, prev->pix + (size_t)r * a->c.line_len,
                       a->c.line_len);
    }
    fbuf_t t = *free_e;
    *free_e = a->asmb;
    a->asmb = t;
    free_e->used = 1;
    free_e->slot = (uint64_t)slot;
    free_e->info.vt = a->fr_vt;
    free_e->info.vt_exact = a->fr_vt_exact;
    free_e->info.field = a->fr_fc16 & 0xffff;
    free_e->info.rows_missing = missing;
    free_e->info.rows_flagged = flagged;
    free_e->info.row_status = NULL;
}

static void emit_slot(pin_acap_t *a)
{
    fbuf_t *e = NULL;
    for (unsigned i = 0; i < a->npend; i++) {
        if (!a->pend[i].used)
            continue;
        if (a->pend[i].slot == a->next_slot)
            e = &a->pend[i];
        else if (a->pend[i].slot < a->next_slot)
            a->pend[i].used = 0;   /* cannot happen: late frames are not held */
    }
    if (e) {
        unsigned flags = (e->info.rows_missing || e->info.rows_flagged) ? PIN_ACAP_FRAME_DAMAGED : 0;
        emit(a, e, flags);
        fbuf_t t = a->last;
        a->last = *e;
        *e = t;
        e->used = 0;
        a->last.used = 0;
        a->have_last = 1;
    } else {
        emit(a, &a->last, a->have_last ? PIN_ACAP_FRAME_REPEATED : PIN_ACAP_FRAME_BLACK);
    }
    a->next_slot++;
}

static void emit_ready(pin_acap_t *a, int flush)
{
    for (;;) {
        uint64_t end = pin_acap_slot_start(a, a->next_slot + 1);
        if (a->aud_out < end + (flush ? 0 : a->c.latency))
            break;
        /* the frame being assembled is closed when its slot is due */
        if (a->fr_open && a->have_ref) {
            int64_t s = slot_of(a, a->fr_vt);
            if (s <= (int64_t)a->next_slot)
                frame_close(a);
        }
        emit_slot(a);
    }
}

static void frame_open(pin_acap_t *a)
{
    a->fr_open = 1;
    a->fr_has_first = a->fr_has_second = 0;
    a->fr_filled = a->fr_flagged = 0;
    memset(a->asmb.rows, PIN_ACAP_ROW_MISSING, a->h);
}

/* A new field: F, its 16-bit counter, vt of its start (exact from a field start record, or
 * estimated). */
static void field_begin(pin_acap_t *a, unsigned F, uint32_t fc16, int64_t vt, int exact)
{
    const pin_acap_config_t *c = &a->c;
    unsigned first = c->first_f, second = first ^ 1;
    a->have_field = 1;
    a->cur_F = F;
    a->cur_fc16 = fc16 & 0xffff;
    a->cur_vt = vt;
    if (F == second && a->fr_open && a->fr_has_first && !a->fr_has_second &&
        ((fc16 - a->fr_fc16) & 0xffff) == 1) {
        a->fr_has_second = 1;
        return;
    }
    frame_close(a);
    frame_open(a);
    if (F == first) {
        a->fr_has_first = 1;
        a->fr_fc16 = fc16 & 0xffff;
        a->fr_vt = vt;
        a->fr_vt_exact = exact;
    } else {
        /* first field missing: the frame starts one field earlier */
        a->fr_has_second = 1;
        a->fr_fc16 = (fc16 - 1) & 0xffff;
        a->fr_vt = vt - (int64_t)c->field_total[first] * c->pairs_per_line;
        a->fr_vt_exact = 0;
    }
}

static void on_field_start(pin_acap_t *a, const uint8_t *p, unsigned len)
{
    pin_acap_stats_t *s = &a->st;
    if (len != FS_LEN || (p[0] & 0xf0)) {
        s->malformed++;
        return;
    }
    s->field_starts++;
    unsigned F = p[0] & 1;
    int first = (p[0] >> 3) & 1;
    if (p[0] & 0x04)
        s->field_prot++;
    uint32_t fc16 = rd16(p + 1);
    int64_t vt = vt_extend(a, rd32(p + 3));
    if (!first)
        s->last_field_lines = rd16(p + 7);
    if (first && a->have_field)
        s->restarts++;
    if (a->have_field && !first) {
        uint32_t d = (fc16 - a->cur_fc16) & 0xffff;
        if (d == 0 && F == a->cur_F) {
            /* same field again (cannot happen in order): take the exact vt */
            a->cur_vt = vt;
            if (a->fr_open && F == a->c.first_f && a->fr_fc16 == fc16) {
                a->fr_vt = vt;
                a->fr_vt_exact = 1;
            }
            return;
        }
        if (((d & 1) ^ a->cur_F) != F)
            s->field_parity++;
    }
    field_begin(a, F, fc16, vt, 1);
}

/* A complete line: place it. */
static void line_done(pin_acap_t *a, unsigned F, unsigned fc5, unsigned li, unsigned flags, const uint8_t *data)
{
    pin_acap_stats_t *s = &a->st;
    const pin_acap_config_t *c = &a->c;
    if (flags) {
        s->lines_flagged++;
        for (int b = 0; b < 8; b++)
            if (flags & (1u << b))
                s->line_flag[b]++;
    } else {
        s->lines_ok++;
    }
    if (!a->have_field) {
        s->lines_unplaced++;
        return;
    }
    if (F != a->cur_F || fc5 != (a->cur_fc16 & 31)) {
        /* a field start record is missing: infer the field from the counter bits */
        unsigned d = (fc5 - a->cur_fc16) & 31;
        if (d == 0 || (((d & 1) ^ a->cur_F) != F)) {
            s->lines_unplaced++;
            return;
        }
        int64_t vt = a->cur_vt;
        unsigned f = a->cur_F;
        for (unsigned i = 0; i < d; i++) {
            vt += (int64_t)c->field_total[f] * c->pairs_per_line;
            f ^= 1;
        }
        s->fields_inferred++;
        field_begin(a, F, a->cur_fc16 + d, vt, 0);
    }
    if (li < c->field_first[F] || li - c->field_first[F] >= c->field_lines[F]) {
        s->lines_outside++;
        return;
    }
    if (!a->fr_open) {
        s->lines_late++;
        return;
    }
    unsigned i = li - c->field_first[F];
    unsigned row = F == c->top_f ? 2 * i : 2 * i + 1;
    if (a->asmb.rows[row] != PIN_ACAP_ROW_MISSING) {
        s->lines_duplicate++;
        return;
    }
    memcpy(a->asmb.pix + (size_t)row * c->line_len, data, c->line_len);
    a->asmb.rows[row] = flags ? PIN_ACAP_ROW_FLAGGED : PIN_ACAP_ROW_GOOD;
    a->fr_filled++;
    if (flags)
        a->fr_flagged++;
    if (a->fr_filled == a->h)
        frame_close(a);   /* complete: no need to wait for the next field */
}

static void line_abandon(pin_acap_t *a)
{
    if (a->ln_active) {
        a->st.lines_incomplete++;
        a->ln_active = 0;
    }
}

static void on_segment(pin_acap_t *a, const uint8_t *p, unsigned len)
{
    pin_acap_stats_t *s = &a->st;
    unsigned line_len = a->c.line_len;
    if (len < 5) {
        s->malformed++;
        return;
    }
    unsigned b0 = p[0];
    unsigned F = b0 & 1, first = (b0 >> 2) & 1, last = (b0 >> 3) & 1, idx = b0 >> 4;
    unsigned w = rd16(p + 1);
    unsigned li = w & 0x7ff, fc5 = w >> 11;
    unsigned drop = p[3];
    unsigned key = F | fc5 << 1 | li << 6;
    unsigned dl = len - 4 - last;
    unsigned flags = last ? p[len - 1] : 0;
    if (li == 0x7ff || first != (idx == 0) || (!first && drop) || dl < 1 || dl > line_len || (flags & 0x80)) {
        s->malformed++;
        if (a->ln_active && (key == a->ln_key || first))
            line_abandon(a);
        return;
    }
    s->segments++;
    if (first) {
        line_abandon(a);
        a->orph_valid = 0;
        s->lines_dropped += drop;
        if (drop == 255)
            s->lines_drop_saturated++;
        if (last ? dl != line_len : dl >= line_len) {
            s->malformed++;   /* line_len does not match the image's register 21-22 */
            return;
        }
        a->ln_active = 1;
        a->ln_key = key;
        a->ln_F = F;
        a->ln_fc5 = fc5;
        a->ln_li = li;
        a->ln_seg_len = dl;
        a->ln_got = 0;
        a->ln_next = 1;
    } else {
        if (!a->ln_active || key != a->ln_key || idx != a->ln_next) {
            /* a segment missing: the line is incomplete; the rest of a line whose start is
             * missing counts as one incomplete line */
            int same = a->ln_active && key == a->ln_key;
            line_abandon(a);
            if (!same && (!a->orph_valid || a->orph_key != key))
                s->lines_incomplete++;
            a->orph_valid = 1;
            a->orph_key = key;
            return;
        }
        unsigned left = line_len - a->ln_got;
        unsigned want = left < a->ln_seg_len ? left : a->ln_seg_len;
        if (dl != want || (last != 0) != (left == dl)) {
            s->malformed++;
            line_abandon(a);
            return;
        }
        a->ln_next++;
    }
    memcpy(a->ln_buf + a->ln_got, p + 4, dl);
    a->ln_got += dl;
    if (last) {
        a->ln_active = 0;
        line_done(a, a->ln_F, a->ln_fc5, a->ln_li, flags, a->ln_buf);
    } else if (a->ln_got >= line_len) {
        s->malformed++;
        a->ln_active = 0;
    }
}

/* ------------------------------------------------------------------ audio */

static void audio_out(pin_acap_t *a, const int16_t *pcm, unsigned n)
{
    if (a->c.on_audio && n)
        a->c.on_audio(a->c.user, a->aud_out, pcm, n);
    a->aud_out += n;
    a->st.audio_samples += n;
}

static void on_audio_block(pin_acap_t *a, const uint8_t *p, unsigned len)
{
    pin_acap_stats_t *s = &a->st;
    if (len < 12 + 4 + 2 || (len - 14) % 4 || (len - 14) / 4 > AUDIO_MAX_N) {
        s->malformed++;
        return;
    }
    unsigned n = (len - 14) / 4;
    uint32_t idx = rd32(p);
    uint32_t d = idx - (uint32_t)a->aud_next_idx;
    if ((int32_t)d < 0) {
        s->audio_backwards++;
        return;
    }
    /* vt[15:0] in Gray code (bytes 6-7 are 0): unwrapped against the prediction from the previous
     * block (audio is locked to LLC: exactly pps_num / pps_den pairs per sample), else against the
     * latest full vt of a field start or raw chunk (the stream starts near vt 0) */
    uint32_t v16 = gray_decode32(rd16(p + 4));
    int64_t pred = a->have_aref ? a->aref_vt + (int64_t)(idx - a->aref_idx) * (int64_t)a->c.pps_num / (int64_t)a->c.pps_den
                                : (a->have_vt ? a->vt_last : 0);
    int64_t vt = pred + (int16_t)(uint16_t)(v16 - (uint32_t)(pred & 0xffff));
    a->have_aref = 1;
    a->aref_idx = idx;
    a->aref_vt = vt;
    s->audio_blocks++;
    if (d > a->c.max_audio_gap) {
        s->audio_jumps++;
    } else if (d) {
        s->audio_gaps++;
        s->audio_fill += d;
        for (uint32_t left = d; left;) {
            unsigned k = left < FILL_FRAMES ? left : FILL_FRAMES;
            audio_out(a, g_silence, k);
            left -= k;
        }
    }
    a->aud_next_idx += (uint64_t)d + n;
    a->have_ref = 1;
    a->ref_pos = a->aud_out;
    a->ref_vt = vt;
    s->have_stamp = 1;
    s->stamp_pos = a->aud_out;
    s->stamp_vt = vt;
    s->stamp_ifclk = rd32(p + 8);
    for (unsigned i = 0; i < 2 * n; i++)
        a->abuf[i] = (int16_t)rd16(p + 12 + 2 * i);
    unsigned tf = p[len - 2];
    if (tf & 1)
        s->audio_not_ready++;
    if (tf & 2)
        s->audio_invalid += p[len - 1];
    audio_out(a, a->abuf, n);
    emit_ready(a, 0);
}

/* ------------------------------------------------------------------ raw */

static void on_raw_chunk(pin_acap_t *a, const uint8_t *p, unsigned len)
{
    pin_acap_stats_t *s = &a->st;
    if (len < 6) {
        s->malformed++;
        return;
    }
    unsigned flags = p[4];
    unsigned n = len - 5;
    int dec = flags & PIN_ACAP_RAW_DECIMATED;
    if ((flags & 0xf0) || (!dec && (n & 1))) {
        s->malformed++;
        return;
    }
    int64_t vt = vt_extend(a, rd32(p));
    s->raw_chunks++;
    s->raw_bytes += n;
    if (flags & PIN_ACAP_RAW_FIFO_LOST)
        s->raw_fifo_lost++;
    if (a->have_raw) {
        if (vt > s->raw_next_vt) {
            s->raw_gaps++;
            s->raw_lost_pairs += (uint64_t)(vt - s->raw_next_vt);
        } else if (vt < s->raw_next_vt) {
            s->raw_overlaps++;
        }
    }
    a->have_raw = 1;
    s->raw_next_vt = vt + (dec ? n : n / 2);
    if (a->c.on_raw)
        a->c.on_raw(a->c.user, vt, flags, p + 5, n);
}

/* ------------------------------------------------------------------ entry points */

void pin_acap_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len)
{
    pin_acap_t *a = user;
    if (!a)
        return;
    a->st.records++;
    if (!payload && len) {
        a->st.malformed++;
        return;
    }
    if (stream == 3) {
        switch (rtype) {
        case PIN_ACAP_REC_LINE: on_segment(a, payload, len); return;
        case PIN_ACAP_REC_FIELD: on_field_start(a, payload, len); return;
        case PIN_ACAP_REC_RAW: on_raw_chunk(a, payload, len); return;
        case PIN_ACAP_REC_COMPRESSED: a->st.compressed++; return;
        default: break;
        }
    } else if (stream == 4 && rtype == PIN_ACAP_REC_AUDIO) {
        on_audio_block(a, payload, len);
        return;
    }
    a->st.unknown++;
}

void pin_acap_poll(pin_acap_t *a)
{
    emit_ready(a, 0);
}

void pin_acap_flush(pin_acap_t *a)
{
    line_abandon(a);
    frame_close(a);
    emit_ready(a, 1);
    for (unsigned i = 0; i < a->npend; i++)
        if (a->pend[i].used) {
            a->pend[i].used = 0;
            a->st.frames_unemitted++;
        }
}
