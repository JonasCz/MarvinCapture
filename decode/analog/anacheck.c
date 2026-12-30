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

/* anacheck: analysis of acap / araw captures for the VCR comparison (docs/handoff/open-items.md,
 * acap and araw: the same tape on acap vs acap_pll, araw vs araw_pll) and the LONG-line hunt
 * (docs/reference/fpga-acap.md#long-line-diagnostics).
 *
 * Input: the transfer dumps MarvinFpgaTool fw-acap-capture writes with --raw FILE (every bulk
 * transfer: u8 endpoint 0x82 / 0x86, or 0x81 for an audio packet, 3 zero bytes, u32 LE length, the data;
 * dumps of another format version are refused). Each dump is run
 * through marvin_fpkt and marvin_anacap (the app's capture assembly, docs/reference/analog-engine.md) and
 * the records are tallied on the way. Reported per file (several files: side by side):
 *   LONG / SHORT / other flagged lines, missing lines, VDROP; sync losses (runs of synthetic
 *   lines) and lock drops (CLK records: the _pll images' LLC-side restarts); Y / C slips (SLIP
 *   records) and phase changes (araw); audio samples per frame (PAL 1920, NTSC 8008 per 5) and
 *   lines per field; slots good / damaged / repeated / black; packets lost, audio fill; all also
 *   per hour of stream time, and per minute with --minutes. The start and stop edges (the stream
 *   starts and ends anywhere in a frame; slot 0 is the first whole frame) are reported apart
 *   (edge_*): they are not losses, so repeated / damaged / audio_fill count only real ones.
 *
 * Options:
 *   --std pal|ntsc      (pal)
 *   --mode acap|araw    (from the design id of the first packet)
 *   --minutes           a per-minute table of LONG, sync losses, CLK, slips
 *   --avsync            the flash-and-beep A/V offset (aplay's sync clip played into this capture):
 *                       flashes, beeps per channel, spikes rejected, pairs, unpaired / edge ones, the
 *                       offset (mean / min / max / spread, samples); keys av_* (any av_* criterion
 *                       turns it on)
 *   --avi FILE          acap: the assembled capture as AVI (YUY2 + PCM), what the app would write
 *   --wav FILE          the audio (every slot's samples)
 *   --kv                key=value lines (for scripts)
 *   --max KEY=N         exit 1 when KEY > N in any file (pass criteria; repeatable)
 *   --min KEY=N         exit 1 when KEY < N in any file
 *   --eq KEY=N          exit 1 when KEY != N in any file
 * Content (always): per frame the luma spread (p95 - p5) and the mean chroma (|Cb - 128| + |Cr - 128|)
 * on a sampled grid, medians over the frames (acap; araw has no video here); per channel the RMS level
 * (dBFS) and the share of 10 ms windows above -45 dBFS: a black or silent source shows here.
 * Exit: 0 OK, 1 a --max / --eq criterion failed, 2 usage / input error. */

#include "avi_writer.h"
#include "marvin_acapout.h"
#include "marvin_anacap.h"
#include "marvin_anaplay.h"
#include "marvin_fs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXFILES 8
#define MAXCRIT 32
#define MAXMIN 600

/* metric keys, in report order */
enum {
    K_SECONDS, K_RECORDS, K_PACKETS_LOST, K_FPGA_DROPS, K_CRC,
    K_LINES, K_LONG, K_SHORT, K_FLAGGED, K_MISSING, K_VDROP, K_RATIO, K_BADCODE,
    K_SYNC_LOSSES, K_SYNTH, K_RESYNCS, K_CLK, K_SLIPS, K_PHASE_CHANGES, K_RAW_LONG, K_RAW_STRAY,
    K_FRAMES, K_SPF_MIN, K_SPF_MAX, K_SPF_BAD, K_SPF5_BAD, K_FIELDS, K_FIELD_MIN, K_FIELD_MAX, K_FIELDS_ODD,
    K_SLOTS, K_GOOD, K_DAMAGED, K_REPEATED, K_BLACK, K_NOVIDEO, K_UNLOCKED, K_UNLOCKS, K_VCUT, K_MOVED, K_UNMOVED, K_TIMED, K_DEAD, K_EXTRA, K_HEAVY, K_ROWS_PATCHED,
    K_AUDIO_FILL, K_AUDIO_GAPS, K_AUDIO_JUMPS, K_AUDIO_LONGEST, K_JOIN_HELD,
    K_EDGE_LEAD, K_EDGE_START_FILL, K_EDGE_TAIL, K_EDGE_FRAMES, K_PAIRS_PER_SAMPLE,
    K_LUMA_RANGE, K_CHROMA, K_AUDIO_L_DB, K_AUDIO_R_DB, K_AUDIO_DB, K_AUDIO_ACTIVE,
    K_AV_FLASHES, K_AV_BEEPS, K_AV_PAIRS, K_AV_UNPAIRED_FLASHES, K_AV_UNPAIRED_BEEPS, K_AV_EDGE, K_AV_SPIKES,
    K_AV_MEAN, K_AV_ABS, K_AV_MIN, K_AV_MAX, K_AV_SPREAD, K_AV_BEEP_LEN,
    K_N
};

static const struct {
    const char *key, *label;
    int per_hour;
} g_keys[K_N] = {
    { "seconds", "stream time (s, from the audio count)", 0 },
    { "records", "records", 0 },
    { "packets_lost", "packets lost in transport", 1 },
    { "fpga_drops", "records dropped by the FPGA (FIFO full)", 1 },
    { "crc_errors", "packets with a CRC error", 1 },
    { "lines", "video lines (acap)", 0 },
    { "long", "LONG lines (extra bytes before the EAV)", 1 },
    { "short", "SHORT lines", 1 },
    { "flagged", "lines with other flags (NOEAV, PROT, FVCHG, TIMEOUT, LOST)", 1 },
    { "missing", "line records missing", 1 },
    { "vdrop", "VDROP lines / raw records (host too slow)", 1 },
    { "ratio", "video: raw / coded bytes (araw uncoded: 0)", 0 },
    { "badcode", "coded lines / raw records not decodable", 1 },
    { "sync_losses", "sync losses (runs of synthetic lines)", 1 },
    { "synth", "synthetic lines", 0 },
    { "resyncs", "RESYNC lines", 1 },
    { "clk", "CLK records (LLC side restarted: lock drops)", 1 },
    { "slips", "Y/C slips (SLIP records, araw)", 1 },
    { "phase_changes", "Y/C phase changes (araw, host)", 1 },
    { "raw_long", "LONG raw records (araw)", 1 },
    { "raw_stray", "STRAY raw records (araw)", 1 },
    { "frames", "frames (field pairs) measured", 0 },
    { "spf_min", "audio samples per frame, min", 0 },
    { "spf_max", "audio samples per frame, max", 0 },
    { "spf_bad", "frames with a sample count other than 1920 (PAL) / 1601-1602 (NTSC)", 1 },
    { "spf5_bad", "NTSC: 5-frame groups not 8008 samples", 1 },
    { "fields", "fields", 0 },
    { "field_min", "lines per field, min", 0 },
    { "field_max", "lines per field, max", 0 },
    { "fields_odd", "fields not 312/313 (PAL) / 262/263 (NTSC) lines", 1 },
    { "slots", "frame slots delivered", 0 },
    { "good", "slots good", 0 },
    { "damaged", "slots with a damaged frame (rows patched, or the frame replaced)", 1 },
    { "repeated", "slots repeated", 1 },
    { "black", "slots black (araw: all, no video decoder here)", 1 },
    { "novideo", "slots with no video (sync loss)", 1 },
    { "unlocked", "slots while the decoder was vertically unlocked (not in good)", 1 },
    { "unlocks", "times the decoder was taken as vertically unlocked", 1 },
    { "vcut", "fields started at the end of V blanking (the decoder's F stuck)", 1 },
    { "moved", "fields put back in place after a short loss of vertical sync", 1 },
    { "unmoved", "... too late", 1 },
    { "timed", "fields begun by own timing", 1 },
    { "dead", "fields without a start for too long (no video)", 1 },
    { "extra", "frames dropped (second frame for a slot)", 1 },
    { "heavy", "frames with over 50 % of rows bad (replaced whole)", 1 },
    { "rows_patched", "rows patched from the previous frame", 1 },
    { "audio_fill", "audio samples lost and concealed (bridged / faded)", 1 },
    { "audio_gaps", "audio gaps", 1 },
    { "audio_jumps", "audio index jumps (> 0.68 s lost)", 1 },
    { "audio_longest", "longest audio gap (samples)", 0 },
    { "join_held", "records that waited for their audio, at most", 0 },
    { "edge_lead", "edge: samples before slot 0 (the first frame start), not delivered", 0 },
    { "edge_start_fill", "edge: samples counted before the first record (FPGA)", 0 },
    { "edge_tail", "edge: samples after the last whole slot, not delivered", 0 },
    { "edge_frames", "edge: part frames at the start / stop, not delivered", 0 },
    { "pairs_per_sample", "araw: LLC pairs per audio sample (281.25)", 0 },
    { "luma_range", "luma spread p95 - p5 per frame, median (acap)", 0 },
    { "chroma", "mean |Cb - 128| + |Cr - 128| per frame, median (acap)", 0 },
    { "audio_l_db", "audio L RMS (dBFS)", 0 },
    { "audio_r_db", "audio R RMS (dBFS)", 0 },
    { "audio_db", "audio RMS, louder channel (dBFS)", 0 },
    { "audio_active_pct", "10 ms windows above -45 dBFS, louder channel (%)", 0 },
    { "av_flashes", "A/V: flashes", 0 },
    { "av_beeps", "A/V: beeps (channel used)", 0 },
    { "av_pairs", "A/V: flash / beep pairs", 0 },
    { "av_unpaired_flashes", "A/V: flashes without a beep (not at an edge)", 0 },
    { "av_unpaired_beeps", "A/V: beeps without a flash (not at an edge)", 0 },
    { "av_edge", "A/V: unpaired at the capture's start / end", 0 },
    { "av_spikes", "A/V: beep candidates rejected as spikes (not a click count)", 0 },
    { "av_offset_mean", "A/V: offset, audio after video, mean (samples)", 0 },
    { "av_offset_abs", "A/V: |mean offset| (samples)", 0 },
    { "av_offset_min", "A/V: offset min (samples)", 0 },
    { "av_offset_max", "A/V: offset max (samples)", 0 },
    { "av_spread", "A/V: offset spread max - min (samples)", 0 },
    { "av_beep_len", "A/V: beep length, mean (samples)", 0 },
};

typedef struct {
    double v[K_N];
    /* per minute */
    unsigned nmin;
    unsigned m_long[MAXMIN], m_sync[MAXMIN], m_clk[MAXMIN], m_slip[MAXMIN];
    marvin_avsync_result_t av;
    int have_av;
} result_t;

typedef struct {
    marvin_anacap_t *c;
    int ntsc, raw;
    unsigned first_f, lpf_half;
    /* sample index (extended) */
    uint64_t aud_next;
    int have_idx;
    /* fields / frames */
    int have_field, in_synth;
    unsigned cur_fc5;
    uint64_t field_lines;
    unsigned cur_F;
    int64_t frame_start;       /* sample index of the last first_f field start */
    uint64_t spf_hist_bad, frames, spf_min, spf_max;
    int64_t grp_start;         /* NTSC: 5-frame groups */
    unsigned grp_n;
    uint64_t spf5_bad;
    uint64_t fields, field_min, field_max, fields_odd;
    uint64_t records;
    uint64_t coded_in, coded_out;   /* araw: coded payload bytes, the raw bytes they stand for */
    result_t *r;
    /* outputs */
    avi_writer_t *avi;
    uint8_t *conv;
    marvin_wav_t wav;
    FILE *fwav;
    int write_error;
    marvin_avsync_check_t av;
    int do_av;
    /* content */
    uint64_t range_hist[256], chroma_hist[256], cframes;
    double sq[2];
    uint64_t nsq;
    double wsq[2];
    unsigned wn;
    uint64_t windows, wactive[2];
} ctx_t;

/* content of one frame: luma p95 - p5 and mean chroma on a grid (rows 8.. step 4, pixel pairs step 4) */
static void content_frame(ctx_t *x, const uint8_t *v, unsigned w, unsigned h, unsigned stride)
{
    unsigned hist[256] = { 0 }, n = 0;
    uint64_t csum = 0;
    for (unsigned r = 8; r < h; r += 4) {
        const uint8_t *row = v + (size_t)r * stride;
        for (unsigned p = 8; p + 1 < w; p += 8) {   /* p even: U Y V Y at 2p */
            const uint8_t *q = row + 2 * p;
            hist[q[1]]++;
            hist[q[3]]++;
            n += 2;
            csum += (unsigned)abs(q[0] - 128) + (unsigned)abs(q[2] - 128);
        }
    }
    if (!n)
        return;
    unsigned acc = 0, p5 = 0, p95 = 255;
    int got5 = 0;
    for (unsigned i = 0; i < 256; i++) {
        acc += hist[i];
        if (!got5 && acc * 20 >= n) {
            p5 = i;
            got5 = 1;
        }
        if (acc * 20 >= n * 19) {
            p95 = i;
            break;
        }
    }
    unsigned c = (unsigned)(csum * 2 / n);
    x->range_hist[p95 - p5]++;
    x->chroma_hist[c > 255 ? 255 : c]++;
    x->cframes++;
}

static void content_audio(ctx_t *x, const int16_t *pcm, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        for (unsigned k = 0; k < 2; k++) {
            double d = (double)pcm[2 * i + k] * pcm[2 * i + k];
            x->sq[k] += d;
            x->wsq[k] += d;
        }
        x->nsq++;
        if (++x->wn == 480) {   /* 10 ms; -45 dBFS RMS = 184 */
            x->windows++;
            for (unsigned k = 0; k < 2; k++) {
                if (x->wsq[k] / 480.0 > 184.0 * 184.0)
                    x->wactive[k]++;
                x->wsq[k] = 0;
            }
            x->wn = 0;
        }
    }
}

static double hist_median(const uint64_t *h, uint64_t n)
{
    uint64_t acc = 0;
    for (unsigned i = 0; i < 256; i++) {
        acc += h[i];
        if (n && acc * 2 >= n)
            return i;
    }
    return 0;
}

static uint64_t ext16(uint64_t next, unsigned v)
{
    return next + ((v - (unsigned)next) & 0xffff);
}

static void minute_add(ctx_t *x, uint64_t sample, unsigned *arr)
{
    uint64_t m = sample / (48000 * 60);
    if (m >= MAXMIN)
        return;
    arr[m]++;
    if (m + 1 > x->r->nmin)
        x->r->nmin = (unsigned)m + 1;
}

static void tally(ctx_t *x, const uint8_t *p, unsigned len)
{
    if (len < MARVIN_ACAP_HEADER)
        return;
    x->records++;
    unsigned b0 = p[0], fl = p[6];
    uint64_t idx = x->have_idx ? ext16(x->aud_next, (unsigned)(p[3] | p[4] << 8)) : (unsigned)(p[3] | p[4] << 8);
    x->have_idx = 1;
    x->aud_next = idx;
    result_t *r = x->r;
    if (fl & MARVIN_ACAP_LINE_CLK) {
        minute_add(x, idx, r->m_clk);
        /* a new time base: line numbers unknown until the next field start; frame and field
         * lengths are measured again from there */
        x->have_field = 0;
        x->frame_start = -1;
    }
    if (b0 & MARVIN_ACAP_H_RAW) {
        if (fl & MARVIN_ACAP_LINE_SLIP)
            minute_add(x, idx, r->m_slip);
        marvin_acap_code_cfg_t cc;
        unsigned cn, rl;
        if ((b0 & MARVIN_ACAP_H_CODED) && (b0 & MARVIN_ACAP_H_PAYLOAD) &&
            marvin_acap_laneset_peek(p + MARVIN_ACAP_HEADER, len - MARVIN_ACAP_HEADER, &cc, &cn, &rl) == 0) {
            x->coded_in += len - MARVIN_ACAP_HEADER;
            x->coded_out += rl;
        }
        return;
    }
    if ((b0 & MARVIN_ACAP_H_PAYLOAD) && (fl & MARVIN_ACAP_LINE_LONG))
        minute_add(x, idx, r->m_long);
    if (b0 & MARVIN_ACAP_H_SYNTH) {
        if (!x->in_synth)
            minute_add(x, idx, r->m_sync);
        x->in_synth = 1;
        x->cur_F = 0xff;   /* a sync loss: the field count restarts at the next field start */
        x->have_field = 0;
        x->frame_start = -1;
        return;
    }
    x->in_synth = 0;
    unsigned w = (unsigned)(p[1] | p[2] << 8), fc5 = w >> 11;
    if (!(b0 & MARVIN_ACAP_H_FSTART) && (w & 0x7ff) != 0x7ff && x->have_field && fc5 != x->cur_fc5) {
        /* the field start record was lost (transport): this field and frame are not measured */
        x->have_field = 0;
        x->frame_start = -1;
        x->cur_F = 0xfe;
    }
    if (b0 & MARVIN_ACAP_H_FSTART) {
        unsigned F = b0 & 1;
        x->cur_fc5 = fc5;
        if (x->have_field) {
            uint64_t l = x->field_lines;
            x->fields++;
            if (!x->field_min || l < x->field_min)
                x->field_min = l;
            if (l > x->field_max)
                x->field_max = l;
            if (l != x->lpf_half && l != x->lpf_half + 1)
                x->fields_odd++;
        }
        x->have_field = 1;
        x->cur_F = F;
        x->field_lines = 0;
        if (F == x->first_f) {
            int64_t s = (int64_t)idx;
            if (x->frame_start >= 0) {
                uint64_t d = (uint64_t)(s - x->frame_start);
                x->frames++;
                if (!x->spf_min || d < x->spf_min)
                    x->spf_min = d;
                if (d > x->spf_max)
                    x->spf_max = d;
                if (x->ntsc ? (d != 1601 && d != 1602) : d != 1920)
                    x->spf_hist_bad++;
                if (x->ntsc && ++x->grp_n == 5) {
                    if ((uint64_t)(s - x->grp_start) != 8008)
                        x->spf5_bad++;
                    x->grp_n = 0;
                    x->grp_start = s;
                }
            } else {
                x->grp_start = s;
                x->grp_n = 0;
            }
            x->frame_start = s;
        }
    } else if (x->cur_F >= 0xfe) {
        /* after a sync loss or a lost field start: the next field start restarts the counts */
        x->frame_start = -1;
    }
    /* lines per field from the line numbers (a lost record does not shorten the field) */
    if ((w & 0x7ff) != 0x7ff && (w & 0x7ff) + 1u > x->field_lines)
        x->field_lines = (w & 0x7ff) + 1u;
}

static void on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    ctx_t *x = user;
    if (stream == MARVIN_FPKT_ST_VIDEO && rtype == MARVIN_ACAP_REC_LINE)
        tally(x, p, len);
}

static void on_slot(void *user, const marvin_anacap_slot_t *s)
{
    ctx_t *x = user;
    if (x->fwav && marvin_wav_write(&x->wav, s->pcm, s->nsamples) != 0)
        x->write_error = 1;
    if (x->avi && s->video) {
        size_t n = (size_t)s->stride * s->height;
        if (avi_write_audio(x->avi, (const uint8_t *)s->pcm, (size_t)s->nsamples * 4) != 0)
            x->write_error = 1;
        marvin_acapout_swap_pairs(x->conv, s->video, n);  /* UYVY -> YUY2 */
        if (avi_write_video(x->avi, x->conv, n) != 0)
            x->write_error = 1;
    }
    if (s->video && s->width && s->height)
        content_frame(x, s->video, s->width, s->height, s->stride);
    content_audio(x, s->pcm, s->nsamples);
    if (x->do_av) {
        if (s->frame_pos >= 0)
            marvin_avsync_check_frame(&x->av, s->video, s->width, s->height, s->stride, s->frame_pos);
        marvin_avsync_check_audio(&x->av, s->first_sample, s->pcm, s->nsamples);
    }
}

typedef struct {
    int ntsc, mode;            /* mode -1 = from the dump */
    int minutes, avsync, kv;
    const char *avi, *wav;
} opts_t;

/* the endpoint of a dump's transfer (marvin_anacap_feed's number), -1: not a dump */
static int dump_ep(uint8_t b)
{
    return b == 0x82 ? 0 : b == 0x86 ? 1 : b == 0x81 ? (int)MARVIN_AJOIN_EP_AUDIO : -1;
}

/* design id of the first video packet with a good CRC, -1 none, -2 of another format version */
static int dump_design(const char *path)
{
    FILE *f = marvin_fs_fopen(path, "rb");
    if (!f)
        return -1;
    uint8_t h[8];
    int design = -1;
    static uint8_t buf[1 << 16];
    while (design < 0 && fread(h, 1, 8, f) == 8) {
        size_t len = (size_t)h[4] | (size_t)h[5] << 8 | (size_t)h[6] << 16 | (size_t)h[7] << 24;
        if (dump_ep(h[0]) < 0 || len > sizeof(buf) * 1024)
            break;
        size_t got = 0;
        while (got < len) {
            size_t k = len - got > sizeof(buf) ? sizeof(buf) : len - got;
            if (fread(buf, 1, k, f) != k)
                break;
            for (size_t o = 0; o + MARVIN_FPKT_SIZE <= k && design < 0; o += MARVIN_FPKT_SIZE) {
                marvin_fpkt_header_t ph;
                int rc = marvin_fpkt_parse_header(buf + o, 0, &ph);
                if (rc == MARVIN_FPKT_BAD_VERSION) {
                    fclose(f);
                    return -2;
                }
                if (rc == MARVIN_FPKT_OK)
                    design = (int)ph.design;
            }
            got += k;
        }
    }
    fclose(f);
    return design;
}

static int run_file(const char *path, const opts_t *o, result_t *r)
{
    memset(r, 0, sizeof(*r));
    int mode = o->mode, d = dump_design(path);
    if (d == -2) {
        fprintf(stderr, "anacheck: %s was recorded by another version, whose format this one does not read: record it "
                        "again\n", path);
        return 2;
    }
    if (mode < 0) {
        if (d < 0) {
            fprintf(stderr, "anacheck: %s: no packet with a good CRC (not a --raw dump?)\n", path);
            return 2;
        }
        mode = d == MARVIN_FPKT_DESIGN_ARAW ? MARVIN_ANACAP_ARAW : MARVIN_ANACAP_ACAP;
    }
    ctx_t *x = calloc(1, sizeof(*x));
    if (!x)
        return 2;
    x->ntsc = o->ntsc;
    x->raw = mode == MARVIN_ANACAP_ARAW;
    x->first_f = 0;
    x->lpf_half = o->ntsc ? 262 : 312;
    x->frame_start = -1;
    x->r = r;
    x->do_av = o->avsync;
    marvin_avsync_check_init(&x->av);
    marvin_anacap_config_t cfg;
    marvin_anacap_config_default(&cfg, (marvin_anacap_mode_t)mode, o->ntsc);
    cfg.fpkt.expect_design = 0;
    cfg.fpkt.timeout_ms = 0xffffffffu;   /* no clock offline: the two-endpoint rule and the flush only */
    cfg.on_record = on_record;
    cfg.on_slot = on_slot;
    cfg.user = x;
    x->c = marvin_anacap_new(&cfg);
    FILE *f = marvin_fs_fopen(path, "rb");
    if (!x->c || !f) {
        if (!f)
            perror(path);
        marvin_anacap_free(x->c);
        if (f)
            fclose(f);
        free(x);
        return 2;
    }
    unsigned height = x->raw ? 0 : (o->ntsc ? 480 : 576);
    if (o->avi && !x->raw) {
        x->conv = malloc((size_t)1440 * height);
        x->avi = x->conv ? avi_open_titled(o->avi, 720, height, o->ntsc ? 30000 : 25, o->ntsc ? 1001 : 1, 4, 3,
                                           48000, 2, NULL, NULL) : NULL;
        if (!x->avi)
            fprintf(stderr, "anacheck: cannot create %s\n", o->avi);
    }
    if (o->wav) {
        x->fwav = marvin_fs_fopen(o->wav, "wb");
        if (!x->fwav || marvin_wav_open(&x->wav, x->fwav, 48000, 2) != 0)
            fprintf(stderr, "anacheck: cannot create %s\n", o->wav);
    }
    uint8_t h[8], *buf = NULL;
    size_t cap = 0;
    int code = 0;
    while (fread(h, 1, 8, f) == 8) {
        size_t len = (size_t)h[4] | (size_t)h[5] << 8 | (size_t)h[6] << 16 | (size_t)h[7] << 24;
        if (dump_ep(h[0]) < 0 || len > (64u << 20)) {
            fprintf(stderr, "anacheck: %s is not a --raw dump\n", path);
            code = 2;
            break;
        }
        if (len > cap) {
            uint8_t *nb = realloc(buf, len);
            if (!nb) {
                code = 2;
                break;
            }
            buf = nb;
            cap = len;
        }
        if (fread(buf, 1, len, f) != len) {
            fprintf(stderr, "anacheck: warning: %s ends in the middle of a transfer\n", path);
            break;
        }
        marvin_anacap_feed(x->c, (unsigned)dump_ep(h[0]), buf, len, 0);
    }
    fclose(f);
    free(buf);
    marvin_anacap_finish(x->c);
    const marvin_anacap_stats_t *s = marvin_anacap_stats(x->c);
    const marvin_fpkt_stats_t *fs = marvin_anacap_fpkt_stats(x->c);
    const marvin_acap_stats_t *as = marvin_anacap_acap_stats(x->c);
    double *v = r->v;
    v[K_SECONDS] = (double)(s->audio_lead + s->audio_samples + s->audio_tail) / 48000.0;
    v[K_RECORDS] = (double)x->records;
    v[K_PACKETS_LOST] = (double)fs->stream[MARVIN_FPKT_ST_VIDEO].lost;
    v[K_FPGA_DROPS] = (double)fs->stream[MARVIN_FPKT_ST_VIDEO].dropped;
    v[K_CRC] = (double)(fs->crc_errors[0] + fs->crc_errors[1]);
    v[K_LINES] = (double)s->lines;
    v[K_LONG] = (double)s->lines_long;
    v[K_SHORT] = (double)s->lines_short;
    v[K_FLAGGED] = (double)s->lines_other_flags;
    v[K_MISSING] = (double)s->lines_missing;
    v[K_VDROP] = (double)s->lines_vdrop;
    if (s->lines_coded)
        v[K_RATIO] = (double)s->lines_coded * cfg.acap.line_len / (double)s->lines_coded_bytes;
    else if (x->raw && x->coded_in)
        v[K_RATIO] = (double)x->coded_out / (double)x->coded_in;
    v[K_BADCODE] = (double)(s->lines_badcode + s->raw_badcode);
    v[K_SYNC_LOSSES] = (double)s->sync_losses;
    v[K_SYNTH] = (double)s->synth_lines;
    v[K_RESYNCS] = (double)s->resyncs;
    v[K_CLK] = (double)s->clk_restarts;
    v[K_SLIPS] = (double)s->yc_slips;
    v[K_PHASE_CHANGES] = (double)s->yc_phase_changes;
    v[K_RAW_LONG] = (double)s->raw_long;
    v[K_RAW_STRAY] = (double)s->raw_stray;
    v[K_FRAMES] = (double)x->frames;
    v[K_SPF_MIN] = (double)x->spf_min;
    v[K_SPF_MAX] = (double)x->spf_max;
    v[K_SPF_BAD] = (double)x->spf_hist_bad;
    v[K_SPF5_BAD] = (double)x->spf5_bad;
    v[K_FIELDS] = (double)x->fields;
    v[K_FIELD_MIN] = (double)x->field_min;
    v[K_FIELD_MAX] = (double)x->field_max;
    v[K_FIELDS_ODD] = (double)x->fields_odd;
    v[K_SLOTS] = (double)s->slots;
    v[K_GOOD] = (double)s->slots_good;
    v[K_DAMAGED] = (double)s->slots_damaged;
    v[K_REPEATED] = (double)s->slots_repeated;
    v[K_BLACK] = (double)s->slots_black;
    v[K_NOVIDEO] = (double)s->slots_novideo;
    v[K_UNLOCKED] = (double)s->slots_unlocked;
    v[K_UNLOCKS] = (double)s->unlocks;
    v[K_VCUT] = (double)s->fields_vcut;
    v[K_MOVED] = (double)s->fields_moved;
    v[K_UNMOVED] = (double)s->fields_unmoved;
    v[K_TIMED] = (double)s->fields_timed;
    v[K_DEAD] = (double)s->fields_dead;
    v[K_EXTRA] = (double)s->frames_extra;
    v[K_HEAVY] = (double)s->frames_heavy;
    v[K_ROWS_PATCHED] = (double)s->rows_patched;
    v[K_AUDIO_FILL] = (double)s->audio_fill;
    v[K_AUDIO_GAPS] = (double)s->audio_gaps;
    v[K_AUDIO_JUMPS] = (double)s->audio_jumps;
    v[K_AUDIO_LONGEST] = (double)s->audio_lost_max;
    v[K_JOIN_HELD] = s->join_held_max;
    /* start / stop edges: where the stream began and ended in a frame, not losses (marvin_acap.h) */
    v[K_EDGE_LEAD] = (double)s->audio_lead;
    v[K_EDGE_START_FILL] = (double)s->audio_start_fill;
    v[K_EDGE_TAIL] = (double)s->audio_tail;
    v[K_EDGE_FRAMES] = (double)s->frames_edge;
    v[K_PAIRS_PER_SAMPLE] = x->raw && as->audio_received
                                ? (double)as->raw_next * cfg.acap.raw_pairs / (double)(s->audio_samples + s->audio_tail)
                                : 0;
    v[K_LUMA_RANGE] = x->raw ? 0 : hist_median(x->range_hist, x->cframes);
    v[K_CHROMA] = x->raw ? 0 : hist_median(x->chroma_hist, x->cframes);
    for (unsigned k = 0; k < 2; k++) {
        double ms = x->nsq ? x->sq[k] / (double)x->nsq : 0;
        v[K_AUDIO_L_DB + k] = ms > 0 ? 10.0 * log10(ms / (32768.0 * 32768.0)) : -200.0;
    }
    v[K_AUDIO_DB] = v[K_AUDIO_L_DB] > v[K_AUDIO_R_DB] ? v[K_AUDIO_L_DB] : v[K_AUDIO_R_DB];
    {
        uint64_t a = x->wactive[0] > x->wactive[1] ? x->wactive[0] : x->wactive[1];
        v[K_AUDIO_ACTIVE] = x->windows ? 100.0 * (double)a / (double)x->windows : 0;
    }
    if (x->do_av) {
        marvin_avsync_check_result(&x->av, &r->av);
        r->have_av = 1;
        const marvin_avsync_result_t *a = &r->av;
        v[K_AV_FLASHES] = a->flashes;
        v[K_AV_BEEPS] = a->onsets;
        v[K_AV_PAIRS] = a->pairs;
        v[K_AV_UNPAIRED_FLASHES] = a->unpaired_flashes;
        v[K_AV_UNPAIRED_BEEPS] = a->unpaired_onsets;
        v[K_AV_EDGE] = a->edge_flashes + a->edge_onsets;
        v[K_AV_SPIKES] = a->ch_spikes[0] + a->ch_spikes[1];
        v[K_AV_MEAN] = a->mean;
        v[K_AV_ABS] = a->mean < 0 ? -a->mean : a->mean;
        v[K_AV_MIN] = a->min;
        v[K_AV_MAX] = a->max;
        v[K_AV_SPREAD] = a->spread;
        v[K_AV_BEEP_LEN] = a->beep_len;
    }
    if (x->avi && avi_close(x->avi) != 0)
        x->write_error = 1;
    if (x->fwav) {
        if (marvin_wav_close(&x->wav) != 0)
            x->write_error = 1;
        fclose(x->fwav);
    }
    if (x->write_error) {
        fprintf(stderr, "anacheck: write error on an output file\n");
        code = 2;
    }
    free(x->conv);
    marvin_anacap_free(x->c);
    free(x);
    return code;
}

static void print_val(double v)
{
    if (v == (double)(long long)v)
        printf(" %14lld", (long long)v);
    else
        printf(" %14.4f", v);
}

static int key_of(const char *k)
{
    for (int i = 0; i < K_N; i++)
        if (!strcmp(g_keys[i].key, k))
            return i;
    return -1;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: anacheck [--std pal|ntsc] [--mode acap|araw] [--minutes] [--avsync] [--avi FILE] [--wav FILE]\n"
            "                [--kv] [--max KEY=N]... [--min KEY=N]... [--eq KEY=N]... DUMP [DUMP...]\n"
            "  DUMP: MarvinFpgaTool fw-acap-capture --raw FILE (several: compared side by side)\n"
            "  keys:");
    for (int i = 0; i < K_N; i++)
        fprintf(stderr, " %s", g_keys[i].key);
    fprintf(stderr, "\n");
}

int main(int argc, char **argv)
{
    opts_t o;
    memset(&o, 0, sizeof(o));
    o.mode = -1;
    const char *files[MAXFILES];
    int nfiles = 0;
    struct {
        int key, eq;           /* eq: 1 ==, 0 <= (max), -1 >= (min) */
        double n;
    } crit[MAXCRIT];
    int ncrit = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--std") && i + 1 < argc) {
            o.ntsc = !strcmp(argv[++i], "ntsc");
        } else if (!strcmp(a, "--mode") && i + 1 < argc) {
            o.mode = !strcmp(argv[++i], "araw") ? MARVIN_ANACAP_ARAW : MARVIN_ANACAP_ACAP;
        } else if (!strcmp(a, "--minutes")) {
            o.minutes = 1;
        } else if (!strcmp(a, "--avsync")) {
            o.avsync = 1;
        } else if (!strcmp(a, "--kv")) {
            o.kv = 1;
        } else if (!strcmp(a, "--avi") && i + 1 < argc) {
            o.avi = argv[++i];
        } else if (!strcmp(a, "--wav") && i + 1 < argc) {
            o.wav = argv[++i];
        } else if ((!strcmp(a, "--max") || !strcmp(a, "--min") || !strcmp(a, "--eq")) && i + 1 < argc &&
                   ncrit < MAXCRIT) {
            int eq = !strcmp(a, "--eq") ? 1 : !strcmp(a, "--min") ? -1 : 0;
            char k[64];
            const char *s = argv[++i], *e = strchr(s, '=');
            if (!e || (size_t)(e - s) >= sizeof(k)) {
                usage();
                return 2;
            }
            memcpy(k, s, (size_t)(e - s));
            k[e - s] = 0;
            int key = key_of(k);
            if (key < 0) {
                fprintf(stderr, "anacheck: unknown key %s\n", k);
                usage();
                return 2;
            }
            if (key >= K_AV_FLASHES)
                o.avsync = 1;
            crit[ncrit].key = key;
            crit[ncrit].eq = eq;
            crit[ncrit].n = atof(e + 1);
            ncrit++;
        } else if (a[0] == '-') {
            usage();
            return 2;
        } else if (nfiles < MAXFILES) {
            files[nfiles++] = a;
        }
    }
    if (!nfiles || ((o.avi || o.wav) && nfiles > 1)) {
        usage();
        return 2;
    }
    static result_t res[MAXFILES];
    for (int i = 0; i < nfiles; i++) {
        int rc = run_file(files[i], &o, &res[i]);
        if (rc)
            return rc;
    }

    /* the table */
    printf("%-66s", "");
    for (int i = 0; i < nfiles; i++) {
        const char *b = strrchr(files[i], '/');
        printf(" %14.14s", b ? b + 1 : files[i]);
    }
    printf("\n");
    for (int k = 0; k < K_N; k++) {
        printf("%-66s", g_keys[k].label);
        for (int i = 0; i < nfiles; i++)
            print_val(res[i].v[k]);
        printf("\n");
        if (g_keys[k].per_hour) {
            int any = 0;
            for (int i = 0; i < nfiles; i++)
                any |= res[i].v[k] != 0;
            if (any) {
                printf("%-66s", "    per hour");
                for (int i = 0; i < nfiles; i++)
                    printf(" %14.1f", res[i].v[K_SECONDS] > 0 ? res[i].v[k] * 3600.0 / res[i].v[K_SECONDS] : 0.0);
                printf("\n");
            }
        }
    }
    if (o.minutes)
        for (int i = 0; i < nfiles; i++) {
            printf("\n%s per minute (stream time): LONG, sync losses, CLK, SLIP\n", files[i]);
            for (unsigned m = 0; m < res[i].nmin; m++)
                if (res[i].m_long[m] || res[i].m_sync[m] || res[i].m_clk[m] || res[i].m_slip[m])
                    printf("  %4u min  %6u %6u %6u %6u\n", m, res[i].m_long[m], res[i].m_sync[m], res[i].m_clk[m],
                           res[i].m_slip[m]);
        }
    if (o.avsync)
        for (int i = 0; i < nfiles; i++) {
            const marvin_avsync_result_t *a = &res[i].av;
            printf("\n%s A/V sync: %u flashes, %u beeps, %u paired; offset (audio after video) mean %.2f samples = "
                   "%.3f ms, min %.0f, max %.0f, spread %.0f; unpaired %u flashes / %u beeps (edge %u / %u); "
                   "beeps on %s (L %u, R %u), spikes rejected L %u R %u; beep peak %d, length %.0f samples\n",
                   files[i], a->flashes, a->onsets, a->pairs, a->mean, a->mean_ms, a->min, a->max, a->spread,
                   a->unpaired_flashes, a->unpaired_onsets, a->edge_flashes, a->edge_onsets, a->channel ? "R" : "L",
                   a->ch_onsets[0], a->ch_onsets[1], a->ch_spikes[0], a->ch_spikes[1], a->beep_peak, a->beep_len);
        }
    if (o.kv)
        for (int i = 0; i < nfiles; i++)
            for (int k = 0; k < K_N; k++)
                printf("%d.%s=%.6g\n", i, g_keys[k].key, res[i].v[k]);
    int fail = 0;
    for (int c = 0; c < ncrit; c++)
        for (int i = 0; i < nfiles; i++) {
            double v = res[i].v[crit[c].key];
            int bad = crit[c].eq > 0 ? v != crit[c].n : crit[c].eq < 0 ? v < crit[c].n : v > crit[c].n;
            if (bad) {
                printf("FAIL %s: %s = %g (%s %g)\n", files[i], g_keys[crit[c].key].key, v,
                       crit[c].eq > 0 ? "want" : crit[c].eq < 0 ? "min" : "max", crit[c].n);
                fail = 1;
            }
        }
    if (ncrit)
        printf("RESULT: %s\n", fail ? "FAIL" : "PASS");
    return fail;
}
