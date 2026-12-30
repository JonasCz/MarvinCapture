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

/* anabench: the host's analog capture path at the real rate, for the phone-class decode benchmark
 * (docs/reference/analog-engine.md#anabench). Standalone (no USB, no device); builds for macOS / Linux /
 * Windows and, with decode/analog/build-android.sh, as an Android arm64 executable to run with
 * adb. The parse path runs on one thread; the araw decompressor (marvin_rawdec) on --threads workers.
 *
 * Source: VHS-like synthetic S-Video pictures (codec_synth.h, PAL, sync, burst, tape
 * noise), or a rawcap capture (--u8 FILE). Coded as the araw image does (MED on Y where its
 * reference is there, 1-D restart every 64 records; LS4 PAL on C; 32-sample blocks; 432-pair
 * records; their audio samples in the 64-byte packets of EP 0x81), cut into the 512-byte packets of both endpoints. Then timed:
 *   araw-full   marvin_fpkt + marvin_rawdec (lane-set decode, workers) + marvin_acap (Y / C phase) +
 *               marvin_anacap (fill, hold, slots with their audio): what the app does per byte without
 *               the video decoder, per thread setting
 *   araw-dec    marvin_rawdec alone on the records (the decompressor), per thread setting
 *   araw-acap   marvin_acap alone on the records (the sequential decode, one thread)
 *   acap-full   the acap image's BT.656 records (synthetic) through marvin_fpkt + marvin_anacap
 *   acap-line   the line decoder alone (marvin_acapline_decode) on those lines
 * Each prints MB/s of raw (decoded) bytes and the multiple of real time (araw 27 MB/s, acap one
 * PAL frame per 40 ms). The software video decoder (marvindecode) is not in here: it has its
 * own benchmark (mcd_benchmark).
 *
 * The load average is printed before and after: numbers are only comparable on an idle machine.
 *
 * Usage: anabench [--frames N (25)] [--seconds S (3)] [--threads LIST (1,2,4,0; 1 = no worker
 *                 threads, 0 = auto)] [--batch N (1024)] [--u8 FILE [--skip BYTES] [--yodd]] [--quick] */

#include "marvin_acap.h"
#include "marvin_acapline.h"
#include "marvin_anacap.h"
#include "marvin_codec.h"
#include "marvin_fpkt.h"
#include "marvin_rawdec.h"

#include "codec_synth.h"
#include "anacap_synth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if !defined(_WIN32)
#include <stdlib.h>
#endif

static void print_load(const char *when)
{
#if !defined(_WIN32) && !defined(__ANDROID__)
    double l[3];
    if (getloadavg(l, 3) == 3) {
        printf("load average %s: %.2f %.2f %.2f (%u CPUs)\n", when, l[0], l[1], l[2], marvin_rawdec_cpus());
        return;
    }
#endif
    printf("load average %s: not known (%u CPUs)\n", when, marvin_rawdec_cpus());
}

static double now_s(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ------------------------------------------------------------------ packet buffer */

typedef struct {
    uint8_t *p;
    size_t n, cap;
} buf_t;

static void buf_add(buf_t *b, const uint8_t *d, size_t n)
{
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : (1u << 20);
        while (cap < b->n + n)
            cap *= 2;
        uint8_t *q = realloc(b->p, cap);
        if (!q) {
            fprintf(stderr, "anabench: out of memory\n");
            exit(2);
        }
        b->p = q;
        b->cap = cap;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}

typedef struct {
    buf_t pk;                  /* USB packets: u8 endpoint number, u16 length, the data */
    buf_t recs;                /* records: u16 length, payload */
    uint8_t pay[MARVIN_FPKT_PAYLOAD];
    unsigned pn;
    int boundary;
    uint32_t seq;
    uint64_t npk;
    unsigned design;
} pkz_t;

static void usb_add(buf_t *b, unsigned ep, const uint8_t *d, unsigned len)
{
    uint8_t h[3] = { (uint8_t)ep, (uint8_t)len, (uint8_t)(len >> 8) };
    buf_add(b, h, 3);
    buf_add(b, d, len);
}

static void pkz_packet(pkz_t *z)
{
    marvin_fpkt_header_t h;
    memset(&h, 0, sizeof(h));
    h.stream = MARVIN_FPKT_ST_VIDEO;
    h.design = z->design;
    h.version = MARVIN_FPKT_VERSION_ANALOG;
    h.seq = z->seq++;
    h.offset = z->boundary < 0 ? MARVIN_FPKT_NO_BOUNDARY : (unsigned)z->boundary;
    h.flags = z->npk == 0 ? MARVIN_FPKT_FLAG_START : 0;
    uint8_t pkt[MARVIN_FPKT_SIZE];
    marvin_fpkt_build(pkt, &h, z->pay);
    usb_add(&z->pk, (unsigned)(z->npk & 1), pkt, MARVIN_FPKT_SIZE);
    z->npk++;
    z->pn = 0;
    z->boundary = -1;
}

static void pkz_byte(pkz_t *z, uint8_t b, int boundary)
{
    if (boundary && z->boundary < 0)
        z->boundary = (int)z->pn;
    z->pay[z->pn++] = b;
    if (z->pn == MARVIN_FPKT_PAYLOAD)
        pkz_packet(z);
}

static void pkz_record(pkz_t *z, const uint8_t *rec, unsigned len)
{
    pkz_byte(z, (uint8_t)(0x10 | (len >> 8)), 1);
    pkz_byte(z, (uint8_t)len, 0);
    for (unsigned i = 0; i < len; i++)
        pkz_byte(z, rec[i], 0);
    uint8_t l2[2] = { (uint8_t)len, (uint8_t)(len >> 8) };
    buf_add(&z->recs, l2, 2);
    buf_add(&z->recs, rec, len);
}

static void pkz_end(pkz_t *z)
{
    while (z->pn)
        pkz_byte(z, 0, 1);
}

/* ------------------------------------------------------------------ araw source and coder */

typedef struct {
    FILE *u8;
    int yodd;
    sy_pic *pic;
    unsigned line;             /* synthetic: 0..624 */
    uint8_t Y[864], C[864];
    unsigned pos;              /* in the current line */
} src_t;

/* next pair: Y, C */
static int src_pair(src_t *s, uint8_t *y, uint8_t *c)
{
    if (s->u8) {
        int a = fgetc(s->u8), b = fgetc(s->u8);
        if (a == EOF || b == EOF) {
            rewind(s->u8);
            a = fgetc(s->u8);
            b = fgetc(s->u8);
            if (a == EOF || b == EOF)
                return -1;
        }
        *y = (uint8_t)(s->yodd ? b : a);
        *c = (uint8_t)(s->yodd ? a : b);
        return 0;
    }
    if (s->pos == 0)
        sy_raw_line(s->pic, (int)s->line, s->Y, s->C);
    *y = s->Y[s->pos];
    *c = s->C[s->pos];
    if (++s->pos == 864) {
        s->pos = 0;
        s->line = (s->line + 1) % 625;
    }
    return 0;
}

#define RP 432u
#define LP 864u

static void make_araw(pkz_t *z, src_t *src, unsigned frames, uint64_t *raw_bytes, uint64_t *coded_bytes)
{
    uint64_t nrec = (uint64_t)frames * 625 * 864 / RP;
    uint8_t *yhist = calloc(LP + RP, 1);   /* lane 0 of the last 864 + 432 pairs */
    static uint8_t raw[2 * RP], rec[MARVIN_ACAP_HEADER + 4096 + 64];
    uint64_t k = 0, ak = 0;                /* next sample; next one to go into an audio packet */
    marvin_acap_code_cfg_t cc;
    memset(&cc, 0, sizeof(cc));
    cc.pred1 = 4;
    cc.block_code = 1;
    for (uint64_t r = 0; r < nrec; r++) {
        for (unsigned i = 0; i < RP; i++)
            if (src_pair(src, &raw[2 * i], &raw[2 * i + 1]) != 0) {
                fprintf(stderr, "anabench: source empty\n");
                exit(2);
            }
        /* MED with the line before as reference, as the FPGA: 1-D at each 64th record and the one
         * after it (the reference is 2 records back) */
        int twod = (r % 64) >= 2;
        cc.pred0 = twod ? 1 : 0;
        size_t ol = 0;
        if (marvin_acap_code_raw(&cc, raw, 2 * RP, twod ? yhist : NULL, rec + MARVIN_ACAP_HEADER, 4096, &ol) != 0) {
            fprintf(stderr, "anabench: encode failed\n");
            exit(2);
        }
        /* history: shift by one record, append this record's Y */
        memmove(yhist, yhist + RP, LP);
        for (unsigned i = 0; i < RP; i++)
            yhist[LP + i - RP] = raw[2 * i];
        /* the reference for record r + 2 starts LP pairs before it = at this record: yhist[0..RP)
         * after the next shift holds records r .. r + 1 */
        uint64_t p0 = r * RP, p1 = p0 + RP;
        uint64_t k0 = k;
        while ((uint64_t)(k * 1125 / 4) + 37 < p1)
            k++;
        rec[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD | MARVIN_ACAP_H_CODED;
        rec[1] = (uint8_t)r;
        rec[2] = (uint8_t)(r >> 8);
        rec[3] = (uint8_t)k0;
        rec[4] = (uint8_t)(k0 >> 8);
        rec[5] = 0;
        rec[6] = 0;
        pkz_record(z, rec, (unsigned)(MARVIN_ACAP_HEADER + ol));
        for (; ak + 15 <= k; ak += 15) {
            uint8_t ap[MARVIN_AJOIN_PACKET] = { MARVIN_AJOIN_MARK, 0, (uint8_t)ak, (uint8_t)(ak >> 8) };
            for (unsigned i = 0; i < 30; i++) {
                uint16_t v = (uint16_t)((ak + i / 2) * 37);
                ap[4 + 2 * i] = (uint8_t)v;
                ap[5 + 2 * i] = (uint8_t)(v >> 8);
            }
            usb_add(&z->pk, MARVIN_AJOIN_EP_AUDIO, ap, sizeof(ap));
        }
        *raw_bytes += 2 * RP;
        *coded_bytes += ol;
    }
    pkz_end(z);
    free(yhist);
}

/* ------------------------------------------------------------------ timed runs */

typedef struct {
    uint64_t raw, slots, frames_good;
} sink_t;

static void sink_raw(void *u, const uint8_t *d, size_t n)
{
    sink_t *s = u;
    (void)d;
    s->raw += n;
}

static void sink_slot(void *u, const marvin_anacap_slot_t *sl)
{
    sink_t *s = u;
    s->slots++;
    if (!(sl->flags & (MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_BLACK | MARVIN_ANACAP_V_DAMAGED)))
        s->frames_good++;
}

static int g_batch = 1024;

static double run_full(const buf_t *pk, marvin_anacap_mode_t mode, int threads, double min_s, sink_t *out,
                       unsigned *reps)
{
    double t0 = now_s(), t = 0;
    unsigned n = 0;
    do {
        sink_t s;
        memset(&s, 0, sizeof(s));
        marvin_anacap_config_t cfg;
        marvin_anacap_config_default(&cfg, mode, 0);
        cfg.on_raw = sink_raw;
        cfg.on_slot = sink_slot;
        cfg.rawdec.threads = threads;
        cfg.rawdec.batch = (unsigned)g_batch;
        cfg.user = &s;
        marvin_anacap_t *c = marvin_anacap_new(&cfg);
        if (!c)
            exit(2);
        for (size_t o = 0; o + 3 <= pk->n;) {
            unsigned len = pk->p[o + 1] | pk->p[o + 2] << 8;
            marvin_anacap_feed(c, pk->p[o], pk->p + o + 3, len, 0);
            o += 3 + len;
        }
        marvin_anacap_finish(c);
        if (marvin_anacap_stats(c)->raw_badcode || marvin_anacap_acap_stats(c)->malformed ||
            marvin_anacap_stats(c)->lines_badcode || marvin_anacap_stats(c)->audio_fill) {
            fprintf(stderr, "anabench: decode errors\n");
            exit(1);
        }
        marvin_anacap_free(c);
        *out = s;
        n++;
        t = now_s() - t0;
    } while (t < min_s);
    *reps = n;
    return t / n;
}

static void dec_count(void *user, const uint8_t *rec, unsigned len, unsigned flags)
{
    uint64_t *n = user;
    (void)rec;
    if (flags & MARVIN_RAWDEC_BAD) {
        fprintf(stderr, "anabench: decode errors\n");
        exit(1);
    }
    *n += len;
}

static double run_rawdec(const buf_t *recs, int threads, double min_s, unsigned *reps, unsigned *workers)
{
    double t0 = now_s(), t = 0;
    unsigned n = 0;
    do {
        uint64_t bytes = 0;
        marvin_rawdec_config_t rc;
        marvin_rawdec_config_default(&rc);
        rc.threads = threads;
        rc.batch = (unsigned)g_batch;
        rc.on_record = dec_count;
        rc.user = &bytes;
        marvin_rawdec_t *d = marvin_rawdec_new(&rc);
        if (!d)
            exit(2);
        for (size_t o = 0; o + 2 <= recs->n;) {
            unsigned len = recs->p[o] | recs->p[o + 1] << 8;
            marvin_rawdec_push(d, recs->p + o + 2, len);
            o += 2 + len;
        }
        marvin_rawdec_flush(d);
        *workers = marvin_rawdec_stats(d)->threads;
        marvin_rawdec_free(d);
        n++;
        t = now_s() - t0;
    } while (t < min_s);
    *reps = n;
    return t / n;
}

static double run_acap_only(const buf_t *recs, double min_s, unsigned *reps)
{
    double t0 = now_s(), t = 0;
    unsigned n = 0;
    do {
        marvin_acap_config_t c;
        marvin_acap_config_pal(&c);
        marvin_acap_t *a = marvin_acap_new(&c);
        uint64_t idx = 0;   /* no audio here */
        for (size_t o = 0; o + 2 <= recs->n;) {
            unsigned len = recs->p[o] | recs->p[o + 1] << 8;
            marvin_acap_on_record(a, recs->p + o + 2, len, idx);
            idx += 2;
            o += 2 + len;
        }
        marvin_acap_flush(a);
        if (marvin_acap_stats(a)->raw_badcode) {
            fprintf(stderr, "anabench: decode errors\n");
            exit(1);
        }
        marvin_acap_free(a);
        n++;
        t = now_s() - t0;
    } while (t < min_s);
    *reps = n;
    return t / n;
}

/* acap: synthetic BT.656 records into the packet buffer */
static void acap_pkt(void *user, unsigned ep, const uint8_t *pkt, unsigned len, uint64_t now_ms)
{
    (void)now_ms;
    usb_add(user, ep, pkt, len);
}

/* smooth content with a little noise, as a tape's (coded ~2.4x) */
static void acap_row(void *user, int64_t f, unsigned r, uint8_t *d, unsigned n)
{
    (void)user;
    int v[3] = { 90 + (int)(r / 6), 120, 134 };
    for (unsigned i = 0; i < n; i++) {
        unsigned c = i & 1 ? 0 : 1 + (i >> 1 & 1);
        v[c] += (int)(asyn_rnd() % (c ? 3 : 7)) - (c ? 1 : 3) + (i / 160 + (unsigned)f) % 2 * (i % 160 < 4 ? 9 : 0);
        v[c] = v[c] < 1 ? 1 : v[c] > 240 ? 120 : v[c];
        d[i] = (uint8_t)v[c];
    }
}

static void bench_lines(double min_s)
{
    enum { L = 576 };
    static uint8_t line[1440], code[L][MARVIN_ACAPLINE_BOUND(1440)];
    static size_t len[L];
    size_t tot = 0;
    for (unsigned i = 0; i < L; i++) {
        acap_row(NULL, 0, i, line, 1440);
        marvin_acapline_encode(line, 1440, code[i], sizeof(code[i]), &len[i]);
        tot += len[i];
    }
    double t0 = now_s(), t = 0;
    unsigned n = 0;
    do {
        for (unsigned i = 0; i < L; i++)
            if (marvin_acapline_decode(code[i], len[i], line, 1440) != 0)
                exit(1);
        n++;
        t = now_s() - t0;
    } while (t < min_s);
    double ms = (double)n * L * 1440 / t / 1e6;
    printf("acap-line  %8.1f M samples/s   %6.2fx real time (20.7 M)  coded %.2fx            [%u runs]\n", ms, ms / 20.7,
           L * 1440.0 / (double)tot, n);
}

int main(int argc, char **argv)
{
    unsigned frames = 25;
    double secs = 3;
    const char *u8 = NULL;
    long long skip = 0;
    int yodd = 0;
    int threads[16] = { 1, 2, 4, 0 }, nthreads = 4;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            frames = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
            secs = atof(argv[++i]);
        else if (!strcmp(argv[i], "--u8") && i + 1 < argc)
            u8 = argv[++i];
        else if (!strcmp(argv[i], "--skip") && i + 1 < argc)
            skip = atoll(argv[++i]);
        else if (!strcmp(argv[i], "--yodd"))
            yodd = 1;
        else if (!strcmp(argv[i], "--batch") && i + 1 < argc)
            g_batch = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) {
            nthreads = 0;
            for (char *q = argv[++i]; *q && nthreads < 16;) {
                threads[nthreads++] = (int)strtol(q, &q, 10);
                if (*q == ',')
                    q++;
                else if (*q)
                    break;
            }
        }
        else if (!strcmp(argv[i], "--quick")) {
            frames = 4;
            secs = 0.2;
        } else {
            fprintf(stderr, "usage: anabench [--frames N] [--seconds S] [--threads 1,2,4,0] [--batch N] "
                            "[--u8 FILE [--skip BYTES] [--yodd]] [--quick]\n");
            return 2;
        }
    }
    if (!frames)
        frames = 1;
    (void)sy_yuy2_row;   /* codec_synth.h's BT.656 renderer: not used here */

    /* araw stream */
    src_t src;
    memset(&src, 0, sizeof(src));
    if (u8) {
        src.u8 = fopen(u8, "rb");
        if (!src.u8) {
            perror(u8);
            return 2;
        }
        if (skip)
            fseek(src.u8, (long)skip, SEEK_SET);
        src.yodd = yodd;
    } else {
        src.pic = malloc(sizeof(sy_pic));
        if (!src.pic)
            return 2;
        sy_make(src.pic, 7);
        sy_bandlimit_vhs(src.pic);
    }
    pkz_t z;
    memset(&z, 0, sizeof(z));
    z.boundary = -1;
    z.design = MARVIN_FPKT_DESIGN_ARAW;
    uint64_t raw_bytes = 0, coded = 0;
    double tg = now_s();
    make_araw(&z, &src, frames, &raw_bytes, &coded);
    tg = now_s() - tg;
    if (src.u8)
        fclose(src.u8);
    double content_s = frames / 25.0;
    printf("anabench: %u PAL frames (%.2f s of content) from %s; coded %.2fx (%llu -> %llu bytes), %llu packets "
           "(reference encoder %.2f s)\n", frames, content_s, u8 ? u8 : "synthetic VHS-like S-Video",
           (double)raw_bytes / (double)(coded ? coded : 1), (unsigned long long)raw_bytes, (unsigned long long)coded,
           (unsigned long long)z.npk, tg);

    print_load("before");
    sink_t s;
    unsigned reps, workers = 0;
    double t;
    for (int ti = 0; ti < nthreads; ti++) {
        t = run_rawdec(&z.recs, threads[ti], secs, &reps, &workers);
        printf("araw-dec   threads %-4d (%u workers) %8.1f MB/s raw out  %6.2fx real time  [%u runs, batch %d]\n",
               threads[ti], workers, (double)raw_bytes / t / 1e6, content_s / t, reps, g_batch);
        t = run_full(&z.pk, MARVIN_ANACAP_ARAW, threads[ti], secs, &s, &reps);
        if (s.raw != raw_bytes) {
            fprintf(stderr, "anabench: raw bytes out %llu != in %llu\n", (unsigned long long)s.raw,
                    (unsigned long long)raw_bytes);
            return 1;
        }
        printf("araw-full  threads %-4d (%u workers) %8.1f MB/s raw out  %6.2fx real time  [%u runs, %llu slots]\n",
               threads[ti], workers, (double)raw_bytes / t / 1e6, content_s / t, reps, (unsigned long long)s.slots);
    }
    t = run_acap_only(&z.recs, secs, &reps);
    printf("araw-acap  %8.1f MB/s raw out  %6.2fx real time  %5.2f ns/sample (Y+C)  [%u runs]\n",
           (double)raw_bytes / t / 1e6, content_s / t, t / (double)raw_bytes * 1e9, reps);

    /* acap: BT.656 */
    bench_lines(secs);
    buf_t ap;
    memset(&ap, 0, sizeof(ap));
    asyn_t a;
    asyn_init(&a, 0, 0);
    a.row = acap_row;
    a.on_packet = acap_pkt;
    a.user = &ap;
    asyn_start(&a);
    asyn_run(&a, (int64_t)(frames + 0.5) * 625 * 864);
    asyn_pad(&a);
    t = run_full(&ap, MARVIN_ANACAP_ACAP, 1, secs, &s, &reps);
    double bytes = (double)a.lines_video * 1440;
    printf("acap-full  %8.1f MB/s video    %6.2fx real time  %5.2f ns/byte            [%u runs, %llu slots, %llu good]\n",
           bytes / t / 1e6, (frames + 0.5) / 25.0 / t, t / bytes * 1e9, reps, (unsigned long long)s.slots,
           (unsigned long long)s.frames_good);
    printf("needed: araw 27.0 MB/s (1.00x), acap 20.7 MB/s of lines (1.00x)\n");
    print_load("after");
    free(z.pk.p);
    free(z.recs.p);
    free(ap.p);
    free(src.pic);
    return 0;
}
