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

/* acap_packets: reads a packet file as the HDL simulation writes it ("P <ep 2|6> <cycle> <1024 hex
 * digits>" per USB packet, "A <cycle> <128 hex digits>" per audio packet of EP 0x81 (the CPU route; on the
 * direct route they are in the P 6 packets), "N" = new stream session; raw-dump-packets.py, in the git history, makes one from a
 * fw-acap-capture --raw dump) and prints what marvin_acap reconstructs from it (fpga/sim/run_acap.sh).
 * Not a ctest: the HDL benches' checker. Options before the path: --ntsc, --line-len N, --max-bad N,
 * --raw-pairs N, --line-pairs N (2-D reference distance of coded raw records), --design N (2 acap,
 * 4 araw), --diag (the acap_diag trailers through marvin_acapdiag), --raw-out FILE (every raw record,
 * decoded: "rec flags hex"). Coded raw records are also re-encoded with the reference encoder
 * (marvin_acap_code_raw, from the decoded bytes and the decoder's own reference) and compared with
 * the FPGA's bytes: any difference is an error (bit-exactness of the HDL coder); coded lines (coder A)
 * likewise with marvin_acapline_encode. --trace-out FILE:
 * the reference encoder's per-sample values of each coded record ("R", then "lane x p k z" per
 * sample, lane 0 first), as tb_acap's +ctrace writes them from the HDL (compare_ctrace.py).
 * The ctest cases of marvin_acap are in test_marvin_acap.c. */

#include "marvin_acap.h"
#include "marvin_acapdiag.h"
#include "marvin_acapline.h"
#include "marvin_ajoin.h"
#include "marvin_codec.h"
#include "marvin_fpkt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned total_lines, ppl;
    unsigned fchg[2];          /* frame line whose EAV makes F = 0 / F = 1 */
} raster_t;

static const raster_t PAL = { 625, 864, { 1, 313 } };
static const raster_t NTSC = { 525, 858, { 4, 266 } };

/* the image's generator: byte s of the active part of frame line fl (1-based) in frame fc */
static uint8_t pattern(uint64_t fc, unsigned fl, unsigned s)
{
    return (uint8_t)(1 + (fc + 3u * (fl - 1) + s) % 254);
}

/* frame line of row r under the geometry */
static unsigned row_line(const marvin_acap_config_t *c, const raster_t *r, unsigned row)
{
    unsigned F = (row & 1) ? (c->top_f ^ 1) : c->top_f;
    unsigned li = c->field_first[F] + row / 2;
    return li + r->fchg[F];
}

#define FH_SIZE 8192
static FILE *g_trace_out; /* --trace-out: per-sample encoder trace of every coded record */
static unsigned g_design = MARVIN_FPKT_DESIGN_ACAP; /* --design: 2 acap, 4 araw */
typedef struct {
    marvin_acap_config_t cfg;
    const raster_t *r;
    unsigned frames_pattern, frames_checked;
    uint64_t audio_zero;
    marvin_acap_t *a;
    marvin_ajoin_t *j;
    /* coded lines (coder A) */
    uint64_t lcoded, lexact, lmismatch, lbad, lbytes;
    unsigned lmin, lmax;
    /* coded raw records: the record being parsed, our own lane-0 history, results */
    const uint8_t *rec;
    unsigned rec_len;
    uint8_t yh[FH_SIZE];
    uint64_t yh_from, yh_end;
    FILE *raw_out, *trace_out;
    unsigned trace_lane;
    uint64_t forced, coded, coded_2d, coded_bytes, coded_raw_bytes, exact, mismatch, badcode, blocks, raw_blocks;
} file_recv_t;

/* a coded line: decoded, and coded again by the reference encoder: the FPGA's bytes */
static void line_check(file_recv_t *fr, const uint8_t *p, unsigned len)
{
    static uint8_t line[MARVIN_ACAPLINE_MAX], out[MARVIN_ACAPLINE_BOUND(MARVIN_ACAPLINE_MAX)];
    unsigned n = fr->cfg.line_len, plen = len - MARVIN_ACAP_HEADER - (p[5] & MARVIN_ACAP_5_DIAG ? MARVIN_ACAP_DIAG_TRAILER : 0);
    size_t ol = 0;
    fr->lcoded++;
    fr->lbytes += plen;
    if (!fr->lmin || plen < fr->lmin)
        fr->lmin = plen;
    if (plen > fr->lmax)
        fr->lmax = plen;
    int rc = marvin_acapline_decode(p + MARVIN_ACAP_HEADER, plen, line, n);
    if (rc != MARVIN_ACAPLINE_OK) {
        if (fr->lbad++ < 5)
            printf("coded line at sample %u: not decodable (%d), %u bytes\n", p[3] | p[4] << 8, rc, plen);
        return;
    }
    if (marvin_acapline_encode(line, n, out, sizeof(out), &ol) == MARVIN_ACAPLINE_OK && ol == plen &&
        !memcmp(out, p + MARVIN_ACAP_HEADER, plen)) {
        fr->lexact++;
        return;
    }
    if (fr->lmismatch++ < 5) {
        size_t k = 0;
        while (k < ol && k < plen && out[k] == p[MARVIN_ACAP_HEADER + k])
            k++;
        printf("coded line at sample %u: reference %zu bytes, FPGA %u, first difference at byte %zu\n",
               p[3] | p[4] << 8, ol, plen, k);
    }
}

static void file_on_record(void *user, const uint8_t *p, unsigned len, uint64_t index)
{
    file_recv_t *fr = user;
    fr->rec = p;
    fr->rec_len = len;
    if (len >= MARVIN_ACAP_HEADER + (p[5] & MARVIN_ACAP_5_DIAG ? MARVIN_ACAP_DIAG_TRAILER : 0u) && (p[5] & MARVIN_ACAP_5_CODED) &&
        (p[0] & (MARVIN_ACAP_H_PAYLOAD | MARVIN_ACAP_H_RAW)) == MARVIN_ACAP_H_PAYLOAD)
        line_check(fr, p, len);
    marvin_acap_on_record(fr->a, p, len, index);
}

static void file_on_samples(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    marvin_acap_on_audio(((file_recv_t *)user)->a, first, pcm, n);
}

/* counts raw blocks of a lane body: re-decoding is not needed, the encoder trace says it */
static void blk_cb(void *user, const marvin_codec_trace *t)
{
    file_recv_t *fr = user;
    if (fr->trace_out)
        fprintf(fr->trace_out, "%u %u %d %u %u\n", fr->trace_lane, t->x, t->p, t->k, t->z);
    if (t->i % 32 == 0) {
        fr->blocks++;
        fr->raw_blocks += (unsigned)t->block_raw;
    }
}

static void file_on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    file_recv_t *fr = user;
    if (fr->raw_out) {
        fprintf(fr->raw_out, "%llu %x ", (unsigned long long)rec, flags);
        for (unsigned i = 0; i < len; i++)
            fprintf(fr->raw_out, "%02x", data[i]);
        fputc('\n', fr->raw_out);
    }
    if (!(flags & MARVIN_ACAP_RAW_CODED) || !fr->rec)
        return;
    static uint8_t vpo[2 * MARVIN_CODEC_MAX_N];
    if ((flags & MARVIN_ACAP_RAW_SWAPPED) && len <= sizeof vpo) {
        /* marvin_acap put Y first: back to VPO order, as the FPGA coded it */
        for (unsigned i = 0; i + 1 < len; i += 2) {
            vpo[i] = data[i + 1];
            vpo[i + 1] = data[i];
        }
        data = vpo;
    }
    const uint8_t *cp = fr->rec + MARVIN_ACAP_HEADER;
    unsigned clen = fr->rec_len - MARVIN_ACAP_HEADER;
    marvin_acap_code_cfg_t c;
    unsigned n, rl;
    fr->coded++;
    fr->coded_bytes += clen;
    fr->coded_raw_bytes += len;
    if (marvin_acap_laneset_peek(cp, clen, &c, &n, &rl) != 0 || rl != len) {
        fr->mismatch++;
        return;
    }
    unsigned two = c.pred1 != MARVIN_ACAP_LANE_NONE;
    uint64_t pos = rec * n;
    const uint8_t *ref = NULL;
    static uint8_t refb[MARVIN_CODEC_MAX_N];
    if (marvin_codec_pred_is_2d(c.pred0) == 1) {
        fr->coded_2d++;
        uint64_t st = pos - fr->cfg.pairs_per_line;
        if (pos >= fr->cfg.pairs_per_line && st >= fr->yh_from && st + n <= fr->yh_end) {
            for (unsigned i = 0; i < n; i++)
                refb[i] = fr->yh[(st + i) % FH_SIZE];
            ref = refb;
        }
    }
    if (flags & MARVIN_ACAP_RAW_BADCODE) {
        fr->badcode++;
    } else {
        static uint8_t out[3 * MARVIN_CODEC_MAX_N];
        size_t ol = 0;
        int rc = marvin_acap_code_raw(&c, data, len, ref, out, sizeof out, &ol);
        if (!(rc == 0 && ol == clen && memcmp(out, cp, clen) == 0)) {
            c.force_raw = 1;   /* the escape-only step: every block raw (not in the header) */
            rc = marvin_acap_code_raw(&c, data, len, ref, out, sizeof out, &ol);
            if (!(rc == 0 && ol == clen && memcmp(out, cp, clen) == 0))
                c.force_raw = 0;
        }
        if (rc == 0 && ol == clen && memcmp(out, cp, clen) == 0) {
            fr->exact++;
            fr->forced += c.force_raw;
        } else {
            if (fr->mismatch < 5) {
                size_t k = 0;
                while (k < ol && k < clen && out[k] == cp[k])
                    k++;
                printf("coded record %llu: reference %zu bytes (rc %d), FPGA %u bytes, first difference "
                       "at byte %zu (pred %u/%u)\n", (unsigned long long)rec, ol, rc, clen, k, c.pred0, c.pred1);
            }
            fr->mismatch++;
        }
        /* raw-block statistics per lane */
        uint8_t lane[MARVIN_CODEC_MAX_N];
        if (fr->trace_out)
            fprintf(fr->trace_out, "R\n");
        for (unsigned l = 0; l <= two; l++) {
            fr->trace_lane = l;
            for (unsigned i = 0; i < n; i++)
                lane[i] = two ? data[2 * i + (l ^ c.swap)] : data[i];
            unsigned pred = l ? c.pred1 : c.pred0;
            marvin_codec_cfg cc = {(uint8_t)pred, (uint8_t)(c.force_raw ? MARVIN_CODEC_ENC_FORCE_RAW : 0),
                                (uint8_t)c.block_code};
            size_t bl;
            marvin_codec_encode_body(&cc, lane, n, l ? NULL : ref, out, sizeof out, &bl, blk_cb, fr);
        }
    }
    /* own history (as the host's), positions in pairs */
    if (pos != fr->yh_end || (flags & MARVIN_ACAP_RAW_BADCODE))
        fr->yh_from = pos;
    for (unsigned i = 0; i < n; i++)
        fr->yh[(pos + i) % FH_SIZE] = two ? data[2 * i + c.swap] : data[i];
    fr->yh_end = pos + n;
    if (flags & MARVIN_ACAP_RAW_BADCODE)
        fr->yh_from = fr->yh_end;
}

static void file_on_frame(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len, unsigned h,
                          unsigned flags, const marvin_acap_frame_info_t *info)
{
    (void)info;
    (void)slot;
    file_recv_t *fr = user;
    if (flags & (MARVIN_ACAP_FRAME_REPEATED | MARVIN_ACAP_FRAME_BLACK))
        return;
    fr->frames_checked++;
    /* frame counter from row 0 byte 0, then the whole frame */
    unsigned fl0 = row_line(&fr->cfg, fr->r, 0);
    unsigned fc = (unsigned)(((int)frame[0] - 1 - 3 * (int)(fl0 - 1)) % 254 + 254 * 8) % 254;
    for (unsigned row = 0; row < h; row++) {
        unsigned fl = row_line(&fr->cfg, fr->r, row);
        for (unsigned s = 0; s < line_len; s++)
            if (frame[(size_t)row * line_len + s] != pattern(fc, fl, s))
                return;
    }
    fr->frames_pattern++;
}

static void file_on_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    (void)first;
    file_recv_t *fr = user;
    for (unsigned i = 0; i < 2 * n; i++)
        if (pcm[i] == 0)
            fr->audio_zero++;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

#define U(x) ((unsigned long long)(x))

static void print_session(unsigned n, const marvin_fpkt_stats_t *fs, const marvin_acap_stats_t *s, const file_recv_t *fr)
{
    const marvin_fpkt_stream_stats_t *v = &fs->stream[3];
    printf("session %u:\n", n);
    printf("  fpkt: packets %llu lost %llu dropped %llu records %llu pad %llu framing %llu broken %llu; "
           "crc errors %llu, bad headers %llu\n",
           U(v->packets), U(v->lost), U(v->dropped), U(v->records), U(v->pad_bytes), U(v->framing_errors),
           U(v->broken_records), U(fs->crc_errors[0] + fs->crc_errors[1]), U(fs->bad_headers));
    const marvin_ajoin_stats_t *js = marvin_ajoin_stats(fr->j);
    printf("  records %llu malformed %llu unknown %llu missing (line gaps) %llu\n", U(s->records),
           U(s->malformed), U(js->unknown), U(s->records_missing));
    printf("  audio packets %llu malformed %llu stray %llu; samples lost %llu in %llu gaps, late %llu; not-ready %llu "
           "invalid %llu lost-flag %llu; most records waiting %u\n", U(js->packets), U(js->malformed), U(js->stray),
           U(js->lost_samples), U(js->lost_runs), U(js->late_samples), U(js->not_ready), U(js->invalid),
           U(js->lost_flag), js->held_max);
    if (fr->lcoded)
        printf("  coded lines %llu: %llu bytes (%.3fx, %u..%u a line); re-encoded bit-exact %llu, MISMATCH %llu, "
               "not decodable %llu\n", U(fr->lcoded), U(fr->lbytes),
               (double)fr->lcoded * fr->cfg.line_len / (double)fr->lbytes, fr->lmin, fr->lmax, U(fr->lexact),
               U(fr->lmismatch), U(fr->lbad));
    printf("  lines ok %llu flagged %llu (short %llu long %llu noeav %llu prot %llu fvchg %llu timeout %llu "
           "lost %llu) vdrop %llu stubs %llu synth %llu resync %llu outside %llu unplaced %llu duplicate "
           "%llu late %llu\n",
           U(s->lines_ok), U(s->lines_flagged), U(s->line_flag[0]), U(s->line_flag[1]), U(s->line_flag[2]),
           U(s->line_flag[3]), U(s->line_flag[4]), U(s->line_flag[5]), U(s->line_flag[6]), U(s->lines_vdrop),
           U(s->stubs), U(s->synth), U(s->resyncs), U(s->lines_outside), U(s->lines_unplaced),
           U(s->lines_duplicate), U(s->lines_late));
    printf("  field starts %llu inferred %llu parity %llu\n", U(s->field_starts), U(s->fields_inferred),
           U(s->field_parity));
    printf("  frames %llu good %llu flagged %llu incomplete %llu rejected %llu extra %llu late %llu "
           "unplaced %llu unemitted %llu\n",
           U(s->frames), U(s->frames_good), U(s->frames_flagged), U(s->frames_incomplete),
           U(s->frames_rejected), U(s->frames_extra), U(s->frames_late), U(s->frames_unplaced),
           U(s->frames_unemitted));
    printf("  slots %llu good %llu damaged %llu repeated %llu black %llu (no video %llu); good frames "
           "matching the test pattern %u of %u\n",
           U(s->slots), U(s->slots_good), U(s->slots_damaged), U(s->slots_repeated), U(s->slots_black),
           U(s->slots_novideo), fr->frames_pattern, fr->frames_checked);
    printf("  audio samples %llu received %llu gaps %llu fill %llu jumps %llu "
           "zero values %llu\n",
           U(s->audio_samples), U(s->audio_received), U(s->audio_gaps), U(s->audio_fill), U(s->audio_jumps),
           U(fr->audio_zero));
    printf("  raw records %llu bytes %llu decimated %llu gaps %llu lost %llu cut %llu; Y/C phase %d (changes %llu, "
           "records while unknown %llu)\n", U(s->raw_records), U(s->raw_bytes), U(s->raw_decimated),
           U(s->raw_gaps), U(s->raw_lost), U(s->raw_vdrop), marvin_acap_raw_phase(fr->a), U(s->raw_phase_changes),
           U(s->raw_phase_unknown));
    if (s->raw_coded)
        printf("  coded raw records %llu (2-D %llu, noref %llu, badcode %llu): %llu coded bytes for %llu raw "
               "(ratio %.3f, %.3f bits per sample incl. headers); re-encoded bit-exact %llu (escape-only %llu), "
               "MISMATCH %llu; blocks %llu, raw blocks %llu\n",
               U(s->raw_coded), U(s->raw_coded_2d), U(s->raw_noref), U(s->raw_badcode), U(fr->coded_bytes),
               U(fr->coded_raw_bytes), fr->coded_bytes ? (double)fr->coded_raw_bytes / (double)fr->coded_bytes : 0.0,
               fr->coded_raw_bytes ? 8.0 * (double)fr->coded_bytes / (double)fr->coded_raw_bytes : 0.0,
               U(fr->exact), U(fr->forced), U(fr->mismatch), U(fr->blocks), U(fr->raw_blocks));
}

/* Reads a packet file; returns the number of parse errors. good_slots (may be NULL) receives the
 * last session's good slots. */
static unsigned run_packets_file(FILE *fp, const marvin_acap_config_t *base, const raster_t *r, int verbose,
                                 uint64_t *good_slots, FILE *raw_out)
{
    static char line[4096];
    unsigned errors = 0, session = 0, lineno = 0;
    static file_recv_t fr;
    marvin_fpkt_t *f = NULL;
    for (;;) {
        int eof = !fgets(line, sizeof(line), fp);
        lineno++;
        int newsess = !eof && line[0] == 'N';
        if ((eof || newsess) && f) {
            marvin_fpkt_flush(f);
            marvin_ajoin_flush(fr.j);
            marvin_acap_flush(fr.a);
            if (verbose)
                print_session(session, marvin_fpkt_stats(f), marvin_acap_stats(fr.a), &fr);
            if (good_slots)
                *good_slots = marvin_acap_stats(fr.a)->slots_good;
            errors += (unsigned)fr.mismatch + (unsigned)marvin_acap_stats(fr.a)->raw_badcode + (unsigned)fr.lmismatch +
                      (unsigned)fr.lbad + (unsigned)marvin_ajoin_stats(fr.j)->malformed;
            marvin_fpkt_free(f);
            marvin_ajoin_free(fr.j);
            marvin_acap_free(fr.a);
            f = NULL;
            session++;
        }
        if (eof)
            break;
        if (line[0] != 'P' && line[0] != 'A')
            continue;
        if (!f) {
            memset(&fr, 0, sizeof(fr));
            fr.cfg = *base;
            fr.r = r;
            fr.cfg.on_frame = file_on_frame;
            fr.cfg.on_audio = file_on_audio;
            fr.cfg.on_raw = file_on_raw;
            fr.cfg.user = &fr;
            fr.raw_out = raw_out;
            fr.trace_out = g_trace_out;
            if (raw_out && session)
                fprintf(raw_out, "N\n");
            fr.a = marvin_acap_new(&fr.cfg);
            marvin_ajoin_config_t jc;
            memset(&jc, 0, sizeof(jc));
            jc.on_record = file_on_record;
            jc.on_audio = file_on_samples;
            jc.user = &fr;
            fr.j = marvin_ajoin_new(&jc);
            if (!fr.a || !fr.j) {
                printf("bad geometry\n");
                return errors + 1;
            }
            marvin_fpkt_config_t fc = { g_design, 2, 4096, 1000, marvin_ajoin_on_record, fr.j };
            f = marvin_fpkt_new(&fc);
        }
        unsigned ep = 2, psize = line[0] == 'A' ? MARVIN_AJOIN_PACKET : MARVIN_FPKT_SIZE;
        unsigned long long cycle;
        int pos = 0;
        if (line[0] == 'A' ? sscanf(line, "A %llu %n", &cycle, &pos) != 1
                           : sscanf(line, "P %u %llu %n", &ep, &cycle, &pos) != 2 || (ep != 2 && ep != 6)) {
            printf("line %u: bad packet line\n", lineno);
            errors++;
            continue;
        }
        uint8_t pkt[MARVIN_FPKT_SIZE];
        const char *h = line + pos;
        int ok = 1;
        for (unsigned i = 0; i < psize && ok; i++) {
            int hi = hexval(h[2 * i]), lo = hi < 0 ? -1 : hexval(h[2 * i + 1]);
            if (hi < 0 || lo < 0)
                ok = 0;
            else
                pkt[i] = (uint8_t)(hi << 4 | lo);
        }
        if (!ok) {
            printf("line %u: bad hex\n", lineno);
            errors++;
            continue;
        }
        marvin_ajoin_feed(fr.j, f, line[0] == 'A' ? MARVIN_AJOIN_EP_AUDIO : ep == 6, pkt, psize, cycle / 48000);
    }
    return errors;
}

/* --diag: the acap_diag trailers into marvin_acapdiag (the bench's packets) */
static marvin_acapdiag_stats_t g_dg;
static int g_dg_on;
static void file_on_diag(void *user, const uint8_t *rec, unsigned len, const uint8_t *tr)
{
    (void)user;
    marvin_acapdiag_feed(&g_dg, rec, len, tr);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s [options] packets.txt (see the header of this file)\n", argv[0]);
        return 2;
    }
    marvin_acap_config_t c;
    marvin_acap_config_pal(&c);
    const raster_t *r = &PAL;
    FILE *raw_out = NULL;
    int i = 1;
    for (; i < argc - 1; i++) {
        if (!strcmp(argv[i], "--ntsc")) {
            unsigned ll = c.line_len, mb = c.max_bad_rows, rp = c.raw_pairs, lp = c.pairs_per_line;
            marvin_acap_config_ntsc(&c);
            c.line_len = ll;
            c.max_bad_rows = mb;
            c.raw_pairs = rp;
            if (lp != 864)
                c.pairs_per_line = lp;
            r = &NTSC;
        } else if (!strcmp(argv[i], "--line-len") && i + 1 < argc - 1) {
            c.line_len = (unsigned)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--max-bad") && i + 1 < argc - 1) {
            c.max_bad_rows = (unsigned)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--raw-pairs") && i + 1 < argc - 1) {
            c.raw_pairs = (unsigned)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--line-pairs") && i + 1 < argc - 1) {
            c.pairs_per_line = (unsigned)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--diag")) {
            g_dg_on = 1;
        } else if (!strcmp(argv[i], "--design") && i + 1 < argc - 1) {
            g_design = (unsigned)strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--trace-out") && i + 1 < argc - 1) {
            g_trace_out = fopen(argv[++i], "w");
            if (!g_trace_out) {
                perror(argv[i]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--raw-out") && i + 1 < argc - 1) {
            raw_out = fopen(argv[++i], "w");
            if (!raw_out) {
                perror(argv[i]);
                return 2;
            }
        } else {
            fprintf(stderr, "usage: %s [--ntsc] [--line-len N] [--max-bad N] [--raw-pairs N] [--line-pairs N] [--design N] [--diag] [--raw-out FILE] [--trace-out FILE] packets.txt\n",
                    argv[0]);
            return 2;
        }
    }
    FILE *fp = fopen(argv[argc - 1], "r");
    if (!fp) {
        perror(argv[argc - 1]);
        return 2;
    }
    if (g_dg_on) {
        marvin_acapdiag_config_t dc;
        marvin_acapdiag_config(&dc, r == &NTSC, 48);
        marvin_acapdiag_init(&g_dg, &dc);
        c.on_diag = file_on_diag;
    }
    unsigned err = run_packets_file(fp, &c, r, 1, NULL, raw_out);
    if (g_dg_on) {
        static char rep[8192];
        marvin_acapdiag_report(&g_dg, 0, rep, sizeof rep);
        fputs(rep, stdout);
        printf("diag records %llu, + detections %llu, - detections %llu\n", (unsigned long long)g_dg.records,
               (unsigned long long)g_dg.det_p, (unsigned long long)g_dg.det_n);
    }
    fclose(fp);
    if (raw_out)
        fclose(raw_out);
    if (g_trace_out)
        fclose(g_trace_out);
    printf("parse errors: %u\n", err);
    return err ? 1 : 0;
}
