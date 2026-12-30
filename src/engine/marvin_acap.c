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

#include "marvin_acap.h"
#include "marvin_acapline.h"
#include "marvin_codec.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LINE_MAX_LEN 2047
#define FILL_FRAMES 1024   /* silence buffer, stereo frames */
#define ACAP_PI 3.14159265358979323846
#define AHIST 256          /* emitted audio kept for the fade-out of a gap fill (> MARVIN_ACAP_FADE) */
#define NOVIDEO_RING 64
#define YH_SIZE 4096       /* lane-0 history of coded raw records (>= line_pairs + raw_pairs) */
#define YH_RECS 64
#define RAW_MAX (2 * MARVIN_CODEC_MAX_N)
#define ABUF 256           /* received samples handled at a time */
#define CAD_MAX 16         /* cadence: fields remembered while V is off it */
#define CAD_NEW 6          /* ... V periods in a row that make another cadence the source's */
#define FW_RING 32         /* own field timing: the V blankings looked at */
#define FW_NEAR 2          /* ... lines off the timing that are only the decoder's jitter */
#define FW_STEADY 200      /* ... V blankings in a row on the timing that end it */
#define FW_LOST 80         /* ... V blankings after which FW_HITS must have come near it */
#define FW_HITS 3
#define FW_HOLD 10         /* ... windows of FW_LOST without, that end it */
#define FW_ALT 30          /* ... V blankings in a row on another timing that end it */
#define REC_GAP 8          /* a record index this far past the last one: records are missing (a line has ~3) */

typedef struct {
    uint8_t *pix;
    uint8_t *rows;
    marvin_acap_frame_info_t info;
    uint64_t slot;
    int used;
} fbuf_t;

/* a field in a stretch off the cadence */
typedef struct {
    uint64_t id;               /* 0 = no field began at that V */
    unsigned F;
    int lines;                 /* how far too high its rows are */
    int64_t mid;               /* its place in mark_unlocked */
    int marked;                /* marked unlocked now */
} cadf_t;

struct marvin_acap {
    marvin_acap_config_t c;
    unsigned h;
    size_t fsize;
    marvin_acap_stats_t st;

    /* current field (the host's: from a field start, or cut at the end of V blanking) */
    int have_field;
    int fld_dead;              /* cut by sync loss: its lines are not placed until the next field */
    int dead_long;             /* dead because it ran dead_lines without a start: slots NOVIDEO */
    unsigned cur_F;
    uint32_t cur_fc;           /* field counter, extended from bits 4:0 (+ the cut fields) */
    uint64_t row0;             /* host line number of the field's first active row */
    uint64_t fld_l0;           /* host line number of the field's line 0 */
    /* the decoder's field (the last field start, given or inferred): its F, counter bits, line */
    int have_hw;
    unsigned hw_F, hw_fc5;
    unsigned cur_li;           /* its last line number (counted on past the FPGA's 2046) */
    int hw_sat;                /* the FPGA's line number saturated (0x7fe, then 0x7ff) */
    uint64_t hw_base;          /* host line number of its line 0 */
    /* host line count: one per BT.656 record, plus the records the line numbers show missing */
    uint64_t aln;
    int64_t last_qx;
    int had_line;
    /* V blanking: in a run of V = 1 lines; the last end of V blanking (first V = 0 line after it) */
    int in_v, have_vs, fs_since_vs;
    uint64_t vs_aln;
    int64_t vs_x;
    /* vertical lock */
    unsigned bad_run, good_run;
    int64_t bad_mid[8], good_mid[8]; /* middle (x) of the fields of the current bad / good run */
    uint64_t unl_slot[NOVIDEO_RING]; /* slot + 1 of slots marked unlocked, with a count of fields */
    unsigned unl_cnt[NOVIDEO_RING];
    /* the source's cadence (on_move) */
    enum { CAD_NONE, CAD_ON, CAD_OFF } cad_st; /* not known, V is on it, V is off it */
    unsigned cad_p;            /* parity, by the periods, of the field at cad_q */
    uint64_t cad_q;            /* host line where V blanking ends by the cadence, the latest field */
    uint64_t cad_per;          /* the V period before */
    unsigned cad_ok, cad_new;  /* off it: ends of V on it again / periods of a cadence, in a row */
    cadf_t cad_last;           /* the field at the last end of V */
    cadf_t cad[CAD_MAX];       /* off it: [0] the last field before, then every one since */
    unsigned cad_n;
    /* own field timing (on_move) */
    uint64_t fw_v[FW_RING];    /* off: the last ends of V blanking (host lines), and the chip's F there */
    uint8_t fw_f[FW_RING];
    unsigned fw_n;
    int fw_on;
    unsigned fw_p;             /* the current field: parity, */
    uint64_t fw_q;             /* ... host line where its V blanking ends */
    unsigned fw_seen, fw_near; /* V blankings in this window, those near the timing */
    unsigned fw_lost;          /* windows in a row without FW_HITS: the timing is unconfirmed */
    unsigned fw_run;           /* V blankings in a row near the timing */
    unsigned fw_exact;         /* V blankings in a row on the timing */
    int fw_side;               /* > 0 / < 0: so many in a row late / early */
    uint64_t fw_alt;           /* the last end of V that was not near, those in a row that agree */
    unsigned fw_alt_n;
    uint64_t fid;              /* the current field's id */
    unsigned par_miss;         /* field starts in a row whose F was not the alternation's */
    /* a field start waiting for the end of its V blanking */
    int pend_fs, pend_exact;
    unsigned pend_F;
    uint32_t pend_fc;
    int64_t pend_x;
    uint64_t pend_l0;
    uint64_t tl_open;          /* transport-loss counters when the frame being built was opened */

    /* frame being assembled (asmb holds its pixels and row status). Positions "x" are in units of
     * 1 / pps_num samples. */
    int fr_open;
    int fr_has_first, fr_has_second;
    uint64_t fr_fid[2];        /* per F: its fields' ids */
    uint32_t fr_fc;            /* field counter of the frame's first field */
    int64_t fr_posx;
    int fr_exact;
    unsigned fr_filled, fr_flagged;
    int prev_rows;             /* the frame closed before had video rows (video was running) */
    fbuf_t asmb;
    fbuf_t last;               /* last good frame (black before) */
    fbuf_t black;
    int have_last;
    fbuf_t *pend;
    unsigned npend;
    uint64_t next_slot;
    uint64_t novideo[NOVIDEO_RING]; /* slot + 1 of slots that saw synthetic lines */

    /* coded raw records: lane-0 history by stream position (pairs), for 2-D references; which
     * records of the last YH_RECS are in it (decoded) */
    uint8_t *yh;
    uint64_t yh_rec[YH_RECS];  /* record index + 1 of the slot's samples (0 = none) */
    unsigned yh_n[YH_RECS];
    uint8_t *rawbuf;           /* decoded payload */
    /* Y / C phase detector */
    int phase;                 /* -1 unknown, 0 / 1 */
    unsigned ph_pairs, ph_c[2];/* this line's pairs and samples below the threshold per position */
    int ph_cand;               /* evidence of the last lines: -1 none, 0 / 1 */
    unsigned ph_run;
    uint8_t *refbuf;
    uint8_t linebuf[LINE_MAX_LEN]; /* the line, decoded */

    /* audio */
    uint64_t aud_next;         /* next expected sample index */
    uint64_t aud_out;          /* sample position of the next sample (the slot clock; the lead-in
                                * included, emitted or not) */
    int16_t abuf[ABUF * 2];
    /* gap concealment: the last AHIST emitted stereo frames (a ring, by aud_out), the fade-in still to
     * apply to the samples after a long gap (samples left of MARVIN_ACAP_FADE) */
    int16_t ahist[AHIST * 2];
    unsigned fade_in;
    int in_gap;                /* a gap whose end is not known yet was filled so far */
    uint64_t rec_pos;          /* sample position of the record handled last */
    uint64_t rec_index;        /* its sample index */

    /* start / stop edges */
    int started;               /* the first record was seen */
    int lead;                  /* lead-in: waiting for the first frame start (no slot grid yet) */
    int aligned;
    uint64_t base;             /* B: sample position of slot 0 */
    int16_t *lbuf;             /* lead-in audio (delivered if no frame start comes) */
    size_t lbuf_n, lbuf_cap;
    uint64_t lead_fill, lead_gaps, lead_interp;
    uint64_t lead_from;        /* sample position where the lead-in's window (re)started: a gap restarts it */
    int have_limit;            /* flush: slots from `limit` on are not emitted (the cut frame's) */
    uint64_t limit;
    int64_t cut_pos;           /* on_every: the cut frame's start, -1 none */
};

static const int16_t g_silence[FILL_FRAMES * 2];

static unsigned rd16(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static int64_t floordiv(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b) != 0 && ((a < 0) != (b < 0)))
        q--;
    return q;
}

/* ------------------------------------------------------------------ config */

void marvin_acap_config_pal(marvin_acap_config_t *c)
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
    c->raw_pairs = 432;
    c->raw_y_first = 1;
    c->phase_thr = 0x30;
    c->phase_n = 4;
    c->slot_offset = 0;
    c->align = 1;
    c->align_max = 0;
    c->latency = 2880;
    c->max_bad_rows = 0;
    c->long_ok = 1;
    c->max_audio_gap = 0x8000;
    c->novideo_black = 1;
    c->vcut = 1;
    c->vcut_min = 280;
    c->vcut_max = 350;
    c->dead_lines = 700;     /* 2 x 313 + 74 */
    c->lock_min = 310;
    c->lock_max = 315;
    c->unlock_n = 3;
    c->relock_n = 2;
}

void marvin_acap_config_ntsc(marvin_acap_config_t *c)
{
    marvin_acap_config_pal(c);
    /* BT.656 525 (F changes on the EAV of lines 4 and 266), the rows of DV and of the software
     * decoder: lines 23-262 (F = 0, the bottom field, first in time) on the odd rows, 285-524 on
     * the even ones (BFF). The SAA7113 as set up (register 0x10: OFTS = 01, VRLN = 1; measured) has V = 0,
     * and so video, on lines 21-262 and 284-525: skip the first two and the first one. */
    c->field_first[0] = 19;
    c->field_first[1] = 19;
    c->v_skip[0] = 2;
    c->v_skip[1] = 1;
    c->field_lines[0] = 240;
    c->field_lines[1] = 240;
    c->field_total[0] = 262;
    c->field_total[1] = 263;
    c->pairs_per_line = 858;
    c->top_f = 1;
    c->first_f = 0;
    c->spf_num = 8008;
    c->spf_den = 5;
    c->latency = 2402;
    /* the PAL values scaled to 262 / 263 lines per field */
    c->vcut_min = 235;
    c->vcut_max = 294;
    c->dead_lines = 588;
    c->lock_min = 260;
    c->lock_max = 265;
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

marvin_acap_t *marvin_acap_new(const marvin_acap_config_t *cfg)
{
    marvin_acap_config_t c;
    if (cfg)
        c = *cfg;
    else
        marvin_acap_config_pal(&c);
    unsigned top = c.top_f & 1, bot = top ^ 1;
    if (c.line_len < 1 || c.line_len > LINE_MAX_LEN || c.field_lines[0] < 1 || c.field_lines[1] < 1 ||
        !(c.field_lines[top] == c.field_lines[bot] || c.field_lines[top] == c.field_lines[bot] + 1) ||
        c.field_first[0] > 2046 || c.field_first[1] > 2046 || c.spf_num == 0 || c.spf_den == 0 ||
        c.pps_num == 0 || c.pps_den == 0 || c.first_f > 1 || c.top_f > 1 ||
        (c.lock_max && (c.lock_min > c.lock_max || c.unlock_n < 1 || c.unlock_n > 8 || c.relock_n < 1 ||
                        c.relock_n > 8)) ||
        (c.vcut && c.vcut_min > c.vcut_max))
        return NULL;
    marvin_acap_t *a = calloc(1, sizeof(*a));
    if (!a)
        return NULL;
    a->c = c;
    a->h = c.field_lines[0] + c.field_lines[1];
    a->fsize = (size_t)a->h * c.line_len;
    uint64_t spf = c.spf_num / c.spf_den + 1;
    a->npend = c.pending ? c.pending : (unsigned)(c.latency / spf) + 3;
    a->pend = calloc(a->npend, sizeof(fbuf_t));
    int ok = a->pend && fbuf_alloc(&a->asmb, a->fsize, a->h) && fbuf_alloc(&a->last, a->fsize, a->h) &&
             fbuf_alloc(&a->black, a->fsize, a->h);
    for (unsigned i = 0; ok && i < a->npend; i++)
        ok = fbuf_alloc(&a->pend[i], a->fsize, a->h);
    a->yh = ok ? malloc(YH_SIZE) : NULL;
    a->rawbuf = ok ? malloc(RAW_MAX) : NULL;
    a->refbuf = ok ? malloc(MARVIN_CODEC_MAX_N) : NULL;
    ok = ok && a->yh && a->rawbuf && a->refbuf;
    if (!ok) {
        marvin_acap_free(a);
        return NULL;
    }
    a->cut_pos = -1;
    a->phase = -1;
    a->ph_cand = -2;
    a->aln = 1u << 20;   /* the host line count: room below for a first field's line number */
    fill_black(a->last.pix, a->fsize);
    memset(a->last.rows, MARVIN_ACAP_ROW_MISSING, a->h);
    fill_black(a->black.pix, a->fsize);
    memset(a->black.rows, MARVIN_ACAP_ROW_MISSING, a->h);
    return a;
}

void marvin_acap_free(marvin_acap_t *a)
{
    if (!a)
        return;
    free(a->yh);
    free(a->rawbuf);
    free(a->refbuf);
    free(a->lbuf);
    fbuf_free(&a->asmb);
    fbuf_free(&a->last);
    fbuf_free(&a->black);
    if (a->pend)
        for (unsigned i = 0; i < a->npend; i++)
            fbuf_free(&a->pend[i]);
    free(a->pend);
    free(a);
}

const marvin_acap_stats_t *marvin_acap_stats(const marvin_acap_t *a)
{
    return &a->st;
}

unsigned marvin_acap_height(const marvin_acap_t *a)
{
    return a->h;
}

uint64_t marvin_acap_slot_start(const marvin_acap_t *a, uint64_t k)
{
    return a->base + k * a->c.spf_num / a->c.spf_den;
}

/* slot of a position in 1 / pps_num samples: the slot whose audio holds it; frame = 1: a frame's
 * position (aligned: rounded, a frame starts on its slot's first sample) */
static int64_t slot_of_x(const marvin_acap_t *a, int64_t posx, int frame)
{
    const marvin_acap_config_t *c = &a->c;
    int64_t num = (posx + (c->slot_offset - (int64_t)a->base) * (int64_t)c->pps_num) * (int64_t)c->spf_den;
    if (frame && a->aligned)
        num += (int64_t)c->pps_num * c->spf_num / 2;
    return floordiv(num, (int64_t)c->pps_num * c->spf_num);
}

/* ------------------------------------------------------------------ frames and slots */

static void emit(marvin_acap_t *a, const fbuf_t *b, unsigned flags)
{
    marvin_acap_stats_t *s = &a->st;
    s->slots++;
    if (flags & MARVIN_ACAP_FRAME_NOVIDEO)
        s->slots_novideo++;
    if (flags & MARVIN_ACAP_FRAME_UNLOCKED)
        s->slots_unlocked++;
    if (flags & MARVIN_ACAP_FRAME_BLACK)
        s->slots_black++;
    else if (flags & MARVIN_ACAP_FRAME_REPEATED)
        s->slots_repeated++;
    else if (flags & MARVIN_ACAP_FRAME_DAMAGED)
        s->slots_damaged++;
    else
        s->slots_good++;
    if (a->c.on_frame) {
        marvin_acap_frame_info_t info = b->info;
        info.row_status = b->rows;
        a->c.on_frame(a->c.user, a->next_slot, b->pix, a->c.line_len, a->h, flags,
                      (flags & MARVIN_ACAP_FRAME_BLACK) ? NULL : &info);
    }
}

/* the counters that say records were lost or dropped on the way (transport, FPGA FIFO) */
static uint64_t transport_count(const marvin_acap_t *a)
{
    const marvin_acap_stats_t *s = &a->st;
    return s->records_missing + s->lines_vdrop + s->lines_badcode + s->record_gaps;
}

static void frame_close(marvin_acap_t *a)
{
    if (!a->fr_open)
        return;
    a->fr_open = 0;
    a->prev_rows = a->fr_filled > 0;
    marvin_acap_stats_t *s = &a->st;
    unsigned missing = a->h - a->fr_filled, flagged = a->fr_flagged;
    s->frames++;
    if (missing)
        s->frames_incomplete++;
    else if (flagged)
        s->frames_flagged++;
    else
        s->frames_good++;
    if (a->c.on_every) {
        if (a->lead) {
            s->frames_lead++;
            return;
        }
        marvin_acap_frame_info_t info;
        memset(&info, 0, sizeof(info));
        info.pos = floordiv(a->fr_posx, a->c.pps_num);
        info.pos_exact = a->fr_exact;
        info.field = a->fr_fc & 31;
        info.rows_missing = missing;
        info.rows_flagged = flagged;
        info.row_status = a->asmb.rows;
        info.fid[0] = a->fr_fid[0];
        info.fid[1] = a->fr_fid[1];
        info.transport_loss = transport_count(a) != a->tl_open;
        a->c.on_every(a->c.user, a->asmb.pix, &info);
        return;
    }
    if (missing + flagged > a->c.max_bad_rows) {
        s->frames_rejected++;
        return;
    }
    int64_t slot = slot_of_x(a, a->fr_posx, 1);
    if (slot < 0) {
        s->frames_lead++;   /* a part frame before slot 0: the start edge */
        return;
    }
    if ((uint64_t)slot < a->next_slot) {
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
            if (a->asmb.rows[r] == MARVIN_ACAP_ROW_MISSING)
                memcpy(a->asmb.pix + (size_t)r * a->c.line_len, prev->pix + (size_t)r * a->c.line_len,
                       a->c.line_len);
    }
    fbuf_t t = *free_e;
    *free_e = a->asmb;
    a->asmb = t;
    free_e->used = 1;
    free_e->slot = (uint64_t)slot;
    free_e->info.pos = floordiv(a->fr_posx, a->c.pps_num);
    free_e->info.pos_exact = a->fr_exact;
    free_e->info.field = a->fr_fc & 31;
    free_e->info.rows_missing = missing;
    free_e->info.rows_flagged = flagged;
    free_e->info.row_status = NULL;
    free_e->info.transport_loss = transport_count(a) != a->tl_open;
}

static int slot_unlocked(const marvin_acap_t *a, uint64_t k)
{
    return a->unl_slot[k % NOVIDEO_RING] == k + 1 && a->unl_cnt[k % NOVIDEO_RING] > 0;
}

static void emit_slot(marvin_acap_t *a)
{
    fbuf_t *e = NULL;
    unsigned unl = slot_unlocked(a, a->next_slot) ? MARVIN_ACAP_FRAME_UNLOCKED : 0;
    for (unsigned i = 0; i < a->npend; i++) {
        if (!a->pend[i].used)
            continue;
        if (a->pend[i].slot == a->next_slot)
            e = &a->pend[i];
        else if (a->pend[i].slot < a->next_slot)
            a->pend[i].used = 0;   /* cannot happen: late frames are not held */
    }
    if (e) {
        unsigned flags = (e->info.rows_missing || e->info.rows_flagged) ? MARVIN_ACAP_FRAME_DAMAGED : 0;
        emit(a, e, flags | unl);
        fbuf_t t = a->last;
        a->last = *e;
        *e = t;
        e->used = 0;
        a->last.used = 0;
        a->have_last = 1;
    } else if (a->novideo[a->next_slot % NOVIDEO_RING] == a->next_slot + 1 && a->c.novideo_black) {
        emit(a, &a->black, MARVIN_ACAP_FRAME_BLACK | MARVIN_ACAP_FRAME_NOVIDEO | unl);
    } else {
        emit(a, &a->last, (a->have_last ? MARVIN_ACAP_FRAME_REPEATED : MARVIN_ACAP_FRAME_BLACK) | unl);
    }
    a->next_slot++;
}

static void emit_ready(marvin_acap_t *a, int flush)
{
    if (a->lead)
        return;   /* no slot grid yet */
    if (a->c.on_every)
        return;   /* no slots */
    for (;;) {
        if (a->have_limit && a->next_slot >= a->limit)
            break;
        uint64_t end = marvin_acap_slot_start(a, a->next_slot + 1);
        if (a->aud_out < end + (flush ? 0 : a->c.latency))
            break;
        /* the frame being assembled is closed when its slot is due */
        if (a->fr_open && slot_of_x(a, a->fr_posx, 1) <= (int64_t)a->next_slot)
            frame_close(a);
        emit_slot(a);
    }
}

static void frame_open(marvin_acap_t *a)
{
    a->fr_open = 1;
    a->fr_has_first = a->fr_has_second = 0;
    a->fr_filled = a->fr_flagged = 0;
    a->fr_fid[0] = a->fr_fid[1] = 0;
    a->tl_open = transport_count(a);
    memset(a->asmb.rows, MARVIN_ACAP_ROW_MISSING, a->h);
}

/* A new field: F, its (extended) counter, the position of its line 0 (exact or estimated), and
 * the host line numbers of its line 0 and of its first active row. */
static void field_begin(marvin_acap_t *a, unsigned F, uint32_t fc, int64_t startx, int exact, uint64_t l0,
                        uint64_t row0)
{
    const marvin_acap_config_t *c = &a->c;
    unsigned first = c->first_f, second = first ^ 1;
    a->have_field = 1;
    a->fld_dead = 0;
    a->dead_long = 0;
    a->cur_F = F;
    a->cur_fc = fc;
    a->fld_l0 = l0;
    a->row0 = row0;
    a->fid++;
    if (F == second && a->fr_open && a->fr_has_first && !a->fr_has_second && fc - a->fr_fc == 1) {
        a->fr_has_second = 1;
        a->fr_fid[F] = a->fid;
        return;
    }
    frame_close(a);
    frame_open(a);
    a->fr_fid[F] = a->fid;
    if (F == first) {
        a->fr_has_first = 1;
        a->fr_fc = fc;
        a->fr_posx = startx;
        a->fr_exact = exact;
    } else {
        /* first field missing: the frame starts one field earlier */
        a->fr_has_second = 1;
        a->fr_fc = fc - 1;
        a->fr_posx = startx - (int64_t)c->field_total[first] * c->pairs_per_line * c->pps_den;
        a->fr_exact = 0;
    }
}

static void mark_novideo(marvin_acap_t *a, uint64_t q)
{
    if (a->c.on_every) {
        if (a->c.on_mark)
            a->c.on_mark(a->c.user, MARVIN_ACAP_MARK_NOVIDEO, (int64_t)q);
        return;
    }
    int64_t s = slot_of_x(a, (int64_t)q * a->c.pps_num, 0);
    if (s >= 0)
        a->novideo[(uint64_t)s % NOVIDEO_RING] = (uint64_t)s + 1;
}

/* A field taken as unlocked (d = 1), or given back by a relock (d = -1): its slot, by the middle
 * of its active part (x). Slots already emitted are not changed. */
static void mark_unlocked(marvin_acap_t *a, int64_t midx, int d)
{
    if (a->c.on_every) {
        if (a->lead)
            return;
        a->st.fields_unlocked += d > 0 ? 1 : (uint64_t)-1;
        if (a->cad_last.mid == midx)
            a->cad_last.marked = d > 0;
        for (unsigned i = 0; i < a->cad_n; i++)
            if (a->cad[i].mid == midx)
                a->cad[i].marked = d > 0;
        if (a->c.on_mark)
            a->c.on_mark(a->c.user, d > 0 ? MARVIN_ACAP_MARK_UNLOCKED : MARVIN_ACAP_MARK_RELOCKED,
                         floordiv(midx, a->c.pps_num));
        return;
    }
    int64_t s = slot_of_x(a, midx, 0);
    if (s < 0 || a->lead || (uint64_t)s < a->next_slot)
        return;
    unsigned i = (unsigned)((uint64_t)s % NOVIDEO_RING);
    if (a->unl_slot[i] != (uint64_t)s + 1) {
        if (d < 0)
            return;
        a->unl_slot[i] = (uint64_t)s + 1;
        a->unl_cnt[i] = 0;
    }
    if (d > 0) {
        a->unl_cnt[i]++;
        a->st.fields_unlocked++;
    } else if (a->unl_cnt[i]) {
        a->unl_cnt[i]--;
        a->st.fields_unlocked--;
    }
}

/* where mark_unlocked looks for the field whose first active line is at x */
static int64_t field_mid(const marvin_acap_t *a, int64_t x)
{
    return x + (int64_t)(a->c.field_lines[0] / 2) * a->c.pairs_per_line * a->c.pps_den;
}

/* One V period (per lines) ended: the field that began at its start (x = its first active line)
 * is classified; the lock state follows (marvin_acap.h, "Fields and vertical sync"). */
static void lock_period(marvin_acap_t *a, uint64_t per, int64_t x)
{
    marvin_acap_stats_t *s = &a->st;
    const marvin_acap_config_t *c = &a->c;
    s->vperiods++;
    if (!c->lock_max)
        return;
    if (a->fw_on && !a->fw_lost) {   /* the fields do not depend on the chip's V: not unlocked */
        s->vperiods_bad += per < c->lock_min || per > c->lock_max;
        a->bad_run = a->good_run = 0;
        s->unlocked = 0;
        return;
    }
    int64_t mid = field_mid(a, x);
    if (per < c->lock_min || per > c->lock_max) {
        s->vperiods_bad++;
        a->good_run = 0;
        if (s->unlocked) {
            mark_unlocked(a, mid, 1);
            return;
        }
        a->bad_mid[a->bad_run % 8] = mid;
        a->bad_run++;
        if (a->bad_run >= c->unlock_n) {
            s->unlocked = 1;
            s->unlocks++;
            for (unsigned k = a->bad_run - c->unlock_n; k < a->bad_run; k++)
                mark_unlocked(a, a->bad_mid[k % 8], 1);
            a->bad_run = 0;
        }
        return;
    }
    a->bad_run = 0;
    if (!s->unlocked)
        return;
    /* in range while unlocked: unlocked until relock_n of them in a row, then given back */
    a->good_mid[a->good_run] = mid;
    a->good_run++;
    mark_unlocked(a, mid, 1);
    if (a->good_run >= c->relock_n) {
        for (unsigned k = 0; k < a->good_run; k++)
            mark_unlocked(a, a->good_mid[k], -1);
        a->good_run = 0;
        s->unlocked = 0;
    }
}

/* A field start of the decoder waits for the end of its V blanking (its first active line): it
 * begins there, with that line as its first row if it is within 3 lines of where the geometry has
 * it (else the geometry's). Its parity: the alternation (the field before's other one), not its F,
 * while locked: the SAA7113's F is unreliable on a VCR (datasheet 14.4; on the bad tape of
 * 2026-12-19, after fields with F stuck, F came inverted for a few fields: by the frame counter on
 * the picture the alternation was right, F was not). PAR_FOLLOW field starts in a row whose F
 * disagrees: F is followed (the source's field order changed); likewise at once while unlocked
 * (a new recording), after a dead field (sync loss, CLK, too long without a start) or for the
 * first field. */
#define PAR_FOLLOW 4
static void begin_pending(marvin_acap_t *a, int vend)
{
    const marvin_acap_config_t *c = &a->c;
    unsigned F = a->pend_F;
    if (a->fw_on) {   /* fields begin by their own timing */
        a->pend_fs = 0;
        return;
    }
    if (a->have_field && !a->fld_dead && !a->st.unlocked && F != (a->cur_F ^ 1) && ++a->par_miss < PAR_FOLLOW) {
        a->st.parity_alt++;
        F = a->cur_F ^ 1;
    } else {
        a->par_miss = 0;
    }
    uint64_t row0 = a->pend_l0 + c->field_first[F];
    uint64_t seen = a->aln + c->v_skip[F];   /* the first row by where V blanking ended */
    if (vend && seen + 3 >= row0 && seen <= row0 + 3)
        row0 = seen;
    a->pend_fs = 0;
    field_begin(a, F, a->pend_fc, a->pend_x, a->pend_exact, a->pend_l0, row0);
}

void marvin_acap_move_rows(const marvin_acap_config_t *c, uint8_t *pix, uint8_t *rows, unsigned F, int lines,
                           uint8_t missing)
{
    int n = (int)c->field_lines[F & 1], first = (F & 1) == c->top_f ? 0 : 1;
    int up = lines < 0;
    for (int j = 0; j < n; j++) {
        int i = up ? j : n - 1 - j, from = i - lines;   /* never over a line still to be moved */
        size_t r = (size_t)(2 * i + first), s = (size_t)(2 * from + first);
        if (from < 0 || from >= n) {
            rows[r] = missing;
            continue;
        }
        rows[r] = rows[s];
        if (rows[r] != missing)
            memcpy(pix + r * c->line_len, pix + s * c->line_len, c->line_len);
    }
}

/* ------------------------------------------------------------------ the source's cadence */

static void cad_reset(marvin_acap_t *a)
{
    a->cad_st = CAD_NONE;
    a->cad_per = 0;
    a->cad_n = 0;
    memset(&a->cad_last, 0, sizeof(a->cad_last));
    a->fw_on = 0;
    a->fw_n = 0;
}

/* the V period of a field of parity p (PAL 313 / 312, NTSC 263 / 262) */
static unsigned cad_period(const marvin_acap_t *a, unsigned p)
{
    const marvin_acap_config_t *c = &a->c;
    return c->field_total[p] + c->v_skip[p] - c->field_first[p] + c->field_first[p ^ 1] - c->v_skip[p ^ 1];
}

static void cad_move(marvin_acap_t *a, const cadf_t *f)
{
    const marvin_acap_config_t *c = &a->c;
    int64_t dx = -(int64_t)f->lines * c->pairs_per_line * c->pps_den;
    a->st.fields_moved++;
    if (!a->fr_open || a->fr_fid[f->F] != f->id) {
        c->on_move(c->user, f->id, f->F, f->lines, floordiv(dx + c->pps_num / 2, c->pps_num));
        return;
    }
    /* still being assembled */
    marvin_acap_move_rows(c, a->asmb.pix, a->asmb.rows, f->F, f->lines, MARVIN_ACAP_ROW_MISSING);
    a->fr_filled = a->fr_flagged = 0;
    for (unsigned r = 0; r < a->h; r++) {
        a->fr_filled += a->asmb.rows[r] != MARVIN_ACAP_ROW_MISSING;
        a->fr_flagged += a->asmb.rows[r] == MARVIN_ACAP_ROW_FLAGGED;
    }
    if (f->id == a->fid)
        a->row0 = (uint64_t)((int64_t)a->row0 - f->lines);
    if (f->F == c->first_f)
        a->fr_posx += dx;
}

/* V came back to the cadence, off lines from it: the fields since it left are where the cadence has them. */
static void cad_back(marvin_acap_t *a, int64_t off)
{
    /* the two that brought it back: already there, or the source's interlace changed by a line */
    unsigned n = off ? a->cad_n - 2 : a->cad_n;
    for (unsigned i = 1; i < n; i++)
        if (a->cad[i].id && a->cad[i].lines)
            cad_move(a, &a->cad[i]);
    for (unsigned i = 0; i < a->cad_n; i++)
        if (a->cad[i].marked)
            mark_unlocked(a, a->cad[i].mid, -1);
    a->st.unlocked = 0;
    a->bad_run = a->good_run = 0;
}

/* V blanking ended at host line aln (x qx), `per` lines after the time before; the field that begins there, if
 * any, has begun. */
static void cadence(marvin_acap_t *a, uint64_t per, int64_t qx)
{
    const marvin_acap_config_t *c = &a->c;
    unsigned v[2] = { cad_period(a, 0), cad_period(a, 1) };
    if (!c->on_every || !c->on_move || a->lead || v[0] == v[1])
        return;
    cadf_t f;
    memset(&f, 0, sizeof(f));
    f.mid = field_mid(a, qx);
    if (a->have_field && !a->fld_dead && a->fid != a->cad_last.id) {
        f.id = a->fid;
        f.F = a->cur_F;
    }
    /* two periods of a steady source say which field this is */
    int steady = -1;
    if (per == v[0] && a->cad_per == v[1])
        steady = 1;
    else if (per == v[1] && a->cad_per == v[0])
        steady = 0;
    a->cad_per = per;

    if (a->cad_st != CAD_NONE) {
        uint64_t q = a->cad_q + v[a->cad_p];
        unsigned p = a->cad_p ^ 1;
        while ((int64_t)(a->aln - q) > (int64_t)v[0] / 2) {   /* a V blanking that did not come */
            q += v[p];
            p ^= 1;
        }
        int64_t off = (int64_t)(a->aln - q);
        int near_ = off >= -1 && off <= 1;
        if (off < -(int64_t)v[0] / 2) {
            /* one too many: the cadence waits for the next */
        } else {
            if (a->cad_st == CAD_ON && !near_) {
                a->cad_st = CAD_OFF;
                a->cad[0] = a->cad_last;
                a->cad_n = 1;
                a->cad_ok = a->cad_new = 0;
            }
            a->cad_q = q;
            a->cad_p = p;
            if (a->cad_st == CAD_OFF) {
                int64_t k = (int64_t)a->row0 - (int64_t)(q + c->v_skip[f.F]);
                f.lines = (int)k;
                if (k <= -(int64_t)c->field_lines[f.F] / 2 || k >= (int64_t)c->field_lines[f.F] / 2)
                    f.id = 0;
                a->cad[a->cad_n++] = f;
                a->cad_ok = near_ ? a->cad_ok + 1 : 0;
                a->cad_new = steady >= 0 ? a->cad_new + 1 : 0;
                if (a->cad_ok >= 2) {
                    cad_back(a, off);
                    a->cad_st = CAD_ON;
                    a->cad_n = 0;
                } else if (a->cad_new >= CAD_NEW || a->cad_n == CAD_MAX) {
                    a->cad_st = CAD_NONE;
                    a->cad_n = 0;
                }
            }
            if (a->cad_st == CAD_ON)
                a->cad_q = a->aln;
        }
    }
    if (steady >= 0 && a->cad_st != CAD_OFF) {
        a->cad_st = CAD_ON;
        a->cad_q = a->aln;
        a->cad_p = (unsigned)steady;
    }
    a->cad_last.mid = f.mid;
    a->cad_last.marked = 0;
    if (f.id || a->fid != a->cad_last.id)
        a->cad_last.id = a->fid;
    a->cad_last.F = a->cur_F;
}

/* ------------------------------------------------------------------ own field timing */

/* the lattice of a steady source: host line where V blanking ends k fields after (before, k < 0) the one at
 * line q of a field of parity p */
static int64_t fw_line(const marvin_acap_t *a, int64_t q, unsigned p, int k)
{
    int64_t v0 = cad_period(a, p), v1 = cad_period(a, p ^ 1);
    int odd = k & 1;
    int64_t pairs = (k - odd) / 2;
    return q + pairs * (v0 + v1) + (odd ? v0 : 0);
}

/* Off: does the decoder's V jitter around a steady timing? The last FW_RING ends of V nearly all near one, but
 * several of those not on it. Then the fields begin by it from now on. */
static void fw_try(marvin_acap_t *a)
{
    const marvin_acap_config_t *c = &a->c;
    unsigned last = (a->fw_n - 1) % FW_RING;
    if (a->fw_n < FW_RING || !a->have_field || a->fld_dead || a->cad_st == CAD_OFF)
        return;
    int64_t now = (int64_t)a->fw_v[last], two = (int64_t)cad_period(a, 0) + cad_period(a, 1);
    unsigned p = a->cur_F, f_ok = 0, best = 0, near_ = 0;
    int64_t bq = now;
    for (int d = -FW_NEAR; d <= FW_NEAR; d++) {
        unsigned on = 0, nr = 0, fo = 0;
        for (unsigned i = 0; i < FW_RING; i++) {
            int64_t v = (int64_t)a->fw_v[i];
            int k = -(int)((2 * (now - v) + two / 2) / two);   /* fields before the last */
            int64_t off = v - fw_line(a, now + d, p, k);
            on += off == 0;
            nr += off >= -FW_NEAR && off <= FW_NEAR;
            fo += a->fw_f[i] == (p ^ (unsigned)(k & 1));
        }
        if (on > best) {   /* a tie: the earlier (a damaged vertical sync is seen late) */
            best = on;
            near_ = nr;
            f_ok = fo;
            bq = now + d;
        }
    }
    if (near_ < FW_RING - 6 || near_ - best < 6 || f_ok < FW_RING * 5 / 8)
        return;
    a->fw_on = 1;
    a->fw_p = p;
    a->fw_q = (uint64_t)bq;
    a->fw_seen = a->fw_near = a->fw_alt_n = a->fw_exact = a->fw_lost = a->fw_run = 0;
    a->fw_side = 0;
    a->row0 = a->fw_q + c->v_skip[p];
    a->cad_st = CAD_NONE;
    a->cad_n = 0;
    a->cad_per = 0;
}

/* V blanking ended (the field that begins there, if any, has begun) */
static void fw_vend(marvin_acap_t *a, unsigned F)
{
    if (!a->c.on_every || !a->c.on_move || a->lead)
        return;
    if (!a->fw_on) {
        a->fw_v[a->fw_n % FW_RING] = a->aln;
        a->fw_f[a->fw_n % FW_RING] = (uint8_t)F;
        a->fw_n++;
        if (a->fw_n >= 2 * FW_RING)
            a->fw_n -= FW_RING;
        fw_try(a);
        return;
    }
    int64_t off = (int64_t)(a->aln - a->fw_q), v = cad_period(a, a->fw_p);
    if (off > v / 2)
        off -= v;
    int near_ = off >= -FW_NEAR && off <= FW_NEAR;
    a->fw_seen++;
    a->fw_near += (unsigned)near_;
    a->fw_run = near_ ? a->fw_run + 1 : 0;
    if (a->fw_run >= 8)
        a->fw_lost = 0;
    a->fw_exact = off == 0 ? a->fw_exact + 1 : 0;
    if (near_) {
        a->fw_alt_n = 0;
        a->fw_side = off == 0 ? 0 : off > 0 ? (a->fw_side > 0 ? a->fw_side + 1 : 1)
                                            : (a->fw_side < 0 ? a->fw_side - 1 : -1);
        if (a->fw_side >= 25 || a->fw_side <= -25) {
            /* never on it any more: the source's timing is a line later / earlier */
            a->fw_q += a->fw_side > 0 ? 1 : (uint64_t)-1;
            a->fw_side = 0;
        }
    } else {
        /* A steady timing elsewhere: another recording. In noise the decoder finds one too, but for
         * a dozen fields or so at a time (14 measured). */
        int64_t per = (int64_t)(a->aln - a->fw_alt), lo = cad_period(a, 0), hi = cad_period(a, 1);
        if (lo > hi) {
            int64_t t = lo;
            lo = hi;
            hi = t;
        }
        a->fw_alt_n = a->fw_alt_n && per >= lo - 1 && per <= hi + 1 ? a->fw_alt_n + 1 : 1;
        a->fw_alt = a->aln;
    }
    if (a->fw_seen >= FW_LOST) {
        a->fw_lost = a->fw_near < FW_HITS ? a->fw_lost + 1 : 0;
        a->fw_seen = a->fw_near = 0;
    }
    if (a->fw_lost >= FW_HOLD || a->fw_alt_n >= FW_ALT || a->fw_exact >= FW_STEADY) {
        a->fw_on = 0;   /* by V again */
        a->fw_n = 0;
    }
}

/* The next field by the own timing, a few lines before its V blanking ends */
static void fw_field(marvin_acap_t *a, int64_t qx)
{
    const marvin_acap_config_t *c = &a->c;
    int64_t lx = (int64_t)c->pairs_per_line * c->pps_den;
    for (;;) {
        uint64_t q = a->fw_q + cad_period(a, a->fw_p);
        if (a->aln + 3 < q)
            return;
        a->fw_q = q;
        a->fw_p ^= 1;
        uint64_t row0 = q + c->v_skip[a->fw_p], l0 = row0 - c->field_first[a->fw_p];
        a->st.fields_timed++;
        field_begin(a, a->fw_p, a->cur_fc + 1, qx - ((int64_t)a->aln - (int64_t)l0) * lx, 1, l0, row0);
    }
}

/* The end of V blanking (the first V = 0 line after V = 1) at host line aln, sample x qx: the V
 * period since the last one; a pending field start begins here, or a field the decoder did not
 * start (F stuck) does. */
static void vblank_end(marvin_acap_t *a, unsigned hwF, int64_t qx)
{
    marvin_acap_stats_t *s = &a->st;
    const marvin_acap_config_t *c = &a->c;
    uint64_t per = a->have_vs ? a->aln - a->vs_aln : 0;
    if (a->have_vs)
        lock_period(a, per, a->vs_x);
    if (a->pend_fs) {
        begin_pending(a, 1);
    } else if (!a->fw_on && a->have_vs && !a->fs_since_vs && a->have_field && c->vcut && per >= c->vcut_min &&
               per <= c->vcut_max) {
        unsigned F = a->cur_F ^ 1;
        s->fields_vcut++;
        uint64_t row0 = a->aln + c->v_skip[F];
        int64_t startx = qx - (int64_t)(c->field_first[F] - c->v_skip[F]) * c->pairs_per_line * c->pps_den;
        field_begin(a, F, a->cur_fc + 1, startx, 0, row0 - c->field_first[F], row0);
    }
    if (!a->fw_on)
        cadence(a, per, qx);
    fw_vend(a, hwF);
    a->have_vs = 1;
    a->vs_aln = a->aln;
    a->vs_x = qx;
    a->fs_since_vs = 0;
}

/* A field start from the decoder at line li of record aln: given (FSTART: it begins at the end of
 * its V blanking) or inferred (its start record lost: it begins now). */
static void hw_field(marvin_acap_t *a, unsigned F, unsigned fc5, unsigned li, uint32_t fc, int64_t qx, int exact,
                     int inferred)
{
    const marvin_acap_config_t *c = &a->c;
    a->have_hw = 1;
    a->hw_F = F;
    a->hw_fc5 = fc5;
    a->cur_li = li;
    a->hw_sat = li >= 0x7fe;
    a->hw_base = a->aln - li;
    a->fs_since_vs = 1;
    a->fld_l0 = a->hw_base;   /* a field start: not a dead field */
    a->dead_long = 0;
    a->pend_fs = 1;
    a->pend_F = F;
    a->pend_fc = fc;
    a->pend_x = qx - (int64_t)li * c->pairs_per_line * c->pps_den;
    a->pend_exact = exact;
    a->pend_l0 = a->hw_base;
    if (inferred)
        begin_pending(a, 0);
}

/* A line of mostly zeros: what the SAA7113 sends as video on the lines of its vertical interval that its
 * data slicer has (a few header and data bytes, the rest 0), when its field timing is off. BT.656
 * video has no 0. */
static int line_is_filler(const uint8_t *video, unsigned len)
{
    unsigned n = 0;
    for (unsigned i = 0; i < len; i++)
        n += video[i] == 0;
    return n >= len / 2;
}

/* A BT.656 record (validated), q = sample position of its first sample; video: its line_len bytes, NULL =
 * none (badcode: it had some, but they could not be decoded). */
static void on_line(marvin_acap_t *a, const uint8_t *p, const uint8_t *video, int badcode, uint64_t q)
{
    marvin_acap_stats_t *s = &a->st;
    const marvin_acap_config_t *c = &a->c;
    unsigned b0 = p[0];
    unsigned F = b0 & 1;
    unsigned V = (b0 & MARVIN_ACAP_H_V) != 0;
    unsigned w = rd16(p + 1);
    unsigned li = w & 0x7ff, fc5 = w >> 11;
    unsigned flags = p[6];
    if (video && !flags && line_is_filler(video, c->line_len))
        video = NULL;
    int payload = video != NULL;
    int64_t qx = (int64_t)q * c->pps_num;
    int64_t lx = (int64_t)c->pairs_per_line * c->pps_den;   /* one line in x */
    uint64_t prev_aln = a->aln;
    int64_t prev_qx = a->last_qx;
    int had_line = a->had_line;
    a->aln++;
    a->last_qx = qx;
    a->had_line = 1;

    if (b0 & MARVIN_ACAP_H_RESYNC)
        s->resyncs++;
    if (flags & MARVIN_ACAP_LINE_CLK) {
        /* the LLC side restarted (PLL1 lock lost, HDL rev 4): a new time base; the field being built
         * is cut like at a sync loss, its lines are not placed until the next field start */
        frame_close(a);
        a->fld_dead = 1;
        a->dead_long = 0;
        a->have_vs = 0;
        cad_reset(a);
        a->pend_fs = 0;
    }
    if (b0 & MARVIN_ACAP_H_SYNTH) {
        s->synth++;
        mark_novideo(a, q);
        frame_close(a);
        a->fld_dead = 1;
        a->dead_long = 0;
        /* no V period across a sync loss */
        a->in_v = 0;
        a->have_vs = 0;
        cad_reset(a);
        a->pend_fs = 0;
        if (a->have_hw && li != 0x7ff && F == a->hw_F && fc5 == a->hw_fc5)
            a->cur_li = li;
        return;
    }
    /* the line number: the FPGA's, or counted on once it saturated in this field */
    int sat = li == 0x7ff && a->have_hw && a->hw_sat;
    if (li == 0x7ff && !sat) {
        if (payload)
            s->lines_unplaced++;
        else if (b0 & MARVIN_ACAP_H_VDROP)
            s->lines_vdrop++;
        else if (!badcode)
            s->stubs++;
        a->in_v = 0;   /* no line count to measure a V period with */
        a->have_vs = 0;
        cad_reset(a);
        return;
    }
    if (sat) {
        a->cur_li++;
    } else if (b0 & MARVIN_ACAP_H_FSTART) {
        s->field_starts++;
        uint32_t fc = fc5;
        if (a->have_hw) {
            unsigned d = (fc5 - a->hw_fc5) & 31;
            if (d == 0)
                d = 32;
            if (((d & 1) ^ a->hw_F) != F)
                s->field_parity++;
            fc = (a->pend_fs ? a->pend_fc : a->cur_fc) + d;
        }
        hw_field(a, F, fc5, li, fc, qx, li == 0, 0);
    } else if (!a->have_hw || F != a->hw_F || fc5 != a->hw_fc5) {
        /* the field start record is missing: infer the field from the counter bits */
        uint32_t fc = fc5;
        if (a->have_hw) {
            unsigned d = (fc5 - a->hw_fc5) & 31;
            if (d == 0 || (((d & 1) ^ a->hw_F) != F)) {
                if (payload)
                    s->lines_unplaced++;
                return;
            }
            fc = (a->pend_fs ? a->pend_fc : a->cur_fc) + d;
        }
        /* records were lost before it: the host line count goes on by the time that passed */
        if (had_line && qx > prev_qx) {
            uint64_t n = (uint64_t)((qx - prev_qx + lx / 2) / lx);
            if (n > 1)
                a->aln = prev_aln + n;
        }
        s->fields_inferred++;
        s->records_missing += li;
        hw_field(a, F, fc5, li, fc, qx, 0, 1);
    } else {
        if (li > a->cur_li + 1)
            s->records_missing += li - a->cur_li - 1;
        if (li > a->cur_li && a->hw_base + li > prev_aln)
            a->aln = a->hw_base + li;   /* lost records: the line number says how many */
        a->cur_li = li;
        if (li >= 0x7fe)
            a->hw_sat = 1;
    }

    if (a->fw_on)
        fw_field(a, qx);
    /* V blanking: its end is where a field begins (the decoder's, or one it did not start) */
    if (V) {
        a->in_v = 1;
    } else if (a->in_v) {
        a->in_v = 0;
        vblank_end(a, F, qx);
    } else if (a->pend_fs) {
        begin_pending(a, 0);   /* a field start on an active line: no V blanking to wait for */
    }
    /* a field that runs on with no start: dead, its slots no video, until a start or a valid cut */
    if (a->have_field && !a->fld_dead && c->dead_lines && a->aln - a->fld_l0 >= c->dead_lines) {
        frame_close(a);
        a->fld_dead = 1;
        a->dead_long = 1;
        s->fields_dead++;
    }
    if (a->dead_long)
        mark_novideo(a, q);

    if (!payload) {
        if (b0 & MARVIN_ACAP_H_VDROP)
            s->lines_vdrop++;
        else if (!badcode)
            s->stubs++;
        return;
    }
    if (flags) {
        s->lines_flagged++;
        for (int b = 0; b < 8; b++)
            if (flags & (1u << b))
                s->line_flag[b]++;
    } else {
        s->lines_ok++;
    }
    /* LONG only: the line was longer than line_len and is truncated, its picture part is whole */
    if (flags == MARVIN_ACAP_LINE_LONG && c->long_ok) {
        s->lines_truncated++;
        flags = 0;
    }
    if (a->fld_dead) {
        if (a->dead_long)
            s->lines_dead++;
        else
            s->lines_late++;
        return;
    }
    /* rows by the host's line count from the field's first active row */
    unsigned Fh = a->cur_F;
    if (a->aln < a->row0 || a->aln - a->row0 >= c->field_lines[Fh]) {
        s->lines_outside++;
        return;
    }
    if (!a->fr_open) {
        s->lines_late++;
        return;
    }
    unsigned i = (unsigned)(a->aln - a->row0);
    unsigned row = Fh == c->top_f ? 2 * i : 2 * i + 1;
    if (a->asmb.rows[row] != MARVIN_ACAP_ROW_MISSING) {
        s->lines_duplicate++;
        return;
    }
    memcpy(a->asmb.pix + (size_t)row * c->line_len, video, c->line_len);
    a->asmb.rows[row] = flags ? MARVIN_ACAP_ROW_FLAGGED : MARVIN_ACAP_ROW_GOOD;
    a->fr_filled++;
    if (flags)
        a->fr_flagged++;
    if (a->fr_filled == a->h)
        frame_close(a);   /* complete: no need to wait for the next field */
}

/* ------------------------------------------------------------------ coded raw records */

static void wr16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static int lane_hdr(const marvin_acap_code_cfg_t *c, unsigned lane, unsigned n, marvin_codec_hdr *h)
{
    unsigned pred = lane ? c->pred1 : c->pred0;
    int is2d = marvin_codec_pred_is_2d(pred);
    if (c->block_code == MARVIN_CODEC_BLOCK_RAWLINE)
        is2d = 0;
    else if (is2d < 0)
        return MARVIN_CODEC_EHDR;
    h->version = MARVIN_CODEC_VERSION;
    h->pred = pred;
    h->flags = (c->flags & ~MARVIN_CODEC_F_REF) | (is2d ? MARVIN_CODEC_F_REF : 0);
    h->block_code = c->block_code;
    h->n = n;
    h->near_ = 0;
    return marvin_codec_check_hdr(h);
}

int marvin_acap_code_raw(const marvin_acap_code_cfg_t *c, const uint8_t *raw, unsigned plen,
                         const uint8_t *prev0, uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (!c || !raw || !out || !out_len)
        return MARVIN_CODEC_EINVAL;
    *out_len = 0;
    unsigned two = c->pred1 != MARVIN_ACAP_LANE_NONE;
    unsigned n = two ? plen / 2 : plen;
    if (n == 0 || n > MARVIN_CODEC_MAX_N || (two && (plen & 1)) || c->block_code >= MARVIN_CODEC_BLOCK_RAWLINE ||
        (c->flags & 0xe4u) || c->swap > 1)
        return MARVIN_CODEC_EINVAL;
    if (out_cap < MARVIN_ACAP_LANESET_HDR)
        return MARVIN_CODEC_ENOSPC;
    uint8_t lane[2][MARVIN_CODEC_MAX_N];
    marvin_codec_cfg cc[2];
    for (unsigned l = 0; l <= two; l++) {
        marvin_codec_hdr h;
        if (lane_hdr(c, l, n, &h) != MARVIN_CODEC_OK)
            return MARVIN_CODEC_EINVAL;
        for (unsigned i = 0; i < n; i++)
            lane[l][i] = two ? raw[2 * i + (l ^ c->swap)] : raw[i];
        cc[l].pred = (uint8_t)h.pred;
        cc[l].flags = (uint8_t)(h.flags | (c->force_raw ? MARVIN_CODEC_ENC_FORCE_RAW : 0));
        cc[l].block_code = (uint8_t)h.block_code;
    }
    const uint8_t *x[2] = {lane[0], lane[1]}, *pv[2] = {prev0, NULL};
    size_t len;
    int rc = marvin_codec_encode_ilv(cc, two + 1, x, n, pv, out + MARVIN_ACAP_LANESET_HDR,
                                     out_cap - MARVIN_ACAP_LANESET_HDR, &len);
    if (rc != MARVIN_CODEC_OK)
        return rc;
    out[0] = (uint8_t)((c->pred0 & 15u) | (two ? c->pred1 & 15u : MARVIN_ACAP_LANE_NONE) << 4);
    out[1] = (uint8_t)(c->block_code << 5 | (c->flags & 0x1au));
    wr16(out + 2, n | c->swap << 12 | MARVIN_ACAP_LANESET_VERSION << 13);
    *out_len = MARVIN_ACAP_LANESET_HDR + len;
    return MARVIN_CODEC_OK;
}

int marvin_acap_laneset_peek(const uint8_t *in, unsigned len, marvin_acap_code_cfg_t *c, unsigned *n,
                             unsigned *raw_len)
{
    if (!in || !c || !n || !raw_len)
        return MARVIN_CODEC_EINVAL;
    if (len < MARVIN_ACAP_LANESET_HDR)
        return MARVIN_CODEC_ETRUNC;
    unsigned w2 = rd16(in + 2);
    memset(c, 0, sizeof(*c));
    c->pred0 = in[0] & 15u;
    c->pred1 = in[0] >> 4;
    c->block_code = in[1] >> 5;
    c->flags = in[1] & 0x1fu;
    c->swap = (w2 >> 12) & 1u;
    *n = w2 & 0xfffu;
    unsigned two = c->pred1 != MARVIN_ACAP_LANE_NONE;
    *raw_len = two ? 2 * *n : *n;
    if ((w2 >> 13) != MARVIN_ACAP_LANESET_VERSION || (c->flags & (MARVIN_CODEC_F_REF | MARVIN_CODEC_F_RUN)) || *n == 0 ||
        c->block_code == MARVIN_CODEC_BLOCK_RAWLINE || (!two && c->swap))
        return MARVIN_CODEC_EHDR;
    marvin_codec_hdr h;
    if (lane_hdr(c, 0, *n, &h) != MARVIN_CODEC_OK || (two && lane_hdr(c, 1, *n, &h) != MARVIN_CODEC_OK))
        return MARVIN_CODEC_EHDR;
    return MARVIN_CODEC_OK;
}

int marvin_acap_decode_raw(const uint8_t *in, unsigned len, const uint8_t *prev0, unsigned prev_n,
                           uint8_t *raw, unsigned raw_cap, unsigned *raw_len)
{
    marvin_acap_code_cfg_t c;
    unsigned n, rl;
    if (!raw || !raw_len)
        return MARVIN_CODEC_EINVAL;
    *raw_len = 0;
    int rc = marvin_acap_laneset_peek(in, len, &c, &n, &rl);
    if (rc != MARVIN_CODEC_OK)
        return rc;
    if (raw_cap < rl)
        return MARVIN_CODEC_ENOSPC;
    unsigned two = c.pred1 != MARVIN_ACAP_LANE_NONE;
    marvin_codec_hdr h[2];
    lane_hdr(&c, 0, n, &h[0]);
    if (two)
        lane_hdr(&c, 1, n, &h[1]);
    uint8_t lane[2][MARVIN_CODEC_MAX_N];
    uint8_t *o[2] = {lane[0], lane[1]};
    const uint8_t *pv[2] = {prev0, NULL};
    unsigned pn[2] = {prev_n, 0}, got[2];
    size_t used;
    rc = marvin_codec_decode_ilv(h, two + 1, in + MARVIN_ACAP_LANESET_HDR, len - MARVIN_ACAP_LANESET_HDR, pv, pn, o,
                                 MARVIN_CODEC_MAX_N, got, &used);
    if (rc == MARVIN_CODEC_OK && used != len - MARVIN_ACAP_LANESET_HDR)
        rc = MARVIN_CODEC_ECORRUPT;  /* bytes left over */
    for (unsigned l = 0; l <= two; l++)
        for (unsigned i = 0; i < n; i++) {
            if (two)
                raw[2 * i + (l ^ c.swap)] = lane[l][i];
            else
                raw[i] = lane[l][i];
        }
    *raw_len = rl;
    return rc;
}

/* lane-0 history: the samples of record rec (n per record, positions rec * n ...) if decoded */
static void yh_put(marvin_acap_t *a, uint64_t rec, const uint8_t *y, unsigned n, int valid)
{
    unsigned slot = (unsigned)(rec % YH_RECS);
    a->yh_rec[slot] = valid ? rec + 1 : 0;
    a->yh_n[slot] = n;
    if (valid)
        for (unsigned i = 0; i < n; i++)
            a->yh[(rec * n + i) % YH_SIZE] = y[i];
}

/* the n samples `lag` positions before record rec, if every record they are in was decoded */
static const uint8_t *yh_get(marvin_acap_t *a, uint64_t rec, unsigned lag, unsigned n)
{
    uint64_t pos = rec * n;
    if (n == 0 || lag > pos || lag < n || lag + n > YH_SIZE || lag / n >= YH_RECS - 1)
        return NULL;
    uint64_t s = pos - lag;
    for (uint64_t r = s / n; r <= (s + n - 1) / n; r++) {
        unsigned slot = (unsigned)(r % YH_RECS);
        if (a->yh_rec[slot] != r + 1 || a->yh_n[slot] != n)
            return NULL;
    }
    for (unsigned i = 0; i < n; i++)
        a->refbuf[i] = a->yh[(s + i) % YH_SIZE];
    return a->refbuf;
}

/* Y / C phase: one two-byte raw record in VPO order (n pairs) */
static void phase_feed(marvin_acap_t *a, const uint8_t *d, unsigned n)
{
    unsigned thr = a->c.phase_thr, need = a->c.phase_n ? a->c.phase_n : 1;
    unsigned line = a->c.pairs_per_line ? a->c.pairs_per_line : 864;
    for (unsigned i = 0; i < n; i++) {
        a->ph_c[0] += d[2 * i] < thr;
        a->ph_c[1] += d[2 * i + 1] < thr;
    }
    a->ph_pairs += n;
    if (a->ph_pairs < line)
        return;
    int ev = -1;
    if (a->ph_c[0] >= 16 && a->ph_c[1] < 4)
        ev = 0;
    else if (a->ph_c[1] >= 16 && a->ph_c[0] < 4)
        ev = 1;
    a->ph_pairs = 0;
    a->ph_c[0] = a->ph_c[1] = 0;
    if (ev >= 0 && a->phase >= 0 && ev != a->phase)
        a->phase = -1; /* contradicted: unknown at once (raw order) until phase_n lines agree */
    if (ev == a->ph_cand) {
        if (a->ph_run < need)
            a->ph_run++;
    } else {
        a->ph_cand = ev;
        a->ph_run = 1;
    }
    if (a->ph_run == need && a->phase != ev) {
        if (ev >= 0)
            a->st.raw_phase_changes++;
        a->phase = ev;
    }
}

int marvin_acap_raw_phase(const marvin_acap_t *a)
{
    return a ? a->phase : -1;
}

unsigned marvin_acap_coder_reg(unsigned level, int ntsc, int phase)
{
    return (level & 3u) | (ntsc ? 4u : 0u) | (phase == 1 ? 8u : 0u);
}

unsigned marvin_acap_coder_lanes(int svideo, unsigned r3d)
{
    if (svideo)
        return 2;
    return (r3d & MARVIN_ACAP_3D_CODER_ONE_LANE) ? 1u : 0u;
}

/* A raw record (validated). One without a payload (VDROP: cut, the FIFO was full; or video off) takes its
 * place in the record count; its bytes are missing like a lost record's, and it is no 2-D reference. */
static void on_raw(marvin_acap_t *a, const uint8_t *p, unsigned plen)
{
    marvin_acap_stats_t *s = &a->st;
    unsigned ctr = rd16(p + 1);
    unsigned d = (ctr - (unsigned)s->raw_next) & 0xffff;
    if (d) {
        s->raw_gaps++;
        s->raw_lost += d;
    }
    uint64_t rec = s->raw_next + d;
    s->raw_next = rec + 1;
    s->raw_records++;
    unsigned flags = p[0] | (unsigned)p[6] << 8;
    const uint8_t *data = p + MARVIN_ACAP_HEADER;
    if (!(p[0] & MARVIN_ACAP_H_PAYLOAD)) {
        if (p[0] & MARVIN_ACAP_H_VDROP)
            s->raw_vdrop++;
        else
            s->raw_empty++;
        return;
    }
    if (p[6]) {
        s->raw_flagged++;
        for (int b = 0; b < 8; b++)
            if (p[6] & (1u << b))
                s->raw_line_flag[b]++;
    }
    if (p[0] & MARVIN_ACAP_H_CODED) {
        marvin_acap_code_cfg_t c;
        unsigned n, rl;
        s->raw_coded++;
        s->raw_coded_bytes += plen;
        flags |= MARVIN_ACAP_RAW_CODED;
        marvin_acap_laneset_peek(data, plen, &c, &n, &rl);  /* checked by the caller */
        const uint8_t *ref = NULL;
        int is2d = c.block_code != MARVIN_CODEC_BLOCK_RAWLINE && marvin_codec_pred_is_2d(c.pred0) == 1;
        if (is2d) {
            s->raw_coded_2d++;
            ref = yh_get(a, rec, a->c.pairs_per_line, n);
        }
        unsigned got;
        int rc = marvin_acap_decode_raw(data, plen, ref, ref ? n : 0, a->rawbuf, RAW_MAX, &got);
        if (rc != MARVIN_CODEC_OK) {
            flags |= MARVIN_ACAP_RAW_BADCODE;
            s->raw_badcode++;
            if (rc == MARVIN_CODEC_ENOREF)
                s->raw_noref++;
        }
        unsigned two = c.pred1 != MARVIN_ACAP_LANE_NONE;
        uint8_t y[MARVIN_CODEC_MAX_N];
        for (unsigned i = 0; i < n; i++)
            y[i] = two ? a->rawbuf[2 * i + c.swap] : a->rawbuf[i];
        yh_put(a, rec, y, n, rc == MARVIN_CODEC_OK);
        data = a->rawbuf;
        plen = rl;
        s->raw_coded_raw += rl;
    }
    s->raw_bytes += plen;
    if (a->c.raw_pairs && plen == a->c.raw_pairs) {
        flags |= MARVIN_ACAP_RAW_DECIMATED;
        s->raw_decimated++;
    } else if (!(p[0] & 1) && !(plen & 1) && !(flags & MARVIN_ACAP_RAW_BADCODE)) {
        phase_feed(a, data, plen / 2);
        if (a->phase < 0) {
            flags |= MARVIN_ACAP_RAW_PHASE_UNKNOWN;
            s->raw_phase_unknown++;
        } else if (a->phase == 1 && a->c.raw_y_first) {
            if (data != a->rawbuf) {
                memcpy(a->rawbuf, data, plen);
                data = a->rawbuf;
            }
            for (unsigned i = 0; i + 1 < plen; i += 2) {
                uint8_t t = a->rawbuf[i];
                a->rawbuf[i] = a->rawbuf[i + 1];
                a->rawbuf[i + 1] = t;
            }
            flags |= MARVIN_ACAP_RAW_SWAPPED;
        }
    }
    if (a->c.on_raw)
        a->c.on_raw(a->c.user, rec, flags, data, plen);
}

/* ------------------------------------------------------------------ audio */

static void audio_out(marvin_acap_t *a, const int16_t *pcm, unsigned n)
{
    if (!n)
        return;
    /* what goes out (fill included), for the fade-out of the next gap's fill */
    for (unsigned i = 0; i < n; i++) {
        unsigned h = (unsigned)((a->aud_out + i) % AHIST);
        a->ahist[2 * h] = pcm[2 * i];
        a->ahist[2 * h + 1] = pcm[2 * i + 1];
    }
    if (a->lead) {
        /* lead-in: held until the slot grid is known (dropped if aligned) */
        if (a->lbuf_n + n > a->lbuf_cap) {
            size_t cap = a->lbuf_cap ? a->lbuf_cap : 8192;
            while (cap < a->lbuf_n + n)
                cap *= 2;
            int16_t *b = realloc(a->lbuf, cap * 4);
            if (!b) {
                a->aud_out += n;   /* out of memory: the lead-in audio is lost (it is not delivered) */
                return;
            }
            a->lbuf = b;
            a->lbuf_cap = cap;
        }
        memcpy(a->lbuf + 2 * a->lbuf_n, pcm, (size_t)n * 4);
        a->lbuf_n += n;
        a->aud_out += n;
        return;
    }
    if (a->c.on_audio)
        a->c.on_audio(a->c.user, a->aud_out, pcm, n);
    a->aud_out += n;
    a->st.audio_samples += n;
}

static void audio_silence(marvin_acap_t *a, uint64_t d)
{
    while (d) {
        unsigned k = d < FILL_FRAMES ? (unsigned)d : FILL_FRAMES;
        audio_out(a, g_silence, k);
        d -= k;
    }
}

/* The emitted stereo frame `back` frames before the next one (1 = the last). */
static const int16_t *audio_past(const marvin_acap_t *a, unsigned back)
{
    return a->ahist + 2 * (unsigned)((a->aud_out + AHIST - back) % AHIST);
}

static int16_t clamp16(double v)
{
    long r = lrint(v);
    return (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
}

/* The raised-cosine fade-in gain of the j-th sample after a long gap (j < MARVIN_ACAP_FADE). */
static double fade_in_gain(unsigned j)
{
    return 0.5 * (1.0 - cos(ACAP_PI * (j + 1) / (MARVIN_ACAP_FADE + 1)));
}

/* Fills a gap of d samples that the 16-bit sample index showed (dropped records), d samples exactly
 * (the slot clock counts them). next: the first stereo frame after the gap (the record that showed
 * it), NULL if that record has no samples.
 *
 * Concealment, no added latency (every sample still goes out as soon as it is known):
 *   d <= MARVIN_ACAP_INTERP_MAX (2 ms) and next known: a straight line per channel from the last
 *     emitted frame to next (no step; on a stall of a few lines it is barely a dull spot);
 *   else: the fill starts with the audio before the gap mirrored at the last emitted frame
 *     (x[e + k] = x[e - k], continuous) under a raised-cosine fade-out over min(d, MARVIN_ACAP_FADE)
 *     samples, then silence; the MARVIN_ACAP_FADE received samples after the gap are faded in (raised
 *     cosine, audio_conceal_in) instead of starting at full level from silence.
 * audio_plain_fill: zeros, as before. Returns 1 if interpolated. */
static int audio_fill_gap(marvin_acap_t *a, unsigned d, const int16_t *next)
{
    if (a->c.audio_plain_fill) {
        audio_silence(a, d);
        return 0;
    }
    int16_t buf[MARVIN_ACAP_FADE * 2];
    const int16_t *last = audio_past(a, 1);
    if (next && d <= MARVIN_ACAP_INTERP_MAX) {
        /* toward next as it will go out: still under the fade-in of an earlier gap, if any */
        double gn = a->fade_in ? fade_in_gain(MARVIN_ACAP_FADE - a->fade_in) : 1.0;
        for (unsigned k = 0; k < d; k++) {
            double t = (double)(k + 1) / (d + 1);
            for (unsigned ch = 0; ch < 2; ch++)
                buf[2 * k + ch] = clamp16(last[ch] + (next[ch] * gn - last[ch]) * t);
        }
        audio_out(a, buf, d);
        return 1;
    }
    unsigned fo = d < MARVIN_ACAP_FADE ? d : MARVIN_ACAP_FADE;
    for (unsigned k = 0; k < fo; k++) {
        double g = 0.5 * (1.0 + cos(ACAP_PI * (k + 1) / (fo + 1)));
        const int16_t *m = audio_past(a, k + 2);   /* x[e + 1 + k] = x[e - 1 - k], e = the last */
        buf[2 * k] = clamp16(m[0] * g);
        buf[2 * k + 1] = clamp16(m[1] * g);
    }
    audio_out(a, buf, fo);
    audio_silence(a, d - fo);
    a->fade_in = MARVIN_ACAP_FADE;
    return 0;
}

/* The fade-in after a long gap's fill, on the received samples pcm (n frames, in place). */
static void audio_conceal_in(marvin_acap_t *a, int16_t *pcm, unsigned n)
{
    for (unsigned i = 0; i < n && a->fade_in; i++, a->fade_in--) {
        double g = fade_in_gain(MARVIN_ACAP_FADE - a->fade_in);
        pcm[2 * i] = clamp16(pcm[2 * i] * g);
        pcm[2 * i + 1] = clamp16(pcm[2 * i + 1] * g);
    }
}

/* d samples from aud_next on are missing. next: the first stereo frame after them, NULL while it is not
 * known (the gap may go on: what follows of it is silence, and still the same gap). */
static void gap_fill(marvin_acap_t *a, uint64_t d, const int16_t *next)
{
    marvin_acap_stats_t *s = &a->st;
    int first = !a->in_gap;
    if (a->lead) {
        a->lead_gaps += first;
        a->lead_fill += d;
    } else {
        s->audio_gaps += first;
        s->audio_fill += d;
    }
    if (!first) {
        audio_silence(a, d);
    } else if (audio_fill_gap(a, (unsigned)d, next)) {
        if (a->lead)
            a->lead_interp++;
        else
            s->audio_gaps_interp++;
    }
    a->in_gap = next == NULL;
    a->aud_next += d;
    if (a->lead) {
        /* a gap in the lead-in: its window restarts after it */
        a->lead_from = a->aud_out;
        s->lead_restarts += first;
    }
}

/* The index jumps by d >= max_audio_gap: nothing is filled, the position stays. */
static void audio_jump(marvin_acap_t *a, uint64_t d)
{
    a->st.audio_jumps++;
    a->aud_next += d;
    a->in_gap = 0;
    if (a->lead && a->aud_out != a->lead_from) {
        a->lead_from = a->aud_out;
        a->st.lead_restarts++;
    }
}

/* A record starts at sample index `index`: returns its sample position. Samples missing before it are
 * filled once the gap's end is known (marvin_acap_on_audio), or here once it is too long to interpolate
 * anyway: the slot clock must not wait for audio that may never come. now: fill in any case. */
static uint64_t record_at(marvin_acap_t *a, uint64_t index, int now)
{
    marvin_acap_stats_t *s = &a->st;
    uint64_t d = index > a->aud_next ? index - a->aud_next : 0;
    if (!a->started) {
        /* the first record: its index counts the samples that arrived before the FPGA opened its
         * first record (they belong to no record, 0-3): not a loss. Silence keeps the time base, up to
         * one slot; more is no start offset but a jump (not filled). */
        unsigned slot = (a->c.spf_num + a->c.spf_den - 1) / a->c.spf_den;
        a->started = 1;
        if (d > slot) {
            s->audio_jumps++;
        } else {
            s->audio_start_fill = d;
            audio_silence(a, d);
        }
        a->aud_next = index;
        return a->aud_out;
    }
    if (d >= a->c.max_audio_gap) {
        audio_jump(a, d);
        d = 0;
    } else if (d && (d >= MARVIN_ACAP_FADE || a->in_gap || now)) {
        gap_fill(a, d, NULL);
        d = 0;
    }
    return a->aud_out + d;
}

/* ------------------------------------------------------------------ start edge */

/* The lead-in ends with a frame start at the current position: slot 0 starts here. */
static void lead_align(marvin_acap_t *a)
{
    marvin_acap_stats_t *s = &a->st;
    a->lead = 0;
    s->audio_gaps += a->in_gap != 0;   /* one that goes on past the lead-in counts from here */
    a->aligned = 1;
    a->base = a->aud_out;
    s->aligned = 1;
    s->slot0_sample = a->base;
    s->audio_lead = a->base;
    a->lbuf_n = 0;
    /* frames of the lead-in (closed or still open) lie before slot 0; so do its synthetic-line marks */
    if (a->fr_open) {
        a->fr_open = 0;
        s->frames_lead++;
    }
    for (unsigned i = 0; i < a->npend; i++)
        if (a->pend[i].used) {
            a->pend[i].used = 0;
            s->frames_lead++;
        }
    memset(a->novideo, 0, sizeof(a->novideo));
}

/* No frame start in the lead-in: slot 0 starts at the stream start, the held audio goes out. */
static void lead_give_up(marvin_acap_t *a)
{
    marvin_acap_stats_t *s = &a->st;
    a->lead = 0;
    a->aligned = 0;
    a->base = 0;
    s->slot0_sample = 0;
    s->audio_gaps += a->lead_gaps;
    s->audio_fill += a->lead_fill;
    s->audio_gaps_interp += a->lead_interp;
    uint64_t pos = a->aud_out - a->lbuf_n;
    if (a->c.on_audio && a->lbuf_n)
        a->c.on_audio(a->c.user, pos, a->lbuf, (unsigned)a->lbuf_n);
    s->audio_samples += a->lbuf_n;
    a->lbuf_n = 0;
}

/* no frame start within amax samples since the lead-in (re)started, or 16 x amax in all (the held audio
 * is bounded): no slot grid from a frame start */
static void lead_check(marvin_acap_t *a)
{
    if (!a->lead)
        return;
    uint64_t amax = a->c.align_max ? a->c.align_max : 2 * (a->c.spf_num / a->c.spf_den + 1);
    if (a->aud_out - a->lead_from >= amax || a->aud_out >= 16 * amax) {
        lead_give_up(a);
        a->st.lead_records = 0;   /* they were placed after all */
    }
}

static int is_frame_start(const marvin_acap_t *a, const uint8_t *p)
{
    unsigned b0 = p[0], li = rd16(p + 1) & 0x7ff;
    return !(b0 & (MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_SYNTH)) && (b0 & MARVIN_ACAP_H_FSTART) &&
           (b0 & 1) == a->c.first_f && li == 0 && !(p[6] & MARVIN_ACAP_LINE_CLK);
}

/* ------------------------------------------------------------------ entry points */

void marvin_acap_on_record(void *user, const uint8_t *p, unsigned len, uint64_t index)
{
    marvin_acap_t *a = user;
    if (!a)
        return;
    marvin_acap_stats_t *s = &a->st;
    s->records++;
    if (!p || len < MARVIN_ACAP_HEADER) {
        s->malformed++;
        return;
    }
    unsigned b0 = p[0], b5 = p[5];
    unsigned tl = (b5 & MARVIN_ACAP_5_DIAG) ? MARVIN_ACAP_DIAG_TRAILER : 0;
    if ((b5 & ~(MARVIN_ACAP_5_CODED | MARVIN_ACAP_5_DIAG)) || len < MARVIN_ACAP_HEADER + tl) {
        s->malformed++;
        return;
    }
    len -= tl;
    unsigned plen = len - MARVIN_ACAP_HEADER;
    int payload = (b0 & MARVIN_ACAP_H_PAYLOAD) != 0, coded = (b5 & MARVIN_ACAP_5_CODED) != 0;
    int ok;
    if (!payload) {
        ok = plen == 0 && !coded && (!(b0 & MARVIN_ACAP_H_RAW) || !(b0 & 0x1c));
    } else if (b0 & (MARVIN_ACAP_H_VDROP | (b0 & MARVIN_ACAP_H_RAW ? 0x18 : MARVIN_ACAP_H_SYNTH))) {
        ok = 0;
    } else if (!(b0 & MARVIN_ACAP_H_RAW)) {
        /* acap_diag (the trailer) has no room for the coder: its lines come as they are */
        ok = coded ? plen > 0 : tl && plen == a->c.line_len;
    } else if (coded) {
        ok = 0;
    } else {
        unsigned rl = plen;
        ok = plen > 0;
        if (b0 & MARVIN_ACAP_H_CODED) {
            marvin_acap_code_cfg_t c;
            unsigned n;
            ok = marvin_acap_laneset_peek(p + MARVIN_ACAP_HEADER, plen, &c, &n, &rl) == MARVIN_CODEC_OK;
        }
        if (a->c.raw_pairs && rl != a->c.raw_pairs && rl != 2 * a->c.raw_pairs)
            ok = 0;
    }
    if (!ok) {
        s->malformed++;
        return;
    }
    if (tl) {
        s->diag_records++;
        if (a->c.on_diag)
            a->c.on_diag(a->c.user, p, len, p + len);
    }
    if (p[6] & MARVIN_ACAP_LINE_CLK)
        s->clk_records++;

    if (!a->started) {
        /* the first record: raw records have no frame starts (their slots start at the stream start) */
        a->lead = a->c.align && !(b0 & MARVIN_ACAP_H_RAW);
        a->base = 0;
    } else if (index > a->rec_index + REC_GAP && !(b0 & MARVIN_ACAP_H_RAW) &&
               !(b0 & (MARVIN_ACAP_H_SYNTH | MARVIN_ACAP_H_RESYNC)) && !(p[6] & MARVIN_ACAP_LINE_CLK)) {
        s->record_gaps++;
    }
    a->rec_index = index;
    int align = a->lead && is_frame_start(a, p);   /* slot 0 starts at this record's position */
    uint64_t q = a->rec_pos = record_at(a, index, align);
    if (a->lead) {
        if (align)
            lead_align(a);
        else
            s->lead_records++;
    }
    if (b0 & MARVIN_ACAP_H_RAW) {
        on_raw(a, p, plen);
    } else {
        int bad = 0;
        const uint8_t *video = payload ? p + MARVIN_ACAP_HEADER : NULL;
        if (coded) {
            s->lines_coded++;
            s->lines_coded_bytes += plen;
            bad = marvin_acapline_decode(video, plen, a->linebuf, a->c.line_len) != MARVIN_ACAPLINE_OK;
            s->lines_badcode += (unsigned)bad;
            video = bad ? NULL : a->linebuf;
        }
        on_line(a, p, video, bad, q);
    }
    lead_check(a);
    emit_ready(a, 0);
}

void marvin_acap_on_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    marvin_acap_t *a = user;
    if (!a || !a->started || !pcm)
        return;                /* before the first record: it says where the stream starts */
    if (first < a->aud_next) {
        /* already filled (cannot happen behind marvin_ajoin) */
        uint64_t skip = a->aud_next - first;
        if (skip >= n)
            return;
        pcm += 2 * skip;
        n -= (unsigned)skip;
        first = a->aud_next;
    }
    if (!n)
        return;
    uint64_t d = first - a->aud_next;
    if (d >= a->c.max_audio_gap)
        audio_jump(a, d);
    else if (d)
        gap_fill(a, d, pcm);
    a->in_gap = 0;
    a->st.audio_received += n;
    while (n) {
        unsigned k = n < ABUF ? n : ABUF;
        memcpy(a->abuf, pcm, (size_t)k * 4);
        a->aud_next += k;
        audio_conceal_in(a, a->abuf, k);
        audio_out(a, a->abuf, k);
        pcm += 2 * k;
        n -= k;
    }
    lead_check(a);
    emit_ready(a, 0);
}

uint64_t marvin_acap_record_pos(const marvin_acap_t *a)
{
    return a->rec_pos;
}

int marvin_acap_open_frame(const marvin_acap_t *a, int64_t *pos)
{
    if (!a->fr_open || a->lead)
        return 0;
    *pos = floordiv(a->fr_posx, a->c.pps_num);
    return 1;
}

void marvin_acap_close_frame(marvin_acap_t *a)
{
    frame_close(a);
}

int64_t marvin_acap_cut_pos(const marvin_acap_t *a)
{
    return a->cut_pos;
}

void marvin_acap_poll(marvin_acap_t *a)
{
    emit_ready(a, 0);
}

void marvin_acap_flush(marvin_acap_t *a)
{
    if (a->lead) {
        lead_give_up(a);
        a->st.lead_records = 0;
    }
    if (a->pend_fs)
        begin_pending(a, 0);   /* the stop came in a field's blanking: it began (and is cut) */
    if (a->fr_open) {
        /* cut by the stop (not lost). A video frame (rows came; or none could yet: the stop came in
         * its first field's blanking and the frame before had rows): its slot and the ones after are
         * not emitted (their audio is the tail). Aligned, its slot's audio is incomplete anyway; this
         * matters for an unaligned grid. A frame of stubs only (video off) is not video. */
        const marvin_acap_config_t *c = &a->c;
        int64_t slot = slot_of_x(a, a->fr_posx, 1);
        int64_t blank = (int64_t)(c->field_first[c->first_f] + 1) * c->pairs_per_line * c->pps_den;
        int video = a->fr_filled > 0 ||
                    (a->prev_rows && (int64_t)a->aud_out * c->pps_num - a->fr_posx <= blank);
        a->fr_open = 0;
        a->st.frames_cut++;
        if (video) {
            a->have_limit = 1;
            a->cut_pos = floordiv(a->fr_posx, c->pps_num);
            if (a->cut_pos < 0)
                a->cut_pos = 0;
            a->limit = slot < 0 ? 0 : (uint64_t)slot;
            if (a->limit < a->next_slot)
                a->limit = a->next_slot;
        }
    }
    emit_ready(a, 1);
    for (unsigned i = 0; i < a->npend; i++)
        if (a->pend[i].used) {
            a->pend[i].used = 0;
            a->st.frames_unemitted++;
        }
}
