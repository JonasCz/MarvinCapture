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

/* marvin_anacap (analog capture assembly, docs/reference/analog-engine.md) on synthetic acap / araw
 * record streams (anacap_synth.h): frame slots from the audio count (PAL 1920, NTSC 8008 / 5),
 * every slot delivered with exactly its samples, repeats / black / concealment, the counters;
 * lost packets, FPGA drops, sync loss (VCR stop), irregular fields (VCR), CLK records, an
 * off-speed source, field order; araw with a fake raw decoder (Y / C phase hold, coded records
 * with escape blocks, lost records filled, decimated), the coder-control policy and the
 * software-decoder adapter.
 *
 * With --write-dump FILE [acap|araw] [pal|ntsc] [secs]: writes a synthetic MarvinFpgaTool --raw
 * dump with a few known faults (for the anacheck self-test) and exits. */

#include "marvin_afit.h"
#include "marvin_anacap.h"
#include "marvin_anacap_swdec.h"
#include "anacap_synth.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)
#define CHECKEQ(a, b, msg)                                                                   \
    do {                                                                                     \
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b);       \
        if (_a != _b) {                                                                      \
            printf("FAIL %s:%d: %s: %llu != %llu\n", __FILE__, __LINE__, msg, _a, _b);       \
            g_failures++;                                                                    \
        }                                                                                    \
    } while (0)

/* ------------------------------------------------------------------ slot recorder */

#define MAXSLOTS 600

typedef struct {
    unsigned n;
    uint64_t next_slot, next_sample;
    uint64_t first_sample0;
    uint64_t first_sample[MAXSLOTS];
    int order_ok, audio_ok, rows_ok;
    unsigned cuts, fitted;           /* slots whose audio does not go on where the one before ended / resampled */
    unsigned spf_num, spf_den;
    int64_t frame_no[MAXSLOTS];     /* row 0's frame number (-1 black / none) */
    unsigned flags[MAXSLOTS];
    unsigned nsamples[MAXSLOTS];
    unsigned concealed[MAXSLOTS], missing[MAXSLOTS];
    uint8_t row_state[MAXSLOTS][4];  /* slot.rows of rows 10, 11, 100, 101 (0xff: no rows) */
    marvin_anacap_conceal_t how[MAXSLOTS];
    uint32_t row_frame[MAXSLOTS][4]; /* frame numbers of rows 10, 11, 100, 101 */
    int check_audio;
    uint64_t audio_from;            /* samples before this position are not checked (start fill) */
    uint64_t audio_total;
    uint64_t fill_slots;
    uint64_t transport_slots;       /* slots whose frame saw transport losses (slot.transport_loss) */
    uint64_t raw_bytes;
    marvin_anacap_t *c;
} rec_t;

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void on_slot(void *user, const marvin_anacap_slot_t *s)
{
    rec_t *r = user;
    if (s->slot != r->next_slot)
        r->order_ok = 0;
    r->next_slot = s->slot + 1;
    if (r->n == 0) {
        /* slot 0 starts at the first frame start (acap, aligned) */
        r->first_sample0 = s->first_sample;
        r->next_sample = s->first_sample;
    }
    if (s->first_sample != r->next_sample)
        r->cuts++;
    uint64_t want = (s->slot + 1) * r->spf_num / r->spf_den - s->slot * r->spf_num / r->spf_den;
    if (r->n < MAXSLOTS)
        r->first_sample[r->n] = s->first_sample;
    if (s->nsamples != want)
        r->audio_ok = 0;
    r->next_sample = s->first_sample + s->ntaken;
    if (s->flags & MARVIN_ANACAP_A_FITTED)
        r->fitted++;
    else if (s->ntaken != s->nsamples)
        r->audio_ok = 0;
    r->audio_total += s->nsamples;
    if (s->flags & MARVIN_ANACAP_A_FILLED)
        r->fill_slots++;
    if (r->check_audio && !(s->flags & (MARVIN_ANACAP_A_FILLED | MARVIN_ANACAP_A_FITTED))) {
        for (unsigned i = 0; i < s->nsamples; i++) {
            int16_t lr[2];
            if (s->first_sample + i < r->audio_from)
                continue;
            asyn_sample_default(NULL, s->first_sample + i, lr);
            if (s->pcm[2 * i] != lr[0] || s->pcm[2 * i + 1] != lr[1]) {
                r->audio_ok = 0;
                break;
            }
        }
    }
    if (r->n < MAXSLOTS) {
        unsigned i = r->n;
        r->flags[i] = s->flags;
        r->nsamples[i] = s->nsamples;
        r->concealed[i] = s->rows_patched;
        r->missing[i] = s->rows_missing;
        r->how[i] = s->conceal;
        r->transport_slots += s->transport_loss != 0;
        static const unsigned rr[4] = { 10, 11, 100, 101 };
        for (unsigned j = 0; j < 4; j++)
            r->row_state[i][j] = s->rows && rr[j] < s->height ? s->rows[rr[j]] : 0xff;
        if (s->video && !(s->flags & MARVIN_ANACAP_V_BLACK)) {
            r->frame_no[i] = (int32_t)rd32(s->video);
            static const unsigned rows[4] = { 10, 11, 100, 101 };
            for (unsigned j = 0; j < 4; j++)
                r->row_frame[i][j] = rd32(s->video + (size_t)rows[j] * s->stride);
            /* every row says its row number (acap content) */
            if (s->width == 720 && !(s->flags & MARVIN_ANACAP_V_DAMAGED))
                for (unsigned row = 0; row < s->height; row++) {
                    const uint8_t *p = s->video + (size_t)row * s->stride;
                    if ((unsigned)(p[4] | p[5] << 8) != row && r->rows_ok >= 0)
                        r->rows_ok = 0;
                }
        } else {
            r->frame_no[i] = -1;
        }
    }
    r->n++;
}

static void on_raw_bytes(void *user, const uint8_t *d, size_t n)
{
    rec_t *r = user;
    (void)d;
    r->raw_bytes += n;
}

static void rec_init(rec_t *r, int ntsc)
{
    memset(r, 0, sizeof(*r));
    r->order_ok = r->audio_ok = r->rows_ok = 1;
    r->spf_num = ntsc ? 8008 : 1920;
    r->spf_den = ntsc ? 5 : 1;
    r->check_audio = 1;
}

/* ------------------------------------------------------------------ plumbing */

typedef struct {
    marvin_anacap_t *c;
} sink_t;

static void to_record(void *user, const uint8_t *rec, unsigned len)
{
    marvin_anacap_on_record(user, MARVIN_FPKT_ST_VIDEO, MARVIN_ACAP_REC_LINE, rec, len);
}

static void to_audio(void *user, const uint8_t *pkts, unsigned len)
{
    marvin_anacap_on_audio(user, pkts, len);
}

static void to_packet(void *user, unsigned ep, const uint8_t *pkt, unsigned len, uint64_t now_ms)
{
    marvin_anacap_feed(user, ep, pkt, len, now_ms);
}

static marvin_anacap_t *mk(rec_t *r, marvin_anacap_mode_t mode, int ntsc, void (*tweak)(marvin_anacap_config_t *, void *),
                           void *tw)
{
    marvin_anacap_config_t cfg;
    marvin_anacap_config_default(&cfg, mode, ntsc);
    cfg.on_slot = on_slot;
    cfg.on_raw = on_raw_bytes;
    cfg.user = r;
    if (tweak)
        tweak(&cfg, tw);
    marvin_anacap_t *c = marvin_anacap_new(&cfg);
    r->c = c;
    return c;
}

static int64_t pal_pairs(double frames)
{
    return (int64_t)(frames * 625 * 864);
}

static int64_t ntsc_pairs(double frames)
{
    return (int64_t)(frames * 525 * 858);
}

/* ------------------------------------------------------------------ acap tests */

static void test_acap_clean(int ntsc, int no_lock)
{
    rec_t r;
    rec_init(&r, ntsc);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, ntsc, NULL, NULL);
    CHECK(c != NULL, "new");
    if (no_lock) {
        /* the decoder's own status says not locked (no signal, the SAA7113 free-running): the
         * frames are shown (PASS) but every slot is V_UNLOCKED and none counts as good */
        marvin_anacap_set_decoder_lock(c, 0);
    }
    asyn_t s;
    asyn_init(&s, ntsc, 0);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    asyn_start(&s);
    unsigned frames = 30;
    asyn_run(&s, ntsc ? ntsc_pairs(frames + 0.2) : pal_pairs(frames + 0.2));
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(r.order_ok, "slots in order, contiguous samples");
    CHECK(r.audio_ok, "every slot has exactly its samples, as sent");
    CHECK(r.rows_ok == 1, "rows in place (field order)");
    CHECKEQ(st->slots, r.n, "slot count");
    CHECK(r.n >= frames, "slots");
    /* slot k holds frame k */
    unsigned good = 0;
    for (unsigned k = 0; k < r.n && k < frames; k++) {
        if (r.frame_no[k] == (int64_t)k && r.flags[k] == (no_lock ? (unsigned)MARVIN_ANACAP_V_UNLOCKED : 0u))
            good++;
        else
            printf("  slot %u: frame %lld flags %x\n", k, (long long)r.frame_no[k], r.flags[k]);
    }
    CHECKEQ(good, frames, "slot k = frame k, good");
    CHECKEQ(st->slots_good, no_lock ? 0 : st->slots, "no lock: not good");
    CHECKEQ(st->slots_unlocked, no_lock ? st->slots : 0, "no lock: unlocked");
    CHECKEQ(r.transport_slots, 0, "nothing lost on the way");
    CHECKEQ(st->fields_vcut + st->fields_dead + st->unlocks, 0, "clean: fields as the decoder started them");
    CHECKEQ(st->lines_long + st->lines_short + st->lines_missing + st->audio_fill + st->sync_losses, 0, "no faults");
    CHECKEQ(st->slots_repeated + st->slots_damaged, 0, "no repeats");
    CHECKEQ(marvin_anacap_acap_stats(c)->malformed, 0, "no malformed records");
    /* the audio is complete: every sample generated up to the last whole slot */
    CHECK(asyn_total_ok(&s, st->audio_lead + st->audio_samples + st->audio_tail), "audio lead-in + delivered + tail = generated");
    marvin_anacap_free(c);
}

static void test_acap_flags(void)
{
    rec_t r;
    rec_init(&r, 0);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, 0, NULL, NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    /* generator lines: frame f line L is g = 25 + 625 f + (L - 1); frame 5 rows 10 and 11 are
     * lines 23 + 5 = 28 (F = 0) and 336 + 5 = 341; row 100 is line 73 */
    int64_t f5 = 25 + 625 * 5;
    s.fl[s.nfl++] = (asyn_ev_t){ f5 + 27, 0, MARVIN_ACAP_LINE_LONG };
    s.fl[s.nfl++] = (asyn_ev_t){ f5 + 340, 0, MARVIN_ACAP_LINE_LONG };
    s.fl[s.nfl++] = (asyn_ev_t){ f5 + 72, 0, MARVIN_ACAP_LINE_SHORT };
    /* frame 8: 20 flagged lines: under 50 % -> those rows from frame 7 */
    int64_t f8 = 25 + 625 * 8;
    for (int i = 0; i < 20; i++)
        s.fl[s.nfl++] = (asyn_ev_t){ f8 + 40 + i, 0, MARVIN_ACAP_LINE_PROT };
    /* frame 9: 400 lines without video (VDROP: the host stalled) -> over 50 % of the rows
     * missing: frame 8 whole */
    s.vd_from = 25 + 625 * 9 + 20;
    s.vd_to = 25 + 625 * 9 + 420;
    /* CLK on a line of frame 11 (HDL rev 4): counted, not malformed */
    s.clk[s.nclk++] = 25 + 625 * 11 + 100;
    asyn_start(&s);
    asyn_run(&s, pal_pairs(14.2));
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(r.order_ok && r.audio_ok, "order / audio");
    CHECKEQ(st->lines_long, 2, "LONG lines counted");
    CHECKEQ(st->lines_short, 1, "SHORT lines counted");
    CHECKEQ(st->lines_other_flags, 20, "PROT lines counted as flagged");
    /* frame 5: 3 bad rows (2 LONG, 1 SHORT): patched from frame 4 */
    CHECKEQ(r.flags[5], MARVIN_ANACAP_V_DAMAGED, "slot 5 damaged");
    CHECKEQ(r.how[5], MARVIN_ANACAP_C_PATCH, "slot 5 patched");
    CHECKEQ(r.concealed[5], 3, "3 rows patched");
    CHECKEQ(r.row_frame[5][0], 4, "row 10 from frame 4 (LONG = a bad row)");
    CHECKEQ(r.row_frame[5][1], 4, "row 11 from frame 4");
    CHECKEQ(r.row_frame[5][2], 4, "row 100 from frame 4 (SHORT)");
    CHECKEQ(r.row_frame[5][3], 5, "row 101 from frame 5");
    CHECKEQ(r.row_state[5][0], MARVIN_ANACAP_ROW_PATCHED, "row mask: row 10 patched");
    CHECKEQ(r.row_state[5][3], MARVIN_ANACAP_ROW_GOOD, "row mask: row 101 good");
    CHECKEQ(r.frame_no[5], 5, "slot 5 is frame 5");
    CHECKEQ(r.flags[8], MARVIN_ANACAP_V_DAMAGED, "slot 8: frame 8 patched");
    CHECKEQ(r.frame_no[8], 8, "slot 8 = frame 8");
    CHECKEQ(r.concealed[8], 20, "20 rows patched");
    CHECKEQ(r.flags[9], MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_DAMAGED, "slot 9: over 50 % bad -> repeated");
    CHECKEQ(r.frame_no[9], 8, "... frame 8 whole");
    CHECKEQ(r.how[9], MARVIN_ANACAP_C_REPEAT, "repeat");
    CHECK(r.missing[9] > 288, "rows missing reported for the replaced frame");
    CHECKEQ(st->frames_heavy, 1, "one heavy frame: 9 (VDROP)");
    CHECKEQ(st->clk_restarts, 1, "CLK counted");
    CHECKEQ(marvin_anacap_acap_stats(c)->malformed, 0, "CLK record not malformed");
    /* A CLK record is a new time base: marvin_acap closes the frame being built there (line 100 of
     * frame 11's first field: ~78 of 576 rows). The second field after the CLK (its first field
     * unknown) becomes a frame that starts one field earlier, at the same place: two parts of one frame.
     * The one with more rows (the second field) is shown, its other rows from frame 10. Frame 12 is
     * good again. */
    CHECKEQ(r.flags[11], MARVIN_ANACAP_V_DAMAGED, "the CLK frame: its second field");
    CHECKEQ(r.row_frame[11][1], 11, "... that field from frame 11");
    CHECKEQ(r.row_frame[11][0], 10, "... the other one from frame 10");
    CHECKEQ(st->frames_extra, 1, "the part before the CLK: not a frame of its own");
    CHECKEQ(r.flags[12], 0, "frame 12 good again");
    CHECKEQ(r.frame_no[12], 12, "frame 12");
    marvin_anacap_free(c);
}

/* the policy's other strategies and the hook */
static marvin_anacap_conceal_t hook_black(void *user, const marvin_anacap_damage_t *d, marvin_anacap_conceal_t proposed)
{
    unsigned *calls = user;
    (*calls)++;
    return d->rows_bad >= 2 ? MARVIN_ANACAP_C_BLACK : proposed;
}

static void test_acap_policy(void)
{
    int64_t f5 = 25 + 625 * 5, f7 = 25 + 625 * 7;
    for (int variant = 0; variant < 3; variant++) {
        rec_t r;
        rec_init(&r, 0);
        marvin_anacap_config_t cfg;
        marvin_anacap_config_default(&cfg, MARVIN_ANACAP_ACAP, 0);
        unsigned calls = 0;
        if (variant == 0) {
            cfg.policy.light = MARVIN_ANACAP_C_PASS;   /* bad rows shown as sent, marked */
        } else if (variant == 1) {
            cfg.policy.light = MARVIN_ANACAP_C_REPEAT;  /* any damage: the previous frame */
            cfg.policy.heavy_frac = 0.0;
        } else {
            cfg.policy.decide = hook_black;
            cfg.policy.decide_user = &calls;
        }
        cfg.on_slot = on_slot;
        cfg.user = &r;
        marvin_anacap_t *c = marvin_anacap_new(&cfg);
        asyn_t s;
        asyn_init(&s, 0, 0);
        s.on_record = to_record;
        s.on_audio = to_audio;
        s.user = c;
        s.fl[s.nfl++] = (asyn_ev_t){ f5 + 27, 0, MARVIN_ACAP_LINE_LONG };
        s.fl[s.nfl++] = (asyn_ev_t){ f7 + 27, 0, MARVIN_ACAP_LINE_LONG };
        s.fl[s.nfl++] = (asyn_ev_t){ f7 + 28, 0, MARVIN_ACAP_LINE_LONG };
        s.rd[s.nrd++] = f7 + 72;   /* a missing row in frame 7 (row 100) */
        asyn_start(&s);
        asyn_run(&s, pal_pairs(9.2));
        marvin_anacap_finish(c);
        if (variant == 0) {
            CHECKEQ(r.flags[5], MARVIN_ANACAP_V_DAMAGED, "pass: damaged");
            CHECKEQ(r.how[5], MARVIN_ANACAP_C_PASS, "pass");
            CHECKEQ(r.row_frame[5][0], 5, "pass: the LONG row as sent");
            CHECKEQ(r.row_state[5][0], MARVIN_ANACAP_ROW_BAD, "pass: marked bad");
            CHECKEQ(r.row_state[7][2], MARVIN_ANACAP_ROW_MISSING, "pass: missing row marked");
            CHECKEQ(r.row_frame[7][2], 0x10801080u, "pass: missing row black");
            CHECKEQ(r.row_frame[6][0], 6, "frame 6 fine");
        } else if (variant == 1) {
            CHECKEQ(r.flags[5], MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_DAMAGED, "repeat: slot 5 repeated");
            CHECKEQ(r.frame_no[5], 4, "repeat: frame 4");
            CHECKEQ(r.frame_no[6], 6, "frame 6");
            CHECKEQ(r.frame_no[7], 6, "repeat: frame 6 for 7");
        } else {
            CHECKEQ(calls, 2, "hook: called for the two damaged frames");
            CHECKEQ(r.how[5], MARVIN_ANACAP_C_PATCH, "hook: 1 bad row -> proposed (patch)");
            CHECKEQ(r.flags[7] & ~MARVIN_ANACAP_A_FILLED, MARVIN_ANACAP_V_BLACK | MARVIN_ANACAP_V_DAMAGED, "hook: 2 bad rows -> black");
            CHECKEQ(r.frame_no[8], 8, "frame 8 after the black one");
        }
        marvin_anacap_free(c);
    }
}

/* losses on both paths, on either audio route: video packets and records cost rows, never audio; audio
 * packets cost exactly their samples, never rows */
static void test_acap_losses(int direct)
{
    printf("acap: losses, %s route\n", direct ? "direct" : "CPU");
    rec_t r;
    rec_init(&r, 0);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, 0, NULL, NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_packet = to_packet;
    s.user = c;
    s.direct = direct;
    /* lost packets (a few rows each), FPGA drops of whole records */
    uint64_t lose[] = { 900, 901, 4000, 7777, 12000, 12001, 12002 };
    /* audio: packets lost on the way (direct: 8 at once in a USB packet, as here 1000-1007), 45 samples
     * dropped by the FPGA */
    static const uint64_t la[] = { 300, 1000, 1001, 1002, 1003, 1004, 1005, 1006, 1007 };
    for (unsigned i = 0; i < sizeof(la) / sizeof(la[0]); i++)
        s.lose_aud[s.nlose_aud++] = la[i];
    s.drop_aud[s.ndrop_aud].pkt = 1500;
    s.drop_aud[s.ndrop_aud++].n = 45;
    for (unsigned i = 0; i < sizeof(lose) / sizeof(lose[0]); i++)
        s.lose_pkt[s.nlose++] = lose[i];
    s.rd[s.nrd++] = 25 + 625 * 6 + 200;
    s.rd[s.nrd++] = 25 + 625 * 6 + 201;
    s.vd_from = 25 + 625 * 9 + 100;
    s.vd_to = 25 + 625 * 9 + 104;
    asyn_start(&s);
    asyn_run(&s, pal_pairs(16.2));
    asyn_pad(&s);
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(r.order_ok, "every slot, in order");
    CHECK(r.audio_ok, "slots keep their sample counts; unfilled audio as sent");
    CHECKEQ(st->packets_lost, s.packets_lost, "packets lost counted");
    CHECKEQ(st->audio_fill, 9 * 15 + 45, "audio: exactly the lost samples filled");
    CHECKEQ(st->audio_fill, s.aud_samples_lost, "... as generated");
    CHECKEQ(st->audio_gaps, 3, "audio gaps");
    CHECKEQ(st->audio_lost_max, 120, "the longest gap");
    CHECKEQ(st->audio_jumps + st->audio_late, 0, "no jumps, nothing late");
    CHECK(r.fill_slots >= 3 && r.fill_slots <= 4, "slots with fill flagged");
    CHECKEQ(st->lines_badcode, 0, "all lines decodable");
    CHECKEQ(marvin_anacap_fpkt_stats(c)->bad_headers + st->crc_errors, 0, "audio packets kept apart from the video's");
    CHECK(asyn_total_ok(&s, st->audio_lead + st->audio_samples + st->audio_tail), "audio total exact (fill included)");
    CHECK(st->lines_missing >= 2, "missing lines counted");
    CHECKEQ(st->lines_vdrop, 4, "VDROP lines");
    CHECKEQ(st->fpga_dropped_records, 2, "FPGA drops from the packet headers");
    CHECK(st->slots_damaged >= 2, "frames with missing rows: damaged");
    CHECK(r.transport_slots >= 2, "their frames saw transport losses (the drop hint: USB)");
    CHECKEQ(st->slots_black, 0, "no black slot");
    CHECKEQ(st->slots, r.n, "slots");
    marvin_anacap_free(c);
}

/* audio that comes late (the FX2's ring drains after a stall), and an audio path that is dead: the sample
 * index in the records is the clock, so the picture goes on, its audio filled */
static void test_acap_audio_path(void)
{
    for (int v = 0; v < 3; v++) {
        printf("%s\n", v == 0 ? "acap: audio 40 ms late" : v == 1 ? "acap: no audio packets at all"
                                                                 : "araw: no audio packets at all");
        rec_t r;
        rec_init(&r, 0);
        asyn_t s;
        asyn_init(&s, 0, v == 2);
        marvin_anacap_t *c = mk(&r, v == 2 ? MARVIN_ANACAP_ARAW : MARVIN_ANACAP_ACAP, 0, NULL, NULL);
        s.on_packet = to_packet;
        s.user = c;
        s.decimated = v == 2;
        s.aud_delay = v ? 0 : 540000;
        s.no_audio = v > 0;
        asyn_start(&s);
        asyn_run(&s, pal_pairs(20.2));
        asyn_pad(&s);
        marvin_anacap_finish(c);
        const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
        CHECK(r.order_ok, "slots in order");
        if (v == 0) {
            CHECK(r.audio_ok && r.rows_ok == 1, "each slot has its samples and rows");
            CHECKEQ(st->audio_fill + st->audio_late, 0, "nothing filled");
            CHECKEQ(st->slots_good, st->slots, "every slot good");
            CHECK(st->slots >= 20 && st->join_held_max > 600, "records waited for their audio");
        } else {
            CHECK(st->slots >= 13, "the picture goes on (the end, 200 ms, is given up)");
            CHECKEQ(st->audio_gaps, 1, "one gap");
            CHECKEQ(r.fill_slots, st->slots, "every slot's audio filled");
            if (v == 1)
                CHECKEQ(st->slots_good, st->slots, "every frame whole, in its slot");
            for (unsigned k = 0; v == 1 && k < r.n; k++)
                CHECKEQ(r.frame_no[k], k, "slot k = frame k");
        }
        marvin_anacap_free(c);
    }
}

static void test_acap_sync_loss(void)
{
    rec_t r;
    rec_init(&r, 0);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, 0, NULL, NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    /* VCR stop: no EAV for 3.5 frames from frame 6 line 100 */
    s.sl[s.nsl++] = (asyn_ev_t){ 25 + 625 * 6 + 100, 625 * 7 / 2, 0 };
    /* a one-line dropout (one synthetic line: numbering goes on) */
    s.sl[s.nsl++] = (asyn_ev_t){ 25 + 625 * 14 + 200, 1, 0 };
    asyn_start(&s);
    asyn_run(&s, pal_pairs(18.2));
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(r.order_ok && r.audio_ok, "audio continuous through the stop (no fill)");
    CHECKEQ(st->audio_fill, 0, "no fill: the codec runs on");
    CHECKEQ(st->sync_losses, 2, "two sync losses");
    CHECK(st->synth_lines > 3 * 625, "synthetic lines");
    CHECK(st->slots_novideo >= 2, "no-video slots");
    /* slot 6: the frame cut by the stop (over 50 % missing: frame 5 again); 7-8: no video
     * (black); 9: the first part frame after it (frame 5 again); then fresh frames */
    CHECKEQ(r.flags[6], MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_DAMAGED, "slot 6: cut frame, previous shown");
    CHECKEQ(r.frame_no[6], 5, "slot 6: frame 5");
    CHECKEQ(r.flags[7], MARVIN_ANACAP_V_BLACK | MARVIN_ANACAP_V_NOVIDEO, "slot 7 black (no video)");
    CHECKEQ(r.flags[8], MARVIN_ANACAP_V_BLACK | MARVIN_ANACAP_V_NOVIDEO, "slot 8 black (no video)");
    CHECKEQ(r.flags[9] & MARVIN_ANACAP_V_REPEATED, MARVIN_ANACAP_V_REPEATED, "slot 9: part frame, previous shown");
    /* frames come back */
    unsigned good_after = 0;
    for (unsigned k = 11; k < 18 && k < r.n; k++)
        if (r.flags[k] == 0)
            good_after++;
    CHECK(good_after >= 5, "good frames after the restart");
    CHECKEQ(st->slots, r.n, "slots");
    CHECK(st->slots * 1920 + st->audio_tail == st->audio_samples + st->audio_tail, "samples = slots x 1920");
    marvin_anacap_free(c);
}

static void test_acap_vcr_fields(void)
{
    rec_t r;
    rec_init(&r, 0);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, 0, NULL, NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    /* trick-play-like fields: +200 lines in frame 4's first field, then -1 line in a few fields,
     * +300 in frame 10: longer frames, but none by half a frame or more: every one is shown once, no
     * stand-in, and the audio follows (0.32 and 0.48 frame) */
    s.xl[s.nxl++] = (asyn_ev_t){ 25 + 625 * 4, 200, 0 };
    s.xl[s.nxl++] = (asyn_ev_t){ 25 + 625 * 10 + 200, 300, 0 };
    asyn_start(&s);
    asyn_run(&s, pal_pairs(20.2));
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(r.order_ok && r.audio_ok, "every slot, audio exact");
    CHECKEQ(st->audio_fill, 0, "no fill");
    CHECKEQ(st->slots_repeated + st->slots_black + st->frames_extra + st->frames_late, 0, "no stand-in, none dropped");
    for (unsigned k = 0; k < 20 && k < r.n; k++)
        CHECKEQ(r.frame_no[k], k, "slot k = frame k");
    CHECK(st->audio_fitted > 5 && r.cuts <= 1, "the audio follows (0.8 frame in all: at most one cut)");
    CHECKEQ(st->slots, r.n, "slots");
    /* frames never go backwards */
    int64_t last = -1;
    int mono = 1;
    for (unsigned k = 0; k < r.n && k < MAXSLOTS; k++) {
        if (r.frame_no[k] < 0)
            continue;
        if (r.frame_no[k] < last)
            mono = 0;
        last = r.frame_no[k];
    }
    CHECK(mono, "frame numbers never go backwards");
    marvin_anacap_free(c);
}

/* ---- a short loss of vertical sync (recorded 2026-12-26, a VHS tape on a 510): the source's lines go on as
 * ever, but the decoder ends its V blanking some lines off and its F comes late or not at all. ---- */

#define VL_MAX 200
#define VL_AWAY 24
#define VL_STUCK 9999

typedef struct {
    marvin_anacap_t *c;
    int ntsc;
    saa_vwin_t win;
    int64_t field;             /* the source's field, 0 = the first F = 0 one */
    unsigned j;                /* its line */
    int64_t from;              /* the first field with an entry below */
    unsigned n;
    struct { int v, f; } e[VL_MAX]; /* its V window / its F change come that many lines late */
    /* the decoder's */
    int started;
    unsigned F, li;
    uint32_t fc;
    /* what comes out */
    unsigned slots, bad_rows, patched, unlocked, repeated;
    unsigned check_from;       /* bad_rows from this slot on */
    unsigned last_bad;         /* those of the last slot */
    unsigned next_from, bad_next; /* from this slot on: the picture not where V has it (40 lines on) */
} vl_t;

static int64_t vl_field_line(const vl_t *v, int64_t f)   /* the line a field starts at, from field 0 */
{
    unsigned a = v->ntsc ? 262 : 312, b = a + 1;
    return (f >> 1) * (int64_t)(a + b) + ((f & 1) ? a : 0);
}

static void vl_record(void *user, const uint8_t *rec, unsigned len)
{
    vl_t *v = user;
    static uint8_t out[MARVIN_ACAP_HEADER + MARVIN_ACAPLINE_BOUND(2048)];
    memcpy(out, rec, len);
    unsigned F = rec[0] & MARVIN_ACAP_H_F;
    if (rec[0] & MARVIN_ACAP_H_FSTART) {
        if (v->started || F == 0)
            v->field++;
        v->started |= F == 0;
        v->j = 0;
    } else {
        v->j++;
    }
    if (!v->started) {
        marvin_anacap_on_record(v->c, MARVIN_FPKT_ST_VIDEO, MARVIN_ACAP_REC_LINE, rec, len);
        v->F = F;
        v->fc = rec[2] >> 3;
        return;
    }
    int64_t line = vl_field_line(v, v->field) + v->j;
    int V = (rec[0] & MARVIN_ACAP_H_V) != 0, start = (rec[0] & MARVIN_ACAP_H_FSTART) != 0;
    int64_t to = v->from + v->n;
    if (v->n && line >= vl_field_line(v, v->from) && line < vl_field_line(v, to) + 14) {
        V = 1;
        start = line == vl_field_line(v, to);
        F = (unsigned)(to & 1);
        for (unsigned i = 0; i < v->n; i++) {
            unsigned p = (unsigned)((v->from + i) & 1);
            int64_t at = vl_field_line(v, v->from + i), l = line - at - v->e[i].v;
            if (l >= 0 && l < 400 && saa_vwin_active(&v->win, p, (unsigned)l))
                V = 0;
            if (v->e[i].f != VL_STUCK && line == at + v->e[i].f) {
                start = 1;
                F = p;
            }
        }
    }
    if (start) {
        v->F = F;
        v->fc++;
        v->li = 0;
    } else if (v->li != 0x7ff) {
        v->li = v->li < 0x7fe ? v->li + 1 : 0x7ff;
    }
    out[0] = (uint8_t)(v->F | (V ? MARVIN_ACAP_H_V : MARVIN_ACAP_H_PAYLOAD) | (start ? MARVIN_ACAP_H_FSTART : 0));
    out[1] = (uint8_t)v->li;
    out[2] = (uint8_t)(v->li >> 8 | (v->fc & 31) << 3);
    out[5] = V ? 0 : MARVIN_ACAP_5_CODED;
    if (V) {
        len = MARVIN_ACAP_HEADER;
    } else if (!(rec[0] & MARVIN_ACAP_H_PAYLOAD)) {
        /* a line of the source's blanking, taken for picture: must not show up */
        uint8_t l[1440];
        size_t cl = 0;
        memset(l, 0xee, sizeof(l));
        marvin_acapline_encode(l, sizeof(l), out + MARVIN_ACAP_HEADER, sizeof(out) - MARVIN_ACAP_HEADER, &cl);
        len = MARVIN_ACAP_HEADER + (unsigned)cl;
    }
    marvin_anacap_on_record(v->c, MARVIN_FPKT_ST_VIDEO, MARVIN_ACAP_REC_LINE, out, len);
}

static void vl_audio(void *user, const uint8_t *pkts, unsigned len)
{
    marvin_anacap_on_audio(((vl_t *)user)->c, pkts, len);
}

static void vl_slot(void *user, const marvin_anacap_slot_t *s)
{
    vl_t *v = user;
    v->slots++;
    v->unlocked += (s->flags & MARVIN_ANACAP_V_UNLOCKED) != 0;
    v->repeated += (s->flags & (MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_BLACK)) != 0;
    v->last_bad = 0;
    if (s->slot < v->check_from)
        return;
    if (v->next_from && s->slot >= v->next_from) {
        /* the picture's row 2 + 80 is on row 2 now */
        const uint8_t *p = s->video + (size_t)2 * s->stride;
        v->bad_next += (unsigned)(p[4] | p[5] << 8) != 82;
    }
    for (unsigned r = 0; r < s->height; r++) {
        const uint8_t *p = s->video + (size_t)r * s->stride;
        int patched = s->rows && s->rows[r] == MARVIN_ANACAP_ROW_PATCHED;
        v->patched += patched;
        /* the row of this place in the picture, of this frame (patched: of one before) */
        if ((unsigned)(p[4] | p[5] << 8) != r || (patched ? rd32(p) >= s->slot : rd32(p) != s->slot))
            v->bad_rows++, v->last_bad++;
    }
}

static void vl_run(vl_t *v, int ntsc, double frames)
{
    marvin_anacap_config_t cfg;
    marvin_anacap_config_default(&cfg, MARVIN_ANACAP_ACAP, ntsc);
    cfg.on_slot = vl_slot;
    cfg.user = v;
    v->ntsc = ntsc;
    v->win = saa_vwin(ntsc);
    v->field = -1;
    v->c = marvin_anacap_new(&cfg);
    asyn_t s;
    asyn_init(&s, ntsc, 0);
    s.on_record = vl_record;
    s.on_audio = vl_audio;
    s.user = v;
    asyn_start(&s);
    asyn_run(&s, ntsc ? ntsc_pairs(frames) : pal_pairs(frames));
    marvin_anacap_finish(v->c);
}

static void test_acap_vsync_loss(int ntsc)
{
    static const struct {
        const char *name;
        unsigned n;
        struct { int v, f; } e[8];
        unsigned moved, patched[2]; /* PAL, NTSC (its V blanking ends 1-2 lines before the first row) */
    } cases[] = {
        { "none", 0, { { 0, 0 } }, 0, { 0, 0 } },
        { "the recorded one", 5, { { 9, 0 }, { 17, 9 }, { 10, VL_STUCK }, { 2, VL_STUCK }, { 0, VL_STUCK } }, 3, { 38, 35 } },
        { "V early", 1, { { -8, VL_STUCK } }, 1, { 8, 8 } },
        { "V late", 2, { { 8, 8 }, { 0, VL_STUCK } }, 1, { 8, 8 } },
        { "V a line late, F with it", 1, { { 1, 1 } }, 0, { 0, 0 } },
    };
    for (unsigned odd = 0; odd < 2; odd++)
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char m[96];
            snprintf(m, sizeof(m), "vsync loss %s, field %u: %s", ntsc ? "NTSC" : "PAL", 20 + odd, cases[i].name);
            vl_t v;
            memset(&v, 0, sizeof(v));
            v.from = 20 + odd;
            v.n = cases[i].n;
            memcpy(v.e, cases[i].e, sizeof(cases[i].e));
            vl_run(&v, ntsc, 30.2);
            const marvin_anacap_stats_t *st = marvin_anacap_stats(v.c);
            printf("  %s: moved %llu, too late %llu, patched %u, misplaced rows %u, unlocked %u\n", m,
                   (unsigned long long)st->fields_moved, (unsigned long long)st->fields_unmoved, v.patched, v.bad_rows,
                   v.unlocked);
            if (i < 4) {
                CHECKEQ(v.bad_rows, 0, m);
                CHECKEQ(v.patched, cases[i].patched[ntsc], m);
            }
            CHECKEQ(st->fields_moved, cases[i].moved, m);
            CHECKEQ(st->fields_unmoved, 0, m);
            CHECKEQ(v.unlocked + v.repeated, 0, m);
            CHECKEQ(st->audio_fitted + st->audio_cuts, 0, m);
            CHECK(v.slots >= 28, m);
            marvin_anacap_free(v.c);
        }
    /* V goes to another place and stays there (a new recording, a decoder that has to pull in): it is
     * followed as it comes, nothing is moved */
    vl_t v;
    memset(&v, 0, sizeof(v));
    v.from = 20;
    v.n = VL_AWAY;
    for (unsigned i = 0; i < VL_AWAY; i++)
        v.e[i].v = v.e[i].f = 20;
    vl_run(&v, ntsc, 30.2);
    CHECKEQ(marvin_anacap_stats(v.c)->fields_moved, 0, "V elsewhere for good: nothing moved");
    CHECKEQ(v.repeated, 0, "V elsewhere for good: every frame");
    marvin_anacap_free(v.c);
}

/* Tracking noise over the vertical interval (a VHS tape, 2026-12-27): V ends a line late every other field or
 * so, now and then 9 lines, and in one stretch anywhere. The fields stay where the source has them. Then
 * the same, but V settles elsewhere (the next recording): followed. */
static void test_acap_vsync_noise(int ntsc)
{
    const char *m = ntsc ? "vsync noise NTSC" : "vsync noise PAL";
    for (int next = 0; next < 2; next++) {
        vl_t v;
        memset(&v, 0, sizeof(v));
        v.from = 10;
        v.n = next ? 200 : 180;
        uint32_t x = 4711;
        for (unsigned i = 0; i < v.n; i++) {
            x = x * 1103515245u + 12345u;
            v.e[i].v = i % 37 == 36 ? 9 : (int)(x >> 16 & 1);
            v.e[i].f = i % 5 == 4 ? VL_STUCK : 0;
            if (i >= 100 && i < 120)
                v.e[i].v = 9 * (int)(i - 99);   /* no vertical sync: the decoder's own rate */
            if (next && i >= 100)
                v.e[i].v = v.e[i].f = 40;   /* to the end */
        }
        v.check_from = 30;   /* the jitter is known after 32 fields */
        v.next_from = next ? 76 : 0;   /* 30 fields after it moved */
        vl_run(&v, ntsc, 98.2);
        const marvin_anacap_stats_t *st = marvin_anacap_stats(v.c);
        printf("  %s%s: by own timing %llu, misplaced rows %u (last slot %u), patched %u, unlocked %u, repeated %u\n", m,
               next ? ", next recording" : "", (unsigned long long)st->fields_timed, v.bad_rows, v.last_bad, v.patched,
               v.unlocked, v.repeated);
        CHECKEQ(st->fields_timed > 0, 1, m);
        if (next) {
            CHECKEQ(v.bad_next, 0, "next recording: V followed again");
        } else {
            CHECKEQ(v.bad_rows, 0, m);
            CHECKEQ(v.unlocked + v.repeated, 0, m);
        }
        CHECK(v.slots >= 96, m);
        marvin_anacap_free(v.c);
    }
}

/* ---- start and stop edges (hardware 2026-12-19: anacheck's audio_fill 2 and repeated 1 on a clean
 * stream were the edges): the stream starts mid-frame, with samples counted before the first record
 * (the FPGA's first index > 0), and stops mid-frame. Aligned (default): slot 0 = the first whole
 * frame, every slot's audio starts with its frame, the part frames at both ends are not delivered and
 * nothing counts as a loss. Unaligned (align 0): the same, but the grid starts at sample 0 and the
 * samples before the first record are silence (start fill, not a gap). */

static void noalign_tweak(marvin_anacap_config_t *cfg, void *u)
{
    (void)u;
    cfg->acap.align = 0;
}

static void test_acap_edges(int ntsc, int align, unsigned start_line, double stop)
{
    char what[160];
    snprintf(what, sizeof(what), "edges %s %s, start at line %u, stop %.2f into a frame", ntsc ? "NTSC" : "PAL",
             align ? "aligned" : "unaligned", start_line, stop);
    printf("%s\n", what);
    rec_t r;
    rec_init(&r, ntsc);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, ntsc, align ? NULL : noalign_tweak, NULL);
    CHECK(c != NULL, "new");
    asyn_t s;
    asyn_init(&s, ntsc, 0);
    s.on_packet = to_packet;
    s.user = c;
    s.phase = -600;            /* samples 0-2 before the first record: its index is 3 */
    s.start_line = start_line; /* mid-frame (the line numbers are unknown until the next field start) */
    asyn_start(&s);
    uint64_t skipped = s.k;
    CHECK(skipped == 3, "generator: 3 samples before the first record");
    r.audio_from = skipped;
    unsigned frames = 12;
    int64_t frame_pairs = (int64_t)s.lpf * s.ppl;
    asyn_run(&s, asyn_raw_frame0(&s) + (int64_t)((frames + stop) * (double)frame_pairs));
    asyn_pad(&s);
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    const marvin_acap_stats_t *as = marvin_anacap_acap_stats(c);
    CHECK(r.order_ok, "slots in order, contiguous samples");
    CHECK(r.audio_ok, "every slot has exactly its samples, as sent");
    /* nothing is a loss */
    CHECKEQ(st->audio_fill + st->audio_gaps + st->audio_jumps, 0, "no audio fill / gaps");
    /* (unaligned: the stretch before the first whole frame can be a black frame) */
    unsigned lead = !align && r.n && (r.flags[0] & MARVIN_ANACAP_V_BLACK);
    CHECKEQ(st->slots_repeated + st->slots_damaged + st->slots_black + st->frames_heavy, lead, "no repeated / damaged");
    CHECKEQ(st->frames_late + st->frames_extra, 0, "no late / extra frames");
    /* slot k = frame k, the stop's part frame not delivered */
    CHECKEQ(st->slots, frames + lead, "slots: the whole frames");
    unsigned good = 0;
    for (unsigned k = 0; k < r.n && k < MAXSLOTS; k++)
        if (r.frame_no[k] == (int64_t)k - lead && (r.flags[k] & ~MARVIN_ANACAP_A_FITTED) == 0)
            good++;
    CHECKEQ(good, frames, "slot k = frame k, good");
    /* the edges */
    CHECKEQ(st->audio_start_fill, skipped, "start fill = the first record's index");
    CHECKEQ(as->frames_cut, 1, "the stop cut one frame");
    CHECK(st->frames_edge >= 1 && st->frames_edge <= 2, "edge frames: at most one part frame at the start, the cut one");
    CHECK(asyn_total_ok(&s, r.next_sample + st->audio_tail), "lead-in + taken + tail = generated");
    CHECKEQ(st->aligned, align, "aligned");
    if (align) {
        /* slot 0 starts at frame 0's start, and so does every slot's audio (NTSC 1601.6 per slot: +-1) */
        CHECKEQ(st->slot0_sample, s.frame_pos[0] - 1, "slot 0 = frame 0's first sample");
        CHECKEQ(st->audio_lead, s.frame_pos[0] - 1, "lead-in = the samples before frame 0");
        unsigned off = 0;
        for (unsigned k = 0; k < r.n && k < frames; k++) {
            int64_t d = (int64_t)r.first_sample[k] - (int64_t)(s.frame_pos[k] - 1);
            if (d < -1 || d > 1 || (!ntsc && d != 0))
                off++;
        }
        CHECKEQ(off, 0, "each slot's audio starts with its frame");
    } else {
        CHECKEQ(r.first_sample0, 0, "unaligned: slot 0 at sample 0");
        CHECK(st->av_offset_max <= 961, "unaligned: at most half a frame off, worked off");
        CHECKEQ(st->audio_lead, 0, "unaligned: no lead-in");
    }
    marvin_anacap_free(c);
}

/* No frame start in the lead-in (the source has no sync at the start): the grid falls back to the
 * stream start (unaligned), no audio is lost, and the stop is still clean. */
static void test_acap_edges_novideo_start(void)
{
    printf("edges PAL: no video for the first 3 frames\n");
    rec_t r;
    rec_init(&r, 0);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, 0, NULL, NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    s.phase = -600;
    s.sl[s.nsl++] = (asyn_ev_t){ 0, 625 * 3, 0 };
    asyn_start(&s);
    r.audio_from = s.k;
    asyn_run(&s, asyn_raw_frame0(&s) + (int64_t)(14.4 * 625 * 864));
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    const marvin_acap_stats_t *as = marvin_anacap_acap_stats(c);
    CHECK(r.order_ok && r.audio_ok, "every slot in order with its samples");
    CHECKEQ(st->aligned, 0, "no frame start in the lead-in: unaligned");
    CHECKEQ(r.first_sample0, 0, "slot 0 at sample 0");
    CHECKEQ(st->audio_lead, 0, "no audio dropped");
    CHECKEQ(st->audio_fill + st->audio_gaps, 0, "no fill");
    CHECK(asyn_total_ok(&s, r.next_sample + st->audio_tail), "taken + tail = generated");
    CHECK(st->slots_novideo >= 2, "no-video slots at the start");
    CHECKEQ(as->frames_cut, 1, "the stop cut one frame");
    CHECK(r.n > 0 && r.n <= MAXSLOTS && (r.flags[r.n - 1] & ~MARVIN_ANACAP_A_FITTED) == 0, "the last slot is a whole frame (no repeat at the stop)");
    marvin_anacap_free(c);
}

static void test_acap_offspeed(void)
{
    rec_t r;
    rec_init(&r, 0);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, 0, NULL, NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_packet = to_packet;
    s.user = c;
    s.speed = 1.0 / 1.02;   /* the source runs 2 % fast: LLC (and the codec) 2 % faster */
    asyn_start(&s);
    asyn_run(&s, pal_pairs(80.2));
    asyn_pad(&s);
    marvin_anacap_poll(c, (uint64_t)((double)s.pair * s.speed / 13500.0));
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(st->speed > 1.015 && st->speed < 1.025, "speed measured ~1.02");
    printf("  off-speed source: measured speed %.4f\n", st->speed);
    marvin_anacap_finish(c);
    st = marvin_anacap_stats(c);
    CHECK(r.order_ok && r.audio_ok, "slots as for a nominal source");
    CHECKEQ(st->slots_repeated + st->slots_damaged + st->frames_extra, 0, "no repeats / extras");
    marvin_anacap_free(c);
}

/* ------------------------------------------------------------------ araw: fake decoder */

typedef struct {
    unsigned bpp, ppl, lpf;
    int64_t f0, fp;
    uint64_t bytes;
    int64_t next_frame;          /* frame whose start we wait for */
    uint8_t line0[2 * 1024];     /* first line of the current frame */
    int64_t cur_frame_start;
    int have_cur;
    uint8_t *frame;              /* 720 x 576 UYVY */
    int ready;                   /* frames ready to pull (one at a time) */
    int64_t ready_no;
    uint64_t ready_pos;
    int yuyv;
    int64_t decoded[2048];
    unsigned ndecoded;
    uint64_t pushes;
    unsigned unlock_from, unlock_to; /* frames reported NO_VLOCK */
    unsigned stale_no;                /* frame + 1 whose rows 10-19 come stale (0: none) */
    uint8_t stale[576];
    /* finished frames in order (a threaded decoder's queue): pulled only once more than `lag` are
     * queued, or released by wait() (marvin_anacap_decoder_t.wait) */
    int64_t q_no[64];
    uint64_t q_pos[64];
    unsigned q_n, lag, released, waits;
    int partial_first;                /* first a part frame at pair 0 (the real decoder's first) */
    /* source phase jumps: frame n + 1 starts fp + jump[n] pairs after frame n (njump_frames > 0;
     * the frames are numbered by this decoder, start pairs kept in start_of) */
    unsigned njump_frames;
    int64_t *jump;
    int64_t *start_of;
    int64_t next_start;
    unsigned next_no;
    int64_t shift_from, shift_pairs;  /* frames from shift_from on report their start moved */
} fdec_t;

static void fdec_emit(fdec_t *d, int64_t frame_start)
{
    int64_t no = asyn_raw_frame_no(d->line0, d->bpp);
    if (d->q_n < 64) {
        d->q_no[d->q_n] = no;
        d->q_pos[d->q_n++] = (uint64_t)frame_start;
    }
    if (d->ndecoded < 2048)
        d->decoded[d->ndecoded++] = no;
}

/* the frame's bytes (its number in the first pixels) */
static void fdec_make(fdec_t *d, int64_t no, uint64_t frame_start)
{
    memset(d->frame, 0x80, 720 * 2 * 576);
    uint32_t u = (uint32_t)no;
    uint8_t b[4] = { (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24) };
    if (d->yuyv) {
        /* the decoder writes YUY2: its byte pairs are exchanged against UYVY */
        d->frame[0] = b[1];
        d->frame[1] = b[0];
        d->frame[2] = b[3];
        d->frame[3] = b[2];
    } else {
        memcpy(d->frame, b, 4);
    }
    d->ready = 1;
    d->ready_no = no;
    d->ready_pos = frame_start;
}

static int fdec_push(void *ctx, const uint8_t *data, size_t len)
{
    fdec_t *d = ctx;
    d->pushes++;
    for (size_t i = 0; i < len; i++) {
        int64_t pair = (int64_t)(d->bytes / d->bpp);
        unsigned sub = (unsigned)(d->bytes % d->bpp);
        d->bytes++;
        if (d->njump_frames) {
            if (sub == 0 && pair == d->next_start) {
                unsigned n = d->next_no;
                if (d->have_cur) {
                    fdec_emit(d, d->cur_frame_start);
                    if (d->q_n)   /* numbered by this decoder (fdec_make writes it into the frame) */
                        d->q_no[d->q_n - 1] = n - 1;
                }
                d->cur_frame_start = pair;
                d->have_cur = 1;
                if (n < d->njump_frames) {
                    d->start_of[n] = pair;
                    d->next_start = pair + d->fp + d->jump[n];
                } else {
                    d->next_start = INT64_MAX;
                }
                d->next_no = n + 1;
            }
            continue;
        }
        int64_t rel = pair - d->f0;
        if (rel < 0)
            continue;
        int64_t f = rel / d->fp, inf = rel % d->fp;
        if (inf == 0 && sub == 0) {
            /* a new frame starts: the previous one is complete */
            if (d->have_cur) {
                fdec_emit(d, d->cur_frame_start);
            } else if (d->partial_first) {
                /* the stream start up to here (the real decoder's first frame has pair_pos 0) */
                fdec_emit(d, 0);
                d->ready_no = -1;
            }
            d->cur_frame_start = pair;
            d->have_cur = 1;
            (void)f;
        }
        if (inf < (int64_t)d->ppl)
            d->line0[inf * d->bpp + sub] = data[i];
    }
    return 0;
}

static int fdec_pull(void *ctx, marvin_anacap_rawframe_t *out)
{
    fdec_t *d = ctx;
    if (!d->q_n || (d->q_n <= d->lag && !d->released))
        return 0;
    if (d->released)
        d->released--;
    fdec_make(d, d->q_no[0], d->q_pos[0]);
    d->q_n--;
    memmove(d->q_no, d->q_no + 1, d->q_n * sizeof(d->q_no[0]));
    memmove(d->q_pos, d->q_pos + 1, d->q_n * sizeof(d->q_pos[0]));
    d->ready = 0;
    out->width = 720;
    out->height = 576;
    out->stride = 1440;
    out->uyvy = d->frame;
    out->yuyv = d->yuyv;
    out->pair_pos = d->ready_pos;
    if (d->shift_pairs && d->ready_no >= d->shift_from)
        out->pair_pos = (uint64_t)((int64_t)d->ready_pos + d->shift_pairs);
    out->flags = 0;
    if (d->ready_no >= (int64_t)d->unlock_from && d->ready_no < (int64_t)d->unlock_to)
        out->flags = MARVIN_ANACAP_RF_NO_VLOCK;
    out->stale = NULL;
    if (d->stale_no && d->ready_no + 1 == (int64_t)d->stale_no) {
        memset(d->stale, 0, sizeof(d->stale));
        memset(d->stale + 10, 1, 10);
        out->stale = d->stale;
    }
    return 1;
}

static void fdec_drain(void *ctx)
{
    fdec_t *d = ctx;
    d->released = d->q_n;   /* the end: everything out */
}

static int fdec_wait(void *ctx)
{
    fdec_t *d = ctx;
    if (d->released >= d->q_n)
        return 0;
    d->released++;
    d->waits++;
    return 1;
}

static void fdec_init(fdec_t *d, const asyn_t *s)
{
    memset(d, 0, sizeof(*d));
    d->bpp = s->decimated ? 1 : 2;
    d->ppl = s->ppl;
    d->lpf = s->lpf;
    d->f0 = asyn_raw_frame0(s);
    d->fp = (int64_t)s->lpf * s->ppl;
    d->frame = malloc(720 * 2 * 576);
}

typedef struct {
    fdec_t *d;
    int nodec;
    unsigned hold;
    int unl_pol;               /* policy.unlocked + 1, 0 = the default (PASS) */
    int wait;                  /* the decoder has wait() */
    int full;                  /* whole frames: 864 x 628 slots, the picture at row 46 */
} raw_tw_t;

static void raw_tweak(marvin_anacap_config_t *cfg, void *u)
{
    raw_tw_t *t = u;
    if (!t->nodec) {
        cfg->decoder.ctx = t->d;
        cfg->decoder.push = fdec_push;
        cfg->decoder.pull = fdec_pull;
        cfg->decoder.drain = fdec_drain;
        if (t->wait)
            cfg->decoder.wait = fdec_wait;
    }
    if (t->full) {
        cfg->width = 864;
        cfg->height = 628;
        cfg->full_y = 46;
    }
    if (t->hold)
        cfg->raw_hold_max = t->hold;
    if (t->unl_pol)
        cfg->policy.unlocked = (marvin_anacap_conceal_t)(t->unl_pol - 1);
}

typedef struct {
    int ntsc, coded, c_first, decimated, yuyv, nodec, packets;
    unsigned frames;
    int64_t noise_from, noise_to;
    int64_t drop[8];
    unsigned ndrop;
    unsigned hold;
    unsigned unlock_from, unlock_to;
    int unl_pol;
    unsigned stale_no;   /* frame + 1 with 10 stale rows */
    unsigned lag;        /* the decoder's frames come out this many frames late (its threads) */
    int wait;            /* ... and it has wait() */
    int vbi;             /* the lost records are in a vertical interval: 1 picture only, 2 whole frames */
} raw_case_t;

static void run_raw(const char *name, const raw_case_t *rc)
{
    printf("araw: %s\n", name);
    rec_t r;
    rec_init(&r, rc->ntsc);
    asyn_t s;
    asyn_init(&s, rc->ntsc, 1);
    s.coded = rc->coded;
    s.raw_c_first = rc->c_first;
    s.decimated = rc->decimated;
    s.noise_from = rc->noise_from;
    s.noise_to = rc->noise_to;
    for (unsigned i = 0; i < rc->ndrop; i++)
        s.rd[s.nrd++] = rc->drop[i];
    fdec_t d;
    fdec_init(&d, &s);
    d.yuyv = rc->yuyv;
    d.unlock_from = rc->unlock_from;
    d.unlock_to = rc->unlock_to;
    d.stale_no = rc->stale_no;
    d.lag = rc->lag;
    raw_tw_t tw = { &d, rc->nodec, rc->hold, rc->unl_pol, rc->wait, rc->vbi == 2 };
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ARAW, rc->ntsc, raw_tweak, &tw);
    CHECK(c != NULL, "new");
    if (rc->packets) {
        s.on_packet = to_packet;
    } else {
        s.on_record = to_record;
        s.on_audio = to_audio;
    }
    s.user = c;
    asyn_start(&s);
    asyn_run(&s, (int64_t)((rc->frames + 0.3) * s.lpf * s.ppl));
    asyn_pad(&s);
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(r.order_ok && r.audio_ok, "slots in order with their samples");
    CHECKEQ(st->slots, r.n, "slots");
    CHECK(asyn_total_ok(&s, st->audio_lead + st->audio_samples + st->audio_tail), "audio total");
    CHECKEQ(st->aligned, !rc->nodec, "araw grid aligned to the decoder's frames (none without one)");
    uint64_t total_pairs = (uint64_t)s.rec_ctr * s.raw_pairs;
    CHECKEQ(r.raw_bytes, total_pairs * (rc->decimated ? 1 : 2), "raw bytes = every pair (lost records filled)");
    CHECKEQ(st->raw_lost, rc->ndrop, "lost records");
    CHECKEQ(st->raw_fill_bytes, (uint64_t)rc->ndrop * s.raw_pairs * (rc->decimated ? 1 : 2), "fill bytes");
    if (rc->nodec) {
        CHECKEQ(st->slots_black, st->slots, "no decoder: audio-only slots");
        CHECK(r.n > 0 && (r.flags[0] & MARVIN_ANACAP_V_NONE), "V_NONE");
    } else {
        unsigned good = 0, bad = 0, damaged = 0;
        for (unsigned k = 0; k < r.n && k < rc->frames; k++) {
            if (rc->unlock_to && k >= rc->unlock_from && k < rc->unlock_to) {
                /* the decoder unlocked: V_UNLOCKED, never NOVIDEO (that is a sync loss); PASS shows
                 * the decoder's frame, BLACK black, REPEAT the frame before */
                CHECK((r.flags[k] & MARVIN_ANACAP_V_UNLOCKED) && !(r.flags[k] & MARVIN_ANACAP_V_NOVIDEO), "unlocked decoder");
                if (rc->unl_pol == 0)
                    CHECK(r.frame_no[k] == (int64_t)k && !(r.flags[k] & (MARVIN_ANACAP_V_BLACK | MARVIN_ANACAP_V_REPEATED)),
                          "unlocked, PASS: the decoder's frame");
                else if (rc->unl_pol == MARVIN_ANACAP_C_BLACK + 1)
                    CHECK(r.flags[k] & MARVIN_ANACAP_V_BLACK, "unlocked, BLACK: black");
                else
                    CHECK((r.flags[k] & MARVIN_ANACAP_V_REPEATED) && r.frame_no[k] == (int64_t)rc->unlock_from - 1,
                          "unlocked, REPEAT: the frame before");
                continue;
            }
            if (rc->stale_no && k + 1 == rc->stale_no) {
                CHECK(r.flags[k] & MARVIN_ANACAP_V_DAMAGED, "stale rows: a damaged frame");
                CHECKEQ(r.concealed[k], 10, "stale rows patched (policy PATCH)");
                continue;
            }
            /* frames with lost records: those rows patched (DAMAGED), the frame itself still k */
            if (r.frame_no[k] == (int64_t)k && (r.flags[k] & ~(MARVIN_ANACAP_A_FILLED | MARVIN_ANACAP_V_DAMAGED)) == 0) {
                good++;
                if (r.flags[k] & MARVIN_ANACAP_V_DAMAGED)
                    damaged++;
            }
            else if (bad++ < 5)
                printf("  slot %u: frame %lld flags %x\n", k, (long long)r.frame_no[k], r.flags[k]);
        }
        unsigned want = rc->frames - (rc->unlock_to - rc->unlock_from) - (rc->stale_no ? 1 : 0);
        /* records 5000-5001 are in frame 3, 9001 in frame 7 (frame 0 starts 50 records in) */
        CHECKEQ(damaged, rc->vbi ? (unsigned)rc->vbi - 1 : rc->ndrop ? 2 : 0, "frames with lost records: rows patched");
        /* the last frame is complete only when the next one starts (the fake decoder) */
        CHECK(good + 1 >= want, "slot k = frame k (Y first: the frame number reads right)");
        if (good + 1 < want)
            printf("  good %u of %u\n", good, want);
        if (!rc->c_first || rc->decimated)
            CHECK(marvin_anacap_raw_phase(c) == 0 || rc->decimated, "phase 0");
        else
            CHECKEQ(marvin_anacap_raw_phase(c), 1, "phase 1 (C first on VPO)");
        if (!rc->decimated)
            CHECK(st->raw_held > 0, "records held until the phase was known");
        CHECKEQ(st->raw_unknown, 0, "no record sent with an unknown phase");
    }
    if (rc->lag && rc->wait)
        CHECK(st->dec_waits > 0 && st->frames_late == 0, "due slots waited for the decoder's late frames");
    if (rc->coded) {
        CHECKEQ(st->raw_coded, s.records, "coded records");
        CHECKEQ(st->raw_badcode, 0, "all decodable");
    }
    CHECKEQ(marvin_anacap_acap_stats(c)->malformed, 0, "malformed");
    marvin_anacap_free(c);
    free(d.frame);
}

static void test_araw(void)
{
    raw_case_t rc;
    memset(&rc, 0, sizeof(rc));
    rc.frames = 12;
    run_raw("PAL, uncoded, Y first", &rc);
    rc.c_first = 1;
    run_raw("PAL, uncoded, C first on VPO (phase 1: swapped)", &rc);
    rc.coded = 1;
    rc.noise_from = 3000;
    rc.noise_to = 3100;   /* escape blocks */
    rc.drop[rc.ndrop++] = 5000;
    rc.drop[rc.ndrop++] = 5001;
    rc.drop[rc.ndrop++] = 9001;
    run_raw("PAL, coded, escape blocks, lost records, C first", &rc);
    rc.packets = 1;
    rc.yuyv = 1;
    run_raw("PAL, coded, through packets, YUY2 decoder output", &rc);
    memset(&rc, 0, sizeof(rc));
    rc.frames = 12;
    rc.ntsc = 1;
    rc.coded = 1;
    rc.c_first = 1;
    run_raw("NTSC, coded (1601.6 samples per slot)", &rc);
    memset(&rc, 0, sizeof(rc));
    rc.frames = 8;
    rc.decimated = 1;
    run_raw("PAL, decimated (composite)", &rc);
    /* a threaded decoder's frames come out late (here 6 frames: composite fields queued on its
     * threads; the slots' latency is 3): a due slot waits for them (decoder.wait), none repeated */
    rc.frames = 16;
    rc.lag = 6;
    rc.wait = 1;
    run_raw("PAL, decimated, the decoder's frames 6 late, slots wait for them", &rc);
    memset(&rc, 0, sizeof(rc));
    rc.frames = 6;
    rc.nodec = 1;
    run_raw("PAL, no decoder (audio + raw bytes only)", &rc);
    memset(&rc, 0, sizeof(rc));
    rc.frames = 14;
    rc.unlock_from = 5;
    rc.unlock_to = 8;
    run_raw("PAL, decoder unlocked for 3 frames (PASS, the default)", &rc);
    rc.unl_pol = MARVIN_ANACAP_C_BLACK + 1;
    run_raw("PAL, decoder unlocked for 3 frames (BLACK)", &rc);
    rc.unl_pol = MARVIN_ANACAP_C_REPEAT + 1;
    run_raw("PAL, decoder unlocked for 3 frames (REPEAT)", &rc);
    memset(&rc, 0, sizeof(rc));
    rc.frames = 10;
    rc.stale_no = 5;
    run_raw("PAL, a frame with rows the decoder did not renew (stale: bad rows)", &rc);
    /* a record lost in frame 3's vertical interval (line 6: 1250 records a frame, frame 0 starts 50 in):
     * nothing of the picture, a damaged row of a whole frame */
    memset(&rc, 0, sizeof(rc));
    rc.frames = 8;
    rc.drop[rc.ndrop++] = 50 + 3 * 1250 + 11;
    rc.vbi = 1;
    run_raw("PAL, a record lost in the vertical interval, picture only", &rc);
    rc.vbi = 2;
    run_raw("PAL, a record lost in the vertical interval, whole frames", &rc);
}

/* ------------------------------------------------------------------ the stop: a cut read */

typedef struct {
    uint8_t *pk, *ep;
    uint64_t *ms;
    unsigned *len;
    size_t n, cap;
} pkbuf_t;

static void pk_collect(void *user, unsigned ep, const uint8_t *pkt, unsigned len, uint64_t now_ms)
{
    pkbuf_t *b = user;
    if (b->n == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 4096;
        b->pk = realloc(b->pk, b->cap * MARVIN_FPKT_SIZE);
        b->ep = realloc(b->ep, b->cap);
        b->ms = realloc(b->ms, b->cap * sizeof(uint64_t));
        b->len = realloc(b->len, b->cap * sizeof(unsigned));
    }
    memcpy(b->pk + b->n * MARVIN_FPKT_SIZE, pkt, len);
    b->len[b->n] = len;
    b->ep[b->n] = (uint8_t)ep;
    b->ms[b->n++] = now_ms;
}

/* The stop of a live araw stream (2026-12-20 on the 500, composite): one endpoint's last reads were
 * cut (their data never came), the other one delivered packets past them. The stream ends where its
 * data stops being whole: nothing behind the first hole is delivered, so no audio is filled with
 * silence for those holes (it was: "fill 124 in 15 gaps" = "packets cut at the stop 15", the stop's
 * edge counted as gaps, and in a close during a capture the filled slots went into the file). The
 * holes are edges (packets_cut), not losses. */
static void run_stop_cut(marvin_anacap_mode_t mode, unsigned cut_span)
{
    printf("%s: the last reads of one endpoint cut at the stop (%u packets)\n",
           mode == MARVIN_ANACAP_ARAW ? "araw" : "acap", cut_span);
    rec_t r;
    rec_init(&r, 0);
    asyn_t s;
    asyn_init(&s, 0, mode == MARVIN_ANACAP_ARAW);
    s.decimated = mode == MARVIN_ANACAP_ARAW;
    fdec_t d;
    fdec_init(&d, &s);
    raw_tw_t tw = { &d, 0, 0, 0, 0, 0 };
    marvin_anacap_t *c = mk(&r, mode, 0, mode == MARVIN_ANACAP_ARAW ? raw_tweak : NULL, &tw);
    pkbuf_t b;
    memset(&b, 0, sizeof(b));
    s.on_packet = pk_collect;
    s.user = &b;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(8.3 * s.lpf * s.ppl));
    asyn_pad(&s);
    unsigned cut = 0;
    for (size_t k = 0; k < b.n; k++) {
        if (k + cut_span >= b.n && b.ep[k] == 1) {   /* EP 0x86's last read: cancelled */
            cut++;
            continue;
        }
        marvin_anacap_feed(c, b.ep[k], b.pk + k * MARVIN_FPKT_SIZE, b.len[k], b.ms[k]);
    }
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    printf("  slots %llu, audio fill %llu in %llu gaps, packets cut at the stop %llu (of them not sent %u), "
           "lost %llu\n", (unsigned long long)st->slots, (unsigned long long)st->audio_fill,
           (unsigned long long)st->audio_gaps, (unsigned long long)st->packets_cut, cut,
           (unsigned long long)st->packets_lost);
    CHECK(cut > 0, "the cut happened");
    CHECK(r.order_ok && r.audio_ok, "slots in order with their samples");
    CHECKEQ(st->audio_fill, 0, "no audio filled for the cut");
    CHECKEQ(st->audio_gaps, 0, "the cut is no audio gap");
    CHECK(st->packets_cut >= cut, "the cut packets are counted as the stop's edge");
    CHECKEQ(st->packets_lost, 0, "...not as lost");
    CHECK(st->slots >= 7, "the slots before the cut");
    for (unsigned k = 0; k < r.n; k++)
        CHECK(!(r.flags[k] & MARVIN_ANACAP_A_FILLED), "no slot with filled audio");
    marvin_anacap_free(c);
    free(d.frame);
    free(b.pk);
    free(b.ep);
    free(b.ms);
    free(b.len);
}

/* ------------------------------------------------------------------ araw: the slot grid */

/* sample position of the first sample at or after stream pair X (the synth's codec timing) */
static int64_t asyn_first_sample_at(const asyn_t *s, int64_t X)
{
    int64_t k = (X - s->phase) * 4 / 1125 - 2;
    if (k < 0)
        k = 0;
    while (asyn_sample_pair(s, (uint64_t)k) < X)
        k++;
    return k;
}

typedef struct {
    int ntsc, decimated, align0;
    int64_t phase;               /* the synth's sample-0 pair (the stream start against the codec) */
    unsigned start_line;         /* frame line the stream starts at (frame -1) */
    unsigned frames;
    int partial_first;
    unsigned unlock_from, unlock_to;
    int64_t shift_from, shift_pairs;
    unsigned align_max;          /* raw_align_max (0 = default) */
} align_case_t;

typedef struct {
    int aligned;
    int64_t off_min, off_max;    /* slot audio start - its frame's start, over the shown frames */
    unsigned first_frame;        /* frame shown in slot 0 */
    unsigned shown, repeated, extra, late, lead_frames, fitted;
    int in_order;                /* frame numbers never go back, slot k = frame k + first (no shift) */
} align_res_t;

static void align_tweak(marvin_anacap_config_t *cfg, void *u)
{
    const align_case_t *ac = ((void **)u)[1];
    raw_tweak(cfg, ((void **)u)[0]);
    if (ac->align0)
        cfg->acap.align = 0;
    if (ac->align_max)
        cfg->raw_align_max = ac->align_max;
}

static void run_align(const align_case_t *ac, align_res_t *res)
{
    rec_t r;
    rec_init(&r, ac->ntsc);
    asyn_t s;
    asyn_init(&s, ac->ntsc, 1);
    s.decimated = ac->decimated;
    s.phase = ac->phase;
    s.start_line = ac->start_line;
    fdec_t d;
    fdec_init(&d, &s);
    d.partial_first = ac->partial_first;
    d.unlock_from = ac->unlock_from;
    d.unlock_to = ac->unlock_to;
    d.shift_from = ac->shift_from;
    d.shift_pairs = ac->shift_pairs;
    raw_tw_t tw = { &d, 0, 0, 0, 0, 0 };
    void *u[2] = { &tw, (void *)ac };
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ARAW, ac->ntsc, align_tweak, u);
    CHECK(c != NULL, "new");
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    asyn_start(&s);
    r.audio_from = s.k;
    asyn_run(&s, asyn_raw_frame0(&s) + (int64_t)((ac->frames + 0.3) * s.lpf * s.ppl));
    asyn_pad(&s);
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(r.order_ok && r.audio_ok && !r.cuts, "slots in order, each with its samples, as sent unless fitted");
    CHECKEQ(st->audio_fitted, r.fitted, "fitted slots flagged");
    CHECK(asyn_total_ok(&s, r.next_sample + st->audio_tail), "lead-in + taken + tail = generated");
    res->fitted = r.fitted;
    memset(res, 0, sizeof(*res));
    res->fitted = r.fitted;
    res->aligned = st->aligned;
    res->off_min = INT64_MAX;
    res->off_max = INT64_MIN;
    res->first_frame = r.n ? (unsigned)r.frame_no[0] : 0;
    res->in_order = 1;
    res->extra = (unsigned)st->frames_extra;
    res->late = (unsigned)st->frames_late;
    res->lead_frames = (unsigned)st->frames_edge;
    int64_t last = -1;
    int64_t fp = (int64_t)s.lpf * s.ppl, f0 = asyn_raw_frame0(&s);
    for (unsigned k = 0; k < r.n && k < MAXSLOTS; k++) {
        if (r.flags[k] & MARVIN_ANACAP_V_REPEATED)
            res->repeated++;
        if (r.flags[k] & (MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_BLACK | MARVIN_ANACAP_V_UNLOCKED) || r.frame_no[k] < 0)
            continue;
        int64_t n = r.frame_no[k];
        if (n <= last)
            res->in_order = 0;
        last = n;
        res->shown++;
        int64_t off = (int64_t)r.first_sample[k] - asyn_first_sample_at(&s, f0 + n * fp);
        if (off < res->off_min)
            res->off_min = off;
        if (off > res->off_max)
            res->off_max = off;
    }
    CHECKEQ(st->slot0_sample, r.first_sample0, "stats: slot 0's sample");
    marvin_anacap_free(c);
    free(d.frame);
}

/* The stream starts at a random point of a frame (start line, the codec's phase against the
 * pairs): aligned, every slot's audio starts with its frame (+-1 sample: the record map), so the
 * A/V offset is the same in every capture; unaligned (the old grid from the stream start) it is
 * anywhere in 0 .. one frame. */
static void test_araw_phase(void)
{
    printf("araw: random stream start phases\n");
    uint32_t rng = 12345;
    int64_t amin = INT64_MAX, amax = INT64_MIN, umin = INT64_MAX, umax = INT64_MIN;
    for (int run = 0; run < 12; run++) {
        align_case_t ac;
        memset(&ac, 0, sizeof(ac));
        ac.ntsc = run % 6 == 5;
        ac.decimated = !ac.ntsc && run % 4 == 1;
        ac.frames = 8;
        rng = rng * 1103515245u + 12345u;
        unsigned lpf = ac.ntsc ? 525 : 625;
        ac.start_line = 2 + (rng >> 8) % (lpf - 2);
        rng = rng * 1103515245u + 12345u;
        ac.phase = (int64_t)((rng >> 8) % 1200) - 600;
        ac.partial_first = run % 3 == 2;
        align_res_t a, u;
        run_align(&ac, &a);
        ac.align0 = 1;
        run_align(&ac, &u);
        CHECKEQ(a.aligned, 1, "aligned");
        CHECKEQ(u.aligned, 0, "align 0: unaligned");
        CHECKEQ(a.first_frame, 0, "slot 0 = frame 0 (the first whole frame)");
        CHECKEQ(a.lead_frames, ac.partial_first ? 1 : 0, "lead-in frames: the decoder's part frame");
        CHECK(a.shown + 1 >= ac.frames, "every frame shown");
        CHECK(a.in_order, "frames in order");
        CHECKEQ(a.repeated + a.extra + a.late, 0, "no repeats / extras / late frames");
        /* +-1: the record map (a record's first sample against its start); NTSC +-1 more: slot k starts
         * at floor(k x 1601.6) */
        int tol = ac.ntsc ? 2 : 1;
        CHECK(a.off_min >= -tol && a.off_max <= tol, "aligned: each slot's audio starts with its frame (+-1)");
        if (a.off_min < -tol || a.off_max > tol)
            printf("  run %d (%s, start line %u, phase %lld): offset %lld .. %lld\n", run, ac.ntsc ? "NTSC" : "PAL",
                   ac.start_line, (long long)ac.phase, (long long)a.off_min, (long long)a.off_max);
        amin = a.off_min < amin ? a.off_min : amin;
        amax = a.off_max > amax ? a.off_max : amax;
        umin = u.off_min < umin ? u.off_min : umin;
        umax = u.off_max > umax ? u.off_max : umax;
    }
    printf("  audio start - frame start over 12 random starts: aligned %lld .. %lld samples, from the stream "
           "start (old) %lld .. %lld\n", (long long)amin, (long long)amax, (long long)umin, (long long)umax);
    CHECK(umax - umin > 960, "the old grid's offset depends on the start (the bug this fixes)");
}

/* Small moves are filtered: an unlocked stretch whose re-lock moves the decoder's frame start
 * by a few lines changes nothing; a real phase jump of the source (an edit) of more
 * than half a frame shows as one repeated slot, nothing lost or doubled; the unlocked start and the
 * give-up */
static void test_araw_relock(void)
{
    align_case_t ac;
    align_res_t a;
    int64_t line = 864;
    static const int64_t shifts[] = { 2, -2, 7, -7 };
    for (unsigned i = 0; i < sizeof(shifts) / sizeof(shifts[0]); i++) {
        printf("araw: decoder unlocked for frames 5-7, its frame start %+lld lines after\n", (long long)shifts[i]);
        memset(&ac, 0, sizeof(ac));
        ac.frames = 14;
        ac.start_line = 300;
        ac.unlock_from = 5;
        ac.unlock_to = 8;
        ac.shift_from = 5;
        ac.shift_pairs = shifts[i] * line;
        run_align(&ac, &a);
        CHECKEQ(a.aligned, 1, "aligned");
        CHECKEQ(a.first_frame, 0, "slot 0 = frame 0");
        CHECK(a.in_order, "frames in order");
        CHECKEQ(a.repeated + a.extra + a.late, 0, "no frame lost or doubled");
        CHECK(a.shown + 1 >= ac.frames - 3, "the locked frames shown");
        /* a start that moved by a few lines is no jump: the audio stays as received */
        CHECKEQ(a.fitted, 0, "nothing resampled");
        CHECK(a.off_min >= -1 && a.off_max <= 1, "the audio stays with its frames");
    }
    printf("araw: the source's phase jumps by 0.6 frames at frame 6 (an edit)\n");
    memset(&ac, 0, sizeof(ac));
    ac.frames = 14;
    ac.start_line = 300;
    ac.shift_from = 6;
    ac.shift_pairs = 375000;   /* 0.6 x 625 x 864 */
    run_align(&ac, &a);
    CHECK(a.in_order, "frames in order");
    CHECKEQ(a.repeated, 1, "one slot repeated (the frame came 0.6 frames late)");
    CHECKEQ(a.extra, 0, "none doubled");
    CHECK(a.late <= 1, "none dropped (but the last one: its slot is past the stop)");
    printf("araw: the decoder unlocked for the first 3 frames\n");
    memset(&ac, 0, sizeof(ac));
    ac.frames = 10;
    ac.start_line = 100;
    ac.unlock_from = 0;
    ac.unlock_to = 3;
    ac.partial_first = 1;
    run_align(&ac, &a);
    CHECKEQ(a.aligned, 1, "aligned on the first locked frames");
    CHECKEQ(a.first_frame, 3, "slot 0 = the first locked frame");
    CHECKEQ(a.lead_frames, 4, "lead-in: the part frame and the 3 unlocked ones");
    CHECK(a.off_min >= -1 && a.off_max <= 1, "audio starts with its frame");
    CHECKEQ(a.repeated + a.extra + a.late, 0, "no repeats / extras");
    printf("araw: never locked within raw_align_max: the grid from the stream start\n");
    memset(&ac, 0, sizeof(ac));
    ac.frames = 10;
    ac.start_line = 100;
    ac.unlock_from = 0;
    ac.unlock_to = 100;
    ac.align_max = 4 * 1920;
    run_align(&ac, &a);
    CHECKEQ(a.aligned, 0, "unaligned");
    CHECKEQ(a.repeated, 0, "the frames that come are shown, no stand-ins for them");
}

/* ------------------------------------------------------------------ repeated source phase jumps */

/* The source's frame timing jumps again and again (a VCR / player stopped and started, an edit):
 * random phases, and ten jumps of +0.42 frame in a row. Every frame is shown, a jump of more than half a
 * frame puts one stand-in in the gap, every slot has a slot's samples, and the audio follows (marvin_afit). acap: extra lines at a field end (the synth); araw: the
 * decoder's frames start that much later. */

#define NJUMP 26
#define JUMP_EVERY 7   /* frames between jumps */

static void jump_plan(int ntsc, int64_t *lines, unsigned seed)
{
    unsigned lpf = ntsc ? 525 : 625;
    uint32_t r = seed;
    for (unsigned j = 0; j < NJUMP; j++) {
        r = r * 1103515245u + 12345u;
        if (j >= 8 && j < 18)
            lines[j] = (int64_t)(lpf * 42 / 100);   /* +0.42 frame, ten times */
        else
            lines[j] = 1 + (int64_t)((r >> 8) % (lpf - 1));
    }
}

typedef struct {
    int64_t off_min, off_max;
    unsigned fresh, lost, slots;
    unsigned skipped;     /* frames received and not shown */
    unsigned worst_seg;   /* most repeats / drops between two jumps */
} jump_res_t;

/* offsets of the fresh slots; frame_sample(n) = sample where frame n starts */
static void jump_eval(const rec_t *r, const marvin_anacap_stats_t *st, int64_t (*frame_sample)(void *, int64_t), void *u,
                      unsigned first_jump_frame, int row_idx, jump_res_t *res)
{
    memset(res, 0, sizeof(*res));
    res->off_min = INT64_MAX;
    res->off_max = INT64_MIN;
    res->slots = r->n;
    int64_t last = -1;
    unsigned seg_lost[NJUMP + 2];
    memset(seg_lost, 0, sizeof(seg_lost));
    for (unsigned k = 0; k < r->n && k < MAXSLOTS; k++) {
        /* the frame is identified by its first field's rows (its position is that field's start; NTSC's
         * first field is the bottom one): row_idx into row_frame, or -1 = row 0's number */
        int64_t n = row_idx < 0 || r->frame_no[k] < 0 ? r->frame_no[k] : (int64_t)(int32_t)r->row_frame[k][row_idx];
        /* (a damaged frame patched from the frame before can read as that frame: a repeat too) */
        if ((r->flags[k] & (MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_BLACK)) || n < 0 || n <= last) {
            int64_t seg = last < (int64_t)first_jump_frame ? 0 : 1 + (last - first_jump_frame) / JUMP_EVERY;
            if (seg > NJUMP)
                seg = NJUMP;
            seg_lost[seg]++;
            continue;
        }
        if (last >= 0 && n > last + 1) {
            /* frames skipped (dropped) */
            res->skipped += (unsigned)(n - last - 1);
            int64_t seg = last < (int64_t)first_jump_frame ? 0 : 1 + (last - first_jump_frame) / JUMP_EVERY;
            seg_lost[seg > NJUMP ? NJUMP : seg] += (unsigned)(n - last - 1);
        }
        last = n;
        res->fresh++;
        int64_t off = (int64_t)r->first_sample[k] - frame_sample(u, n);
        if (getenv("JUMP_DEBUG"))
            printf("    slot %u frame %lld off %lld flags %x\n", k, (long long)n, (long long)off, r->flags[k]);
        res->off_min = off < res->off_min ? off : res->off_min;
        res->off_max = off > res->off_max ? off : res->off_max;
    }
    for (unsigned i = 0; i <= NJUMP; i++) {
        res->lost += seg_lost[i];
        if (seg_lost[i] > res->worst_seg)
            res->worst_seg = seg_lost[i];
    }
    (void)st;
}

static int64_t acap_frame_sample(void *u, int64_t n)
{
    const asyn_t *s = u;
    return n >= 0 && n < 4096 && s->frame_pos[n] ? (int64_t)s->frame_pos[n] - 1 : INT64_MIN / 4;
}

static void jump_check(const char *what, int ntsc, const rec_t *r, const marvin_anacap_stats_t *st, const jump_res_t *jr)
{
    int64_t half = ntsc ? 800 : 960;   /* half a slot, samples (NTSC 800.8) */
    printf("  %s: %u slots, %u fresh, %u repeated / dropped (worst %u between two jumps), audio - frame start %lld .. %lld samples\n",
           what, jr->slots, jr->fresh, jr->lost, jr->worst_seg, (long long)jr->off_min, (long long)jr->off_max);
    CHECK(r->order_ok && r->audio_ok, "jumps: slots in order, 1920 / 8008 per 5 samples each, as sent unless fitted");
    CHECKEQ(st->audio_cuts, r->cuts, "jumps: only the counted cuts break the audio");
    CHECKEQ(st->audio_fill + st->audio_gaps + st->audio_jumps, 0, "jumps: audio continuous");
    /* a jump moves it by up to half a frame; this fast (7 frames apart) they add up, to the cut's limit
     * (0.75 frame) and one more jump before it */
    CHECK(jr->off_min >= -5 * half / 2 && jr->off_max <= 5 * half / 2, "jumps: the audio never runs away");
    CHECKEQ(jr->skipped, 0, "jumps: every frame received is shown");
    CHECK(jr->worst_seg <= 1, "jumps: at most one stand-in per jump");
    CHECK(jr->lost <= NJUMP, "jumps: at most one per jump in all");
    CHECK(jr->fresh + jr->lost + 2 >= jr->slots, "jumps: the other slots show fresh frames");
}

static void test_acap_jumps(int ntsc, unsigned seed)
{
    printf("acap %s: %d source phase jumps\n", ntsc ? "NTSC" : "PAL", NJUMP);
    rec_t r;
    rec_init(&r, ntsc);
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ACAP, ntsc, NULL, NULL);
    asyn_t s;
    asyn_init(&s, ntsc, 0);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    int64_t lines[NJUMP];
    jump_plan(ntsc, lines, seed);
    /* the jumps: extra lines at the end of the first field of frame 5 + 7 j (generator line of that
     * field's start: the stream starts 25 lines before frame 0, fields shift with the lines added) */
    int64_t add = 0;
    unsigned first = 5;
    /* generator line of frame 0's start (its first field's F change) */
    int64_t g0 = ((int64_t)s.fchg[s.g.first_f] - (int64_t)s.start_line + s.lpf) % s.lpf;
    for (unsigned j = 0; j < NJUMP; j++) {
        int64_t f = first + (int64_t)JUMP_EVERY * j;
        s.xl[s.nxl++] = (asyn_ev_t){ g0 + (int64_t)s.lpf * f + add, lines[j], 0 };
        add += lines[j];
    }
    asyn_start(&s);
    int64_t frames = first + (int64_t)JUMP_EVERY * NJUMP + 6;
    asyn_run(&s, (int64_t)((frames + 0.3) * s.lpf * s.ppl) + add * s.ppl);
    asyn_pad(&s);
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    jump_res_t jr;
    /* row_frame holds rows 10, 11, ...: 10 is in the top field, 11 in the bottom one */
    jump_eval(&r, st, acap_frame_sample, &s, first, s.g.first_f == s.g.top_f ? 0 : 1, &jr);
    jump_check("acap", ntsc, &r, st, &jr);
    marvin_anacap_free(c);
}

typedef struct {
    const asyn_t *s;
    const fdec_t *d;
} araw_fs_t;

static int64_t araw_frame_sample(void *u, int64_t n)
{
    const araw_fs_t *a = u;
    if (n < 0 || (unsigned)n >= a->d->njump_frames)
        return INT64_MIN / 4;
    return asyn_first_sample_at(a->s, a->d->start_of[n]);
}

static void test_araw_jumps(int ntsc, unsigned seed, unsigned lag)
{
    printf("araw %s: %d source phase jumps%s\n", ntsc ? "NTSC" : "PAL", NJUMP,
           lag ? " (the decoder's frames 6 late, slots wait for them)" : "");
    rec_t r;
    rec_init(&r, ntsc);
    asyn_t s;
    asyn_init(&s, ntsc, 1);
    fdec_t d;
    fdec_init(&d, &s);
    unsigned first = 5;
    unsigned nf = first + JUMP_EVERY * NJUMP + 8;
    int64_t lines[NJUMP];
    jump_plan(ntsc, lines, seed);
    d.njump_frames = nf;
    d.jump = calloc(nf, sizeof(int64_t));
    d.start_of = calloc(nf, sizeof(int64_t));
    for (unsigned j = 0; j < NJUMP; j++)
        d.jump[first + JUMP_EVERY * j] = lines[j] * s.ppl;
    d.next_start = asyn_raw_frame0(&s);
    d.lag = lag;
    raw_tw_t tw = { &d, 0, 0, 0, lag != 0, 0 };
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ARAW, ntsc, raw_tweak, &tw);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    asyn_start(&s);
    int64_t end = d.next_start;
    for (unsigned n = 0; n + 2 < nf; n++)
        end += d.fp + d.jump[n];
    asyn_run(&s, end + (int64_t)(0.3 * d.fp));
    asyn_pad(&s);
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECKEQ(st->aligned, 1, "aligned");
    araw_fs_t a = { &s, &d };
    jump_res_t jr;
    jump_eval(&r, st, araw_frame_sample, &a, first, -1, &jr);
    jump_check("araw", ntsc, &r, st, &jr);
    marvin_anacap_free(c);
    free(d.frame);
    free(d.jump);
    free(d.start_of);
}

/* One jump, then nothing: the offset is worked off gradually (at most 1 %) down to a sample, and from
 * there on the audio is the source's again, bit for bit. No frame is lost. And a source whose frames are
 * a line short or long (624 / 626 / 524 lines: consoles, trick play): every frame once, no stand-ins, the
 * audio at its own rate. araw's timing (the scheduler and marvin_afit are the same for acap). */
static void run_follow(const char *what, int ntsc, int64_t jump_lines, int64_t every_lines, unsigned lag)
{
    printf("follow: %s\n", what);
    rec_t r;
    rec_init(&r, ntsc);
    asyn_t s;
    asyn_init(&s, ntsc, 1);
    fdec_t d;
    fdec_init(&d, &s);
    unsigned nf = 160;
    d.njump_frames = nf;
    d.jump = calloc(nf, sizeof(int64_t));
    d.start_of = calloc(nf, sizeof(int64_t));
    for (unsigned n = 2; n < nf; n++)
        d.jump[n] = every_lines * s.ppl;
    d.jump[10] += jump_lines * s.ppl;
    d.next_start = asyn_raw_frame0(&s);
    d.lag = lag;
    raw_tw_t tw = { &d, 0, 0, 0, lag != 0, 0 };
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ARAW, ntsc, raw_tweak, &tw);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    asyn_start(&s);
    int64_t end = d.next_start;
    for (unsigned n = 0; n + 2 < nf; n++)
        end += d.fp + d.jump[n];
    asyn_run(&s, end + (int64_t)(0.3 * d.fp));
    asyn_pad(&s);
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    araw_fs_t a = { &s, &d };
    unsigned shown = 0, standin = 0, settled = 0, max_step = 0, late_fit = 0;
    int64_t last = -1, last_off = 0, worst = 0;
    int ok = 1;
    for (unsigned k = 0; k < r.n && k < MAXSLOTS; k++) {
        if (r.flags[k] & (MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_BLACK)) {
            standin++;
            continue;
        }
        ok &= r.frame_no[k] == last + 1;
        last = r.frame_no[k];
        shown++;
        int64_t off = (int64_t)r.first_sample[k] - araw_frame_sample(&a, last);
        if (last > 13 && (off - last_off > 25 || last_off - off > 25))
            max_step++;
        last_off = off;
        if (last > 50 && every_lines && (off > worst || -off > worst))
            worst = off < 0 ? -off : off;
        if (!settled && last > 12 && off >= -2 && off <= 2)
            settled = (unsigned)last;
        if (settled && last > settled + 5 && (r.flags[k] & MARVIN_ANACAP_A_FITTED))
            late_fit++;
    }
    printf("  %u frames shown, %u stand-ins, within 2 samples from frame %u on, %llu fitted, largest offset %.0f, worst "
           "while following %lld\n", shown, standin, settled, (unsigned long long)st->audio_fitted, st->av_offset_max,
           (long long)worst);
    CHECK(ok && shown + 3 >= nf, "every frame once, in order");
    CHECK(r.order_ok && r.audio_ok && !r.cuts, "a slot's samples each, continuous");
    CHECKEQ(st->frames_extra + st->frames_late, 0, "none dropped");
    if (every_lines) {
        CHECKEQ(standin, 0, "off-length frames: no stand-ins");
        CHECK(worst <= 60, "off-length frames: the audio follows");
    } else {
        CHECKEQ(standin, 2 * jump_lines > (int64_t)s.lpf ? 1 : 0, "a gap of more than half a frame: one stand-in");
        CHECKEQ(max_step, 0, "worked off at 1 % at most");
        CHECK(settled > 0 && settled < 100, "back in sync within 4 s");
        CHECKEQ(late_fit, 0, "then as received again");
    }
    marvin_anacap_free(c);
    free(d.frame);
    free(d.jump);
    free(d.start_of);
}

static void test_follow(void)
{
    run_follow("PAL, a jump of 0.4 frame", 0, 250, 0, 0);
    run_follow("PAL, a jump of 0.7 frame", 0, 437, 0, 6);
    run_follow("NTSC, a jump of 0.4 frame", 1, 210, 0, 0);
    run_follow("PAL, 624 lines a frame", 0, 0, -1, 0);
    run_follow("PAL, 626 lines a frame", 0, 0, 1, 0);
    run_follow("NTSC, 524 lines a frame", 1, 0, -1, 0);
    run_follow("PAL, 610 lines a frame (trick play)", 0, 0, -15, 0);
}

/* araw with a hold too small: records before the phase go as they came (counted) */
static void test_araw_hold_limit(void)
{
    rec_t r;
    rec_init(&r, 0);
    asyn_t s;
    asyn_init(&s, 0, 1);
    s.raw_c_first = 1;
    fdec_t d;
    fdec_init(&d, &s);
    raw_tw_t tw = { &d, 0, 864 * 2, 0, 0, 0 };
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ARAW, 0, raw_tweak, &tw);
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    asyn_start(&s);
    asyn_run(&s, pal_pairs(3.2));
    marvin_anacap_finish(c);
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c);
    CHECK(st->raw_unknown > 0, "hold limit: records sent as they came, counted");
    CHECKEQ(r.raw_bytes, s.rec_ctr * 864, "every byte still sent");
    marvin_anacap_free(c);
    free(d.frame);
}

/* the resampler: a tone keeps its shape and level at the rates used, blocks join without a step */
static void test_afit_resample(void)
{
    enum { N = 1920, B = 20 };
    static int16_t in[2 * (B + 2) * 2100], out[2 * N * B];
    static const double freq[] = { 997, 10007, 15013 };
    size_t len = sizeof(in) / 4;
    for (unsigned q = 0; q < 3; q++) {
        double w = 2 * 3.14159265358979323846 * freq[q] / 48000;
        for (size_t i = 0; i < len; i++) {
            in[2 * i] = (int16_t)lrint(20000 * sin(w * (double)i));
            in[2 * i + 1] = (int16_t)-in[2 * i];
        }
        double err = 0;
        size_t at = 1000;
        for (unsigned b = 0; b < B; b++) {
            unsigned c = N + (b < 5 ? 4 * b : b < 15 ? 19 : 0) - (b == 17 ? 96 : 0);
            marvin_afit_resample(in, len, at, c, out + 2 * N * b, N);
            for (unsigned i = 0; i < N; i++) {
                double want = 20000 * sin(w * ((double)at + (double)i * c / N));
                double d = out[2 * (N * b + i)] - want;
                err += d * d;
            }
            if (c == N)
                CHECK(!memcmp(out + 2 * N * b, in + 2 * at, N * 4), "nothing to do: bit for bit");
            at += c;
        }
        double snr = 10 * log10(20000.0 * 20000 / 2 / (err / (N * B)));
        printf("resampler, %.0f Hz: %.1f dB\n", freq[q], snr);
        CHECK(snr > 80, "the tone as it was");
    }
}

/* ------------------------------------------------------------------ coder control */

static void test_coder_policy(void)
{
    rec_t r;
    rec_init(&r, 0);
    raw_tw_t tw = { NULL, 1, 0, 0, 0, 0 };
    marvin_anacap_t *c = mk(&r, MARVIN_ANACAP_ARAW, 0, raw_tweak, &tw);
    uint8_t reg = 0;
    CHECKEQ(marvin_anacap_coder_poll(c, 0.1, &reg), 0, "no phase yet, < 0.5 s: nothing");
    asyn_t s;
    asyn_init(&s, 0, 1);
    s.raw_c_first = 1;
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    asyn_start(&s);
    asyn_run(&s, pal_pairs(0.05));
    marvin_anacap_poll(c, 1000);  /* the session's tick: the decompressor's part batch goes through */
    CHECKEQ(marvin_anacap_coder_poll(c, 0.2, &reg), 1, "phase known: write");
    CHECKEQ(reg, 0x0b, "2a = level 3, PAL, Y 2nd byte");
    marvin_anacap_coder_written(c, reg, 0.2);
    CHECKEQ(marvin_anacap_coder_poll(c, 0.3, &reg), 0, "written: nothing more");
    marvin_anacap_free(c);

    /* no phase (no sync tips): after 0.5 s on with Y taken as the 1st byte */
    rec_init(&r, 0);
    c = mk(&r, MARVIN_ANACAP_ARAW, 0, raw_tweak, &tw);
    CHECKEQ(marvin_anacap_coder_poll(c, 0.6, &reg), 1, "0.5 s without a phase: on");
    CHECKEQ(reg, 0x03, "2a = level 3, lane bit 0");
    marvin_anacap_coder_written(c, reg, 0.6);
    asyn_init(&s, 1, 1);
    s.raw_c_first = 1;
    s.on_record = to_record;
    s.on_audio = to_audio;
    s.user = c;
    asyn_start(&s);
    asyn_run(&s, ntsc_pairs(0.05));
    marvin_anacap_poll(c, 2000);
    /* marvin_anacap is PAL here, the stream NTSC: the phase detector only needs the tips */
    CHECKEQ(marvin_anacap_coder_poll(c, 0.7, &reg), 1, "the phase shows up later: rewritten");
    CHECKEQ(reg, 0x0b, "lane bit set");
    marvin_anacap_coder_level(c, 0);
    CHECKEQ(marvin_anacap_coder_poll(c, 0.8, &reg), 0, "level 0: never");
    marvin_anacap_free(c);

    /* composite (one lane, image 3d b5): on at once, no phase; an image without b5: never */
    rec_init(&r, 0);
    c = mk(&r, MARVIN_ANACAP_ARAW, 0, raw_tweak, &tw);
    marvin_anacap_coder_lanes(c, marvin_acap_coder_lanes(0, MARVIN_ACAP_3D_CODER_ONE_LANE | 0x02));
    CHECKEQ(marvin_anacap_coder_poll(c, 0.0, &reg), 1, "one lane: on at the start");
    CHECKEQ(reg, 0x03, "2a = level 3, PAL");
    marvin_anacap_coder_written(c, reg, 0.0);
    CHECKEQ(marvin_anacap_coder_poll(c, 0.6, &reg), 0, "one lane: written once");
    marvin_anacap_coder_lanes(c, marvin_acap_coder_lanes(0, 0x02));
    CHECKEQ(marvin_acap_coder_lanes(0, 0x02), 0, "composite, image without 3d b5: 0 lanes");
    CHECKEQ(marvin_acap_coder_lanes(1, 0x02), 2, "S-Video: 2 lanes");
    marvin_anacap_free(c);
    rec_init(&r, 0);
    c = mk(&r, MARVIN_ANACAP_ARAW, 0, raw_tweak, &tw);
    marvin_anacap_coder_lanes(c, 0);
    CHECKEQ(marvin_anacap_coder_poll(c, 0.6, &reg), 0, "0 lanes: never on");
    marvin_anacap_free(c);
}

/* ------------------------------------------------------------------ swdec adapter */

static int fk_pulled;
static mcd_decoder_t *fk_create(const mcd_config_t *cfg)
{
    (void)cfg;
    return (mcd_decoder_t *)(uintptr_t)0x1000;
}
static void fk_destroy(mcd_decoder_t *d)
{
    (void)d;
}
static uint64_t fk_bytes;
static int fk_push(mcd_decoder_t *d, const uint8_t *data, size_t len)
{
    (void)d;
    (void)data;
    fk_bytes += len;
    return 0;
}
static uint8_t fk_frame[720 * 2 * 576];
static int fk_pull(mcd_decoder_t *d, mcd_frame_t *out)
{
    (void)d;
    if (fk_pulled)
        return 0;
    fk_pulled = 1;
    out->width = 720;
    out->height = 576;
    static uint8_t stale[576];
    stale[3] = 1;
    /* coasted (NO_VLOCK) is a picture; unlocked is RF_NO_VLOCK; partial brings its stale rows */
    out->flags = MCD_FRAME_REPEATED | MCD_FRAME_NO_VLOCK | MCD_FRAME_UNLOCKED | MCD_FRAME_PARTIAL;
    out->yuyv = fk_frame;
    out->pair_pos = 12345;
    out->stale = stale;
    return 1;
}

static void test_swdec_adapter(void)
{
    marvin_swdec_t lib;
    memset(&lib, 0, sizeof(lib));
    lib.create = fk_create;
    lib.destroy = fk_destroy;
    lib.push = fk_push;
    lib.pull_frame = fk_pull;
    marvin_anacap_swdec_t sd;
    mcd_config_t mc;
    memset(&mc, 0, sizeof(mc));
    CHECKEQ(marvin_anacap_swdec_open(&sd, &lib, &mc), 0, "open");
    marvin_anacap_decoder_t d = marvin_anacap_swdec_decoder(&sd);
    uint8_t b[10] = { 0 };
    CHECKEQ(d.push(d.ctx, b, 10), 0, "push");
    CHECKEQ(fk_bytes, 10, "bytes");
    marvin_anacap_rawframe_t f;
    CHECKEQ(d.pull(d.ctx, &f), 1, "pull");
    CHECKEQ(f.pair_pos, 12345, "pair_pos");
    CHECKEQ(f.yuyv, 1, "YUY2");
    CHECKEQ(f.flags, MARVIN_ANACAP_RF_REPEATED | MARVIN_ANACAP_RF_NO_VLOCK, "flags");
    CHECK(f.stale != NULL && f.stale[3] == 1, "stale rows");
    CHECKEQ(d.pull(d.ctx, &f), 0, "none");
    d.drain(d.ctx);
    marvin_anacap_swdec_close(&sd);
}

/* ------------------------------------------------------------------ dump writer */

static int write_dump(int argc, char **argv)
{
    const char *path = argv[2];
    int raw = argc > 3 && !strcmp(argv[3], "araw");
    int ntsc = argc > 4 && !strcmp(argv[4], "ntsc");
    double secs = argc > 5 ? atof(argv[5]) : 4.0;
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        return 2;
    }
    asyn_t s;
    asyn_init(&s, ntsc, raw);
    s.on_packet = asyn_dump_packet;
    s.user = f;
    if (raw) {
        s.coded = 1;
        s.raw_c_first = 1;
        s.fl[s.nfl++] = (asyn_ev_t){ 20000, 0, MARVIN_ACAP_LINE_SLIP };
        s.fl[s.nfl++] = (asyn_ev_t){ 30000, 0, MARVIN_ACAP_LINE_LONG };
        s.clk[s.nclk++] = 40000;
    } else {
        /* 3 LONG lines, one CLK record, a 1-frame sync loss, a lost packet */
        s.fl[s.nfl++] = (asyn_ev_t){ 25 + 625 * 3 + 50, 0, MARVIN_ACAP_LINE_LONG };
        s.fl[s.nfl++] = (asyn_ev_t){ 25 + 625 * 7 + 50, 0, MARVIN_ACAP_LINE_LONG };
        s.fl[s.nfl++] = (asyn_ev_t){ 25 + 625 * 7 + 400, 0, MARVIN_ACAP_LINE_LONG };
        s.clk[s.nclk++] = 25 + 625 * 12 + 3;
        s.sl[s.nsl++] = (asyn_ev_t){ 25 + 625 * 20, 625, 0 };
    }
    s.lose_pkt[s.nlose++] = 5000;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(secs * 13500000.0));
    asyn_pad(&s);
    fclose(f);
    printf("wrote %s: %llu packets, %llu records, %llu samples\n", path, (unsigned long long)s.packets,
           (unsigned long long)s.records, (unsigned long long)s.samples);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "--write-dump"))
        return write_dump(argc, argv);
    test_acap_clean(0, 0);
    test_acap_clean(1, 1);              /* NTSC, decoder not locked */
    test_acap_flags();
    test_acap_policy();
    test_acap_losses(0);
    test_acap_losses(1);
    test_acap_audio_path();
    test_acap_sync_loss();
    test_acap_vcr_fields();
    test_acap_vsync_loss(0);
    test_acap_vsync_loss(1);
    test_acap_vsync_noise(0);
    test_acap_vsync_noise(1);
    test_acap_offspeed();
    test_acap_edges(0, 1, 180, 0.3);    /* stop in the first field (was: the last slot repeated) */
    test_acap_edges(0, 1, 400, 0.01);   /* start in the second field, stop in the blanking */
    test_acap_edges(1, 1, 150, 0.4);
    test_acap_edges(0, 0, 180, 0.7);    /* unaligned; stop in the second field */
    test_acap_edges_novideo_start();
    test_araw();
    run_stop_cut(MARVIN_ANACAP_ARAW, 40);
    run_stop_cut(MARVIN_ANACAP_ARAW, 400);
    run_stop_cut(MARVIN_ANACAP_ACAP, 40);
    test_araw_phase();
    test_araw_relock();
    test_acap_jumps(0, 7);
    test_acap_jumps(1, 7);
    test_araw_jumps(0, 7, 0);
    test_araw_jumps(1, 7, 0);
    test_araw_jumps(0, 7, 6);
    test_follow();
    test_afit_resample();
    test_araw_hold_limit();
    test_coder_policy();
    test_swdec_adapter();
    if (g_failures) {
        printf("test_marvin_anacap: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_anacap: all passed\n");
    return 0;
}
