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

/* MarvinRawCapture: raw SAA7113 ADC samples (+ AC'97 audio) from a 700-USB with the rawcap FPGA
 * design, for software decoding (cvbs-decode / vhs-decode and the like). docs/rawcap.md.
 *
 * The USB thread only copies packets into a ring; a writer thread parses them (rawcap_stream.c)
 * and writes the files, so a slow disk cannot stall the transfers. */

#include "pin_devsel.h"
#include "pin_exe_dir.h"
#include "pin_log.h"
#include "pinnacle_cfg.h"
#include "pinnacle_enum.h"
#include "pinnacle_lock.h"
#include "pinnacle_rawcap.h"
#include "rawcap_stream.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#define DIR_SEP "\\"
#else
#define DIR_SEP "/"
#endif

#define BITSTREAM_BYTES 78422
#define EXIT_OK 0
#define EXIT_USAGE 1
#define EXIT_DEVICE 2
#define EXIT_STREAM 4

static volatile int g_stop;
static int g_debug;

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static void log_sink(pin_log_level_t level, const char *msg, void *user)
{
    (void)user;
    if (level == PIN_LOG_DEBUG && !g_debug)
        return;
    fwrite(msg, 1, strlen(msg), stderr);
}

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void usage(void)
{
    fprintf(stderr,
"MarvinRawCapture: raw ADC samples of the SAA7113 (bypass mode, VIPB = 1) and line-in audio from\n"
"a Pinnacle Studio 700-USB, with the rawcap FPGA design (firmware/fpga-rawcap.bin).\n"
"\n"
"Usage: MarvinRawCapture [options] [-o BASE]\n"
"\n"
"Without -o it only shows the data rate and statistics. With -o it writes\n"
"  BASE.u8    video samples, 8 bits each, in capture order (S-Video: Y and C alternate)\n"
"  BASE.wav   audio, 48 kHz stereo s16\n"
"  BASE.txt   what was captured: rates, format, counters, the audio/video clock ratio\n"
"  BASE.stamps.csv  one line per audio packet: the WAV frame index of its first frame and the\n"
"             video sample-pair index (LLC/2 clock) at that frame, so audio maps onto video\n"
"  BASE.clock.csv   once a second: host time, audio frames and the last stamp seen on the USB,\n"
"             and the decoder status (both clocks against the host's)\n"
"\n"
"Input:\n"
"  -i composite|svideo   (default composite). Composite: one ADC; S-Video: Y and C ADCs, the\n"
"                        two bytes of each LLC/2 period are Y and C\n"
"  --std S               pal (default), ntsc, pal-m, pal-n, pal-60, ntsc-443, ntsc-j, secam:\n"
"                        sets the decoder's line-lock and so the sample clock (LLC/2 =\n"
"                        864 x line rate for 50 Hz, 858 x for 60 Hz: 13.5 MHz)\n"
"  --gain DB             fixed front-end gain -3..6 dB instead of the AGC\n"
"  --free-run            SAA7113 HPLL = 1: the horizontal PLL open, so the sample clock runs at\n"
"                        its nominal rate from the decoder's crystal instead of following the\n"
"                        input's line rate\n"
"  --saa-reg RR=VV       write SAA7113 register RR (hex) after the setup; repeatable (experiments)\n"
"Format:\n"
"  --bits 8|7|6          bits per sample on the USB (default 8)\n"
"  --round               reduce by rounding to nearest (default: truncate)\n"
"  --decimate first|second  keep one byte of each LLC/2 period (13.5 MS/s; composite needs only\n"
"                        one: the ADC runs at LLC/2)\n"
"  --no-audio, --no-video\n"
"  --test-pattern        a counter from the FPGA instead of the ADC (checks the path)\n"
"  --adc-lsb             the ADCs' 8 low bits instead of the 8 high bits\n"
"Run:\n"
"  -d ID                 device id or serial (default: the first free 700-class unit)\n"
"  -t, --duration SEC    stop after SEC seconds (default: until Ctrl-C)\n"
"  -o BASE               output files (see above)\n"
"  --packets FILE        also write the raw 512-byte packet stream\n"
"  --bitstream FILE      FPGA image (default firmware/fpga-rawcap.bin next to the program)\n"
"  --fifo-reg N          design register 04 (FX2 flag select/polarity), for bring-up tests\n"
"  --transfers N, --transfer-kb N   USB queue (default 32 x 256 KB)\n"
"  --debug\n");
}

/* ------------------------------------------------------------------ ring buffer */

typedef struct {
    uint8_t *buf;
    size_t cap, head, tail;   /* head: write position, tail: read position (bytes, monotonically) */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
    uint64_t host_overflow_bytes;
} ring_t;

static int ring_push(ring_t *r, const uint8_t *d, size_t n)
{
    pthread_mutex_lock(&r->mu);
    if (r->cap - (r->head - r->tail) < n) {
        r->host_overflow_bytes += n;
        pthread_mutex_unlock(&r->mu);
        return -1;
    }
    size_t pos = r->head % r->cap, first = r->cap - pos < n ? r->cap - pos : n;
    memcpy(r->buf + pos, d, first);
    if (first < n)
        memcpy(r->buf, d + first, n - first);
    r->head += n;
    pthread_cond_signal(&r->cv);
    pthread_mutex_unlock(&r->mu);
    return 0;
}

/* ------------------------------------------------------------------ writer */

typedef struct {
    ring_t ring;
    rawcap_parser_t parser;
    FILE *video, *audio, *packets, *stamps;
    uint64_t audio_bytes;
    /* audio time stamps (video pair clock, unwrapped) against the WAV frame index: a least-squares
     * line, x = frame index, y = pairs, both relative to the first stamp */
    int st_have;
    uint32_t st_last32;
    uint64_t st_pairs, st_frames;
    double st_x0, st_y0, st_n, st_sx, st_sy, st_sxx, st_sxy;
    double st_dev_max;   /* largest |stamp step - 125 x nominal ratio| in pairs */
    uint8_t last[2];
    int have_last;
    int decimated, test_pattern;
    uint8_t fmt;
    uint64_t fill_samples;
    /* per-phase statistics (even / odd sample) */
    uint64_t ph_n[2], ph_sum[2], ph_low[2];   /* ph_low: samples below 32 (sync tips: Y only) */
    uint8_t ph_min[2], ph_max[2];
    uint64_t sample_index;
    /* test pattern check */
    int tp_have;
    uint8_t tp_prev;
    uint64_t tp_errors, tp_checked;
    uint64_t usb_bytes;
    int write_error;
} writer_t;

/* The design's test pattern is a byte counter at the LLC rate (pairs: even, odd); with decimation
 * every second value. Each sample must be rawcap_reduce() of the next counter value; the counter is
 * found again (all 256 start values tried) after a gap or a mismatch. */
static void tp_check(writer_t *w, const uint8_t *s, size_t n)
{
    unsigned step = w->decimated ? 2 : 1;
    size_t i = 0;
    while (i < n) {
        if (!w->tp_have) {
            size_t m = n - i < 32 ? n - i : 32;
            if (m < 8)
                return;
            int found = -1;
            for (int c = 0; c < 256 && found < 0; c++) {
                size_t k = 0;
                while (k < m && rawcap_reduce((uint8_t)(c + k * step), w->fmt) == s[i + k])
                    k++;
                if (k == m)
                    found = c;
            }
            if (found < 0) {
                if (w->tp_errors < 5) {
                    fprintf(stderr, "\ntest pattern: no counter matches at sample %llu:",
                            (unsigned long long)(w->sample_index + i));
                    for (size_t k = 0; k < m; k++)
                        fprintf(stderr, " %02x", s[i + k]);
                    fprintf(stderr, "\n");
                }
                w->tp_errors++;
                i += m;
                continue;
            }
            w->tp_prev = (uint8_t)found;
            w->tp_have = 1;
        }
        w->tp_checked++;
        if (rawcap_reduce(w->tp_prev, w->fmt) != s[i]) {
            if (w->tp_errors < 5)
                fprintf(stderr, "\ntest pattern: sample %llu is %02x, expected %02x (counter %02x)\n",
                        (unsigned long long)(w->sample_index + i), s[i], rawcap_reduce(w->tp_prev, w->fmt),
                        w->tp_prev);
            w->tp_errors++;
            w->tp_have = 0;
        } else
            w->tp_prev = (uint8_t)(w->tp_prev + step);
        i++;
    }
}

static void on_video(void *user, const uint8_t *s, size_t n)
{
    writer_t *w = user;
    if (w->video && fwrite(s, 1, n, w->video) != n)
        w->write_error = 1;
    for (size_t i = 0; i < n; i++) {
        int ph = (int)((w->sample_index + i) & 1);
        uint8_t v = s[i];
        if (!w->ph_n[ph] || v < w->ph_min[ph]) w->ph_min[ph] = v;
        if (!w->ph_n[ph] || v > w->ph_max[ph]) w->ph_max[ph] = v;
        w->ph_n[ph]++;
        w->ph_sum[ph] += v;
        w->ph_low[ph] += v < 32;
    }
    if (w->test_pattern)
        tp_check(w, s, n);
    w->sample_index += n;
    if (n >= 2) {
        w->last[0] = s[n - 2];
        w->last[1] = s[n - 1];
        w->have_last = 1;
    }
}

static void on_gap(void *user, uint64_t pairs, int saturated)
{
    writer_t *w = user;
    uint64_t n = w->decimated ? pairs : pairs * 2;
    w->tp_have = 0;
    fprintf(stderr, "\nwarning: the FPGA dropped %llu sample pairs%s (USB too slow); filled in\n",
            (unsigned long long)pairs, saturated ? " or more" : "");
    if (!w->video)
        return;
    /* keep the time base: repeat the last values (the pair phase stays right) */
    uint8_t fill[1024];
    for (size_t i = 0; i < sizeof(fill); i++)
        fill[i] = w->have_last ? w->last[(w->decimated ? 1 : (i & 1))] : 0x80;
    w->fill_samples += n;
    w->sample_index += n;
    while (n) {
        size_t k = n < sizeof(fill) ? (size_t)n : sizeof(fill);
        if (fwrite(fill, 1, k, w->video) != k)
            w->write_error = 1;
        n -= k;
    }
}

static void on_audio(void *user, const int16_t *lr, size_t frames, uint32_t ts)
{
    writer_t *w = user;
    if (!w->st_have) {
        w->st_have = 1;
        w->st_pairs = ts;
    } else {
        uint32_t step = ts - w->st_last32;   /* the u32 wraps after ~318 s at 13.5 MHz */
        double dev = (double)step - (double)frames * (13.5e6 / 48000.0);
        if (dev < 0) dev = -dev;
        if (dev > w->st_dev_max) w->st_dev_max = dev;
        w->st_pairs += step;
    }
    w->st_last32 = ts;
    double x = (double)w->st_frames, y = (double)w->st_pairs;
    if (w->st_n == 0) { w->st_x0 = x; w->st_y0 = y; }
    x -= w->st_x0; y -= w->st_y0;
    w->st_n += 1; w->st_sx += x; w->st_sy += y; w->st_sxx += x * x; w->st_sxy += x * y;
    if (w->stamps)
        fprintf(w->stamps, "%llu,%llu\n", (unsigned long long)w->st_frames, (unsigned long long)w->st_pairs);
    w->st_frames += frames;
    if (!w->audio)
        return;
    uint8_t b[RAWCAP_AUDIO_FRAMES * 4];
    for (size_t i = 0; i < frames * 2; i++) {
        b[2 * i] = (uint8_t)lr[i];
        b[2 * i + 1] = (uint8_t)((uint16_t)lr[i] >> 8);
    }
    if (fwrite(b, 1, frames * 4, w->audio) != frames * 4)
        w->write_error = 1;
    w->audio_bytes += frames * 4;
}

static void on_seq_gap(void *user, uint32_t expected, uint32_t got)
{
    writer_t *w = user;
    w->tp_have = 0;
    fprintf(stderr, "\nwarning: packet sequence gap: expected %u, got %u\n", expected, got);
}

static void *writer_main(void *arg)
{
    writer_t *w = arg;
    ring_t *r = &w->ring;
    uint8_t chunk[RAWCAP_PACKET * 128];
    for (;;) {
        pthread_mutex_lock(&r->mu);
        while (r->head == r->tail && !r->done)
            pthread_cond_wait(&r->cv, &r->mu);
        size_t avail = r->head - r->tail;
        if (!avail && r->done) {
            pthread_mutex_unlock(&r->mu);
            break;
        }
        size_t n = avail < sizeof(chunk) ? avail : sizeof(chunk);
        size_t pos = r->tail % r->cap, first = r->cap - pos < n ? r->cap - pos : n;
        memcpy(chunk, r->buf + pos, first);
        if (first < n)
            memcpy(chunk + first, r->buf, n - first);
        pthread_mutex_unlock(&r->mu);

        if (w->packets && fwrite(chunk, 1, n, w->packets) != n)
            w->write_error = 1;
        for (size_t o = 0; o + RAWCAP_PACKET <= n; o += RAWCAP_PACKET)
            rawcap_parse_packet(&w->parser, chunk + o);

        pthread_mutex_lock(&r->mu);
        r->tail += n;
        pthread_mutex_unlock(&r->mu);
    }
    return NULL;
}

/* ------------------------------------------------------------------ files */

static void wav_header(FILE *f, uint32_t data_bytes)
{
    uint8_t h[44];
    uint32_t rate = 48000, byte_rate = rate * 4;
    memcpy(h, "RIFF", 4);
    uint32_t riff = 36 + data_bytes;
    for (int i = 0; i < 4; i++) h[4 + i] = (uint8_t)(riff >> (8 * i));
    memcpy(h + 8, "WAVEfmt ", 8);
    h[16] = 16; h[17] = h[18] = h[19] = 0;
    h[20] = 1; h[21] = 0; h[22] = 2; h[23] = 0;
    for (int i = 0; i < 4; i++) h[24 + i] = (uint8_t)(rate >> (8 * i));
    for (int i = 0; i < 4; i++) h[28 + i] = (uint8_t)(byte_rate >> (8 * i));
    h[32] = 4; h[33] = 0; h[34] = 16; h[35] = 0;
    memcpy(h + 36, "data", 4);
    for (int i = 0; i < 4; i++) h[40 + i] = (uint8_t)(data_bytes >> (8 * i));
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof(h), f);
}

static long long file_size(const char *p)
{
    struct stat sb;
    return stat(p, &sb) == 0 ? (long long)sb.st_size : -1;
}

static int find_bitstream(char *path, size_t cap)
{
    char base[1000], p[1100];
    if (pin_exe_dir(base, sizeof(base)) == 0) {
        snprintf(p, sizeof(p), "%s" DIR_SEP "firmware" DIR_SEP PINNACLE_RAWCAP_BITSTREAM, base);
        if (file_size(p) == BITSTREAM_BYTES) {
            snprintf(path, cap, "%s", p);
            return 0;
        }
    }
    snprintf(p, sizeof(p), "firmware" DIR_SEP PINNACLE_RAWCAP_BITSTREAM);
    if (file_size(p) == BITSTREAM_BYTES) {
        snprintf(path, cap, "%s", p);
        return 0;
    }
    return -1;
}

static int parse_std(const char *s, pinnacle_std_t *out)
{
    static const struct { const char *n; pinnacle_std_t v; } t[] = {
        { "pal", PINNACLE_STD_PAL }, { "ntsc", PINNACLE_STD_NTSC }, { "pal-m", PINNACLE_STD_PAL_M },
        { "pal-n", PINNACLE_STD_PAL_N }, { "pal-60", PINNACLE_STD_PAL_60 },
        { "ntsc-443", PINNACLE_STD_NTSC_443 }, { "ntsc-j", PINNACLE_STD_NTSC_J },
        { "secam", PINNACLE_STD_SECAM },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (!strcmp(s, t[i].n)) {
            *out = t[i].v;
            return 0;
        }
    return -1;
}

/* ------------------------------------------------------------------ USB callback */

typedef struct {
    writer_t *w;
    double t_end;
    /* seen by the USB thread, read by the main loop (once a second, a torn read only blurs one
     * line of BASE.clock.csv) */
    pthread_mutex_t mu;
    uint64_t a_frames;        /* audio frames in the packets received so far */
    uint32_t a_last_ts;       /* the last audio packet's stamp */
    double a_last_t;          /* host time when that packet arrived */
} cbctx_t;

static int on_data(void *user, const uint8_t *d, size_t n)
{
    cbctx_t *c = user;
    c->w->usb_bytes += n;
    double now = -1;
    for (size_t o = 0; o + RAWCAP_PACKET <= n; o += RAWCAP_PACKET) {
        const uint8_t *p = d + o;
        if (p[0] != 0x41)
            continue;
        if (now < 0)
            now = mono_s();
        pthread_mutex_lock(&c->mu);
        c->a_frames += (uint32_t)(p[6] | (p[7] << 8));
        c->a_last_ts = (uint32_t)(p[8] | (p[9] << 8) | (p[10] << 16) | ((uint32_t)p[11] << 24));
        c->a_last_t = now;
        pthread_mutex_unlock(&c->mu);
    }
    ring_push(&c->w->ring, d, n);
    return 0;
}

typedef struct {
    pinnacle_rawcap_t *r;
    cbctx_t *cb;
    pinnacle_status_t st;
    int transfers, transfer_bytes;
} usb_thread_t;

static void *usb_main(void *arg)
{
    usb_thread_t *u = arg;
    u->st = pinnacle_rawcap_read_loop(u->r, (unsigned)u->transfers, (unsigned)u->transfer_bytes, on_data,
                                      u->cb, &g_stop);
    return NULL;
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    pinnacle_rawcap_config_t cfg;
    pinnacle_rawcap_config_defaults(&cfg);
    const char *device = NULL, *base = NULL, *packets_path = NULL, *bitstream_opt = NULL;
    double duration = 0;
    int transfers = 32, transfer_kb = 256;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEEDV() do { if (!v) { fprintf(stderr, "error: %s needs a value\n", a); return EXIT_USAGE; } i++; } while (0)
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return EXIT_OK; }
        else if (!strcmp(a, "-i")) {
            NEEDV();
            if (!strcmp(v, "composite")) cfg.analog.input = PINNACLE_INPUT_COMPOSITE;
            else if (!strcmp(v, "svideo") || !strcmp(v, "s-video")) cfg.analog.input = PINNACLE_INPUT_SVIDEO;
            else { fprintf(stderr, "error: -i composite or svideo\n"); return EXIT_USAGE; }
        } else if (!strcmp(a, "--std")) {
            NEEDV();
            if (parse_std(v, &cfg.analog.standard)) { fprintf(stderr, "error: unknown standard %s\n", v); return EXIT_USAGE; }
            cfg.analog.fixed_field_rate = 1;
        } else if (!strcmp(a, "--gain")) {
            NEEDV();
            cfg.analog.picture.video_agc = 0;
            cfg.analog.picture.video_gain = (int)(atof(v) * 10);
        } else if (!strcmp(a, "--bits")) {
            NEEDV();
            cfg.bits = atoi(v);
            if (cfg.bits != 8 && cfg.bits != 7 && cfg.bits != 6) { fprintf(stderr, "error: --bits 8, 7 or 6\n"); return EXIT_USAGE; }
        } else if (!strcmp(a, "--round")) cfg.round = 1;
        else if (!strcmp(a, "--decimate")) {
            NEEDV();
            cfg.decimate = 1;
            if (!strcmp(v, "second")) cfg.keep_second = 1;
            else if (strcmp(v, "first")) { fprintf(stderr, "error: --decimate first or second\n"); return EXIT_USAGE; }
        } else if (!strcmp(a, "--no-audio")) cfg.audio = 0;
        else if (!strcmp(a, "--no-video")) cfg.video = 0;
        else if (!strcmp(a, "--test-pattern")) cfg.test_pattern = 1;
        else if (!strcmp(a, "--adc-lsb")) cfg.adc_lsb = 1;
        else if (!strcmp(a, "--free-run")) cfg.free_run = 1;
        else if (!strcmp(a, "--saa-reg")) {
            NEEDV();
            unsigned rg, vl;
            if (sscanf(v, "%x=%x", &rg, &vl) != 2 || rg > 0xff || vl > 0xff || cfg.saa_extra_n >= 16) {
                fprintf(stderr, "error: --saa-reg RR=VV (hex), at most 16\n");
                return EXIT_USAGE;
            }
            cfg.saa_extra[cfg.saa_extra_n][0] = (uint8_t)rg;
            cfg.saa_extra[cfg.saa_extra_n++][1] = (uint8_t)vl;
        }
        else if (!strcmp(a, "-d")) { NEEDV(); device = v; }
        else if (!strcmp(a, "-t") || !strcmp(a, "--duration")) { NEEDV(); duration = atof(v); }
        else if (!strcmp(a, "-o")) { NEEDV(); base = v; }
        else if (!strcmp(a, "--packets")) { NEEDV(); packets_path = v; }
        else if (!strcmp(a, "--bitstream")) { NEEDV(); bitstream_opt = v; }
        else if (!strcmp(a, "--fifo-reg")) { NEEDV(); cfg.fifo_reg = (int)strtol(v, NULL, 0); }
        else if (!strcmp(a, "--transfers")) { NEEDV(); transfers = atoi(v); }
        else if (!strcmp(a, "--transfer-kb")) { NEEDV(); transfer_kb = atoi(v); }
        else if (!strcmp(a, "--debug")) g_debug = 1;
        else { fprintf(stderr, "error: unknown option %s (--help)\n", a); return EXIT_USAGE; }
#undef NEEDV
    }
    if (!cfg.video && !cfg.audio) {
        fprintf(stderr, "error: nothing to capture\n");
        return EXIT_USAGE;
    }
    pin_log_set_sink(log_sink, NULL);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    char bitstream[1200];
    if (bitstream_opt) {
        if (file_size(bitstream_opt) != BITSTREAM_BYTES) {
            fprintf(stderr, "error: %s is not a %d-byte FPGA image\n", bitstream_opt, BITSTREAM_BYTES);
            return EXIT_USAGE;
        }
        snprintf(bitstream, sizeof(bitstream), "%s", bitstream_opt);
    } else if (find_bitstream(bitstream, sizeof(bitstream)) != 0) {
        fprintf(stderr, "error: firmware" DIR_SEP PINNACLE_RAWCAP_BITSTREAM " not found next to the program\n");
        return EXIT_DEVICE;
    }

    char id[PINNACLE_ENUM_ID_MAX] = "", err[512];
    pin_device_info_t info;
    if (pin_devsel_choose(PINNACLE_OUT_ANALOG, device, id, sizeof(id), &info, err, sizeof(err)) != 0) {
        fprintf(stderr, "error: %s\n", err);
        return EXIT_DEVICE;
    }
    pinnacle_lock_t *lock = NULL;
    pinnacle_status_t st = pinnacle_lock_acquire(id, &lock);
    if (st != PINNACLE_OK) {
        fprintf(stderr, "error: the device %s is %s\n", id, st == PINNACLE_ERR_BUSY ? "in use" : "not lockable");
        return EXIT_DEVICE;
    }
    pinnacle_device_t dev;
    memset(&dev, 0, sizeof(dev));
    if ((st = pinnacle_open_by_id(&dev, id)) != PINNACLE_OK) {
        fprintf(stderr, "error: cannot open %s: %s\n", id, pinnacle_strerror(st));
        pinnacle_lock_release(lock);
        return EXIT_DEVICE;
    }
    fprintf(stderr, "Device: %s (%s)\n", dev.model ? dev.model->name : info.name, id);

    int code = EXIT_OK;
    pinnacle_rawcap_t r;
    if ((st = pinnacle_rawcap_open(&r, &dev, bitstream, &cfg)) != PINNACLE_OK) {
        fprintf(stderr, "error: bring-up failed: %s\n", pinnacle_strerror(st));
        code = EXIT_DEVICE;
        goto out_dev;
    }
    pinnacle_lock_update(lock, PINNACLE_LOCK_CAPTURING, dev.guid_hi, dev.guid_lo);

    writer_t w;
    memset(&w, 0, sizeof(w));
    w.decimated = cfg.decimate;
    w.test_pattern = cfg.test_pattern;
    w.fmt = pinnacle_rawcap_format_reg(&cfg);
    w.ring.cap = (size_t)256 << 20;
    w.ring.buf = malloc(w.ring.cap);
    if (!w.ring.buf) {
        fprintf(stderr, "error: out of memory\n");
        code = EXIT_DEVICE;
        goto out_dev;
    }
    pthread_mutex_init(&w.ring.mu, NULL);
    pthread_cond_init(&w.ring.cv, NULL);
    rawcap_sink_t sink = { on_video, on_gap, on_audio, on_seq_gap, &w };
    rawcap_parser_init(&w.parser, &sink);

    char path[1200];
    if (base) {
        if (cfg.video) {
            snprintf(path, sizeof(path), "%s.u8", base);
            if (!(w.video = fopen(path, "wb"))) { perror(path); code = EXIT_USAGE; goto out_dev; }
        }
        if (cfg.audio) {
            snprintf(path, sizeof(path), "%s.wav", base);
            if (!(w.audio = fopen(path, "wb"))) { perror(path); code = EXIT_USAGE; goto out_dev; }
            wav_header(w.audio, 0);
            snprintf(path, sizeof(path), "%s.stamps.csv", base);
            if (!(w.stamps = fopen(path, "w"))) { perror(path); code = EXIT_USAGE; goto out_dev; }
            fprintf(w.stamps, "wav_frame,video_pair\n");
        }
    }
    FILE *clockf = NULL;
    if (base && cfg.audio) {
        snprintf(path, sizeof(path), "%s.clock.csv", base);
        if (!(clockf = fopen(path, "w"))) { perror(path); code = EXIT_USAGE; goto out_dev; }
        fprintf(clockf, "host_s,usb_bytes,audio_frames,last_stamp_host_s,last_stamp_pair_u32,decoder_status\n");
    }
    if (packets_path && !(w.packets = fopen(packets_path, "wb"))) {
        perror(packets_path);
        code = EXIT_USAGE;
        goto out_dev;
    }

    pthread_t wt, ut;
    pthread_create(&wt, NULL, writer_main, &w);
    cbctx_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.w = &w;
    pthread_mutex_init(&cb.mu, NULL);
    /* the reads are queued before the design starts sending, so its first packets have somewhere
     * to go (the FX2 holds only 2 KB, the FPGA ~4 KB) */
    usb_thread_t ut_arg = { &r, &cb, PINNACLE_OK, transfers, transfer_kb * 1024 };
    pthread_create(&ut, NULL, usb_main, &ut_arg);
    {
        struct timespec ts = { 0, 100000000L };
        nanosleep(&ts, NULL);
    }
    if ((st = pinnacle_rawcap_start(&r)) != PINNACLE_OK) {
        fprintf(stderr, "error: cannot start the stream: %s\n", pinnacle_strerror(st));
        code = EXIT_DEVICE;
        g_stop = 1;
    }
    double t0 = mono_s(), t_last = t0;
    uint64_t bytes_last = 0;
    fprintf(stderr, "Capturing %s%s, %d bits%s%s%s; Ctrl-C stops\n",
            cfg.analog.input == PINNACLE_INPUT_SVIDEO ? "S-Video (Y/C)" : "composite",
            cfg.test_pattern ? " test pattern" : "", cfg.bits, cfg.round ? " rounded" : "",
            cfg.decimate ? (cfg.keep_second ? ", 2nd byte of each pair" : ", 1st byte of each pair") : "",
            cfg.audio ? ", audio" : "");
    int started = 1;
    while (!g_stop) {
        struct timespec ts = { 0, 200000000L };
        nanosleep(&ts, NULL);
        double now = mono_s();
        if (duration > 0 && now - t0 >= duration)
            g_stop = 1;
        if (now - t_last >= 1.0) {
            uint64_t b = w.usb_bytes;
            pinnacle_rawcap_status_t s;
            /* I2C reads go through the config endpoint, not EP 0x82: safe while streaming */
            int have_s = pinnacle_rawcap_get_status(&r, &s) == PINNACLE_OK;
            fprintf(stderr, "\r%6.1f s  %5.2f MB/s  pkts V %llu A %llu  drops %llu  seq gaps %llu  host ovf %llu MB",
                    now - t0, (b - bytes_last) / (now - t_last) / 1e6,
                    (unsigned long long)w.parser.video_packets, (unsigned long long)w.parser.audio_packets,
                    (unsigned long long)w.parser.dropped_pairs, (unsigned long long)w.parser.seq_gaps,
                    (unsigned long long)(w.ring.host_overflow_bytes >> 20));
            if (have_s)
                fprintf(stderr, "  fifo %4u  dec %02x%s%s", s.fifo_words, s.decoder_status,
                        (s.decoder_status & 0x40) ? " NOLOCK" : "", s.llc_alive ? "" : " NO-LLC");
            if (clockf) {
                pthread_mutex_lock(&cb.mu);
                uint64_t af = cb.a_frames;
                uint32_t ats = cb.a_last_ts;
                double at = cb.a_last_t;
                pthread_mutex_unlock(&cb.mu);
                fprintf(clockf, "%.6f,%llu,%llu,%.6f,%u,%s%02x\n", now - t0, (unsigned long long)b,
                        (unsigned long long)af, at > 0 ? at - t0 : 0.0, ats, have_s ? "" : "-",
                        have_s ? s.decoder_status : 0);
            }
            fprintf(stderr, "   ");
            if (g_debug)
                fprintf(stderr, "\n");
            bytes_last = b;
            t_last = now;
        }
    }
    double elapsed = mono_s() - t0;
    if (started)
        pthread_join(ut, NULL);
    pinnacle_rawcap_status_t fin;
    int have_fin = pinnacle_rawcap_get_status(&r, &fin) == PINNACLE_OK;
    pinnacle_rawcap_stop(&r);
    pthread_mutex_lock(&w.ring.mu);
    w.ring.done = 1;
    pthread_cond_signal(&w.ring.cv);
    pthread_mutex_unlock(&w.ring.mu);
    pthread_join(wt, NULL);
    fprintf(stderr, "\n");
    if (started && ut_arg.st != PINNACLE_OK) {
        fprintf(stderr, "error: USB read: %s\n", pinnacle_strerror(ut_arg.st));
        code = EXIT_STREAM;
    }

    rawcap_parser_t *p = &w.parser;
    double sps = cfg.decimate ? 13.5e6 : 27e6;
    fprintf(stderr, "%.1f s, %.1f MB, %.2f MB/s; packets: %llu video, %llu audio, %llu bad, %llu seq gaps "
            "(%llu lost)\n", elapsed, w.usb_bytes / 1e6, elapsed > 0 ? w.usb_bytes / elapsed / 1e6 : 0,
            (unsigned long long)p->video_packets, (unsigned long long)p->audio_packets,
            (unsigned long long)p->bad_packets, (unsigned long long)p->seq_gaps,
            (unsigned long long)p->lost_packets);
    fprintf(stderr, "video: %llu samples (%.2f s at %.1f MS/s nominal), %llu pairs dropped by the FPGA "
            "(%llu filled), host ring overflow %llu bytes\n",
            (unsigned long long)p->video_samples, p->video_samples / sps, sps / 1e6,
            (unsigned long long)p->dropped_pairs, (unsigned long long)w.fill_samples,
            (unsigned long long)w.ring.host_overflow_bytes);
    for (int ph = 0; ph < 2; ph++)
        if (w.ph_n[ph])
            fprintf(stderr, "  %s samples: min %3u  max %3u  mean %6.2f\n", ph ? "odd " : "even", w.ph_min[ph],
                    w.ph_max[ph], (double)w.ph_sum[ph] / w.ph_n[ph]);
    if (cfg.analog.input == PINNACLE_INPUT_SVIDEO && !cfg.decimate && !cfg.test_pattern && w.ph_n[0] && w.ph_n[1])
        fprintf(stderr, "  Y is the %s sample of each pair (it has the sync tips)\n",
                w.ph_low[0] > w.ph_low[1] ? "even" : "odd");
    if (cfg.test_pattern)
        fprintf(stderr, "test pattern: %llu checked, %llu wrong\n", (unsigned long long)w.tp_checked,
                (unsigned long long)w.tp_errors);
    fprintf(stderr, "audio: %llu frames (%.2f s)%s\n", (unsigned long long)p->audio_frames, p->audio_frames / 48000.0,
            p->audio_overflow ? ", OVERFLOW in the FPGA" : "");
    /* pairs per audio frame from the stamps; nominal 13.5 MHz / 48 kHz = 281.25 */
    double slope = 0, ppm = 0;
    int have_slope = 0;
    {
        double d = w.st_n * w.st_sxx - w.st_sx * w.st_sx;
        if (w.st_n >= 10 && d > 0) {
            slope = (w.st_n * w.st_sxy - w.st_sx * w.st_sy) / d;
            ppm = (slope / (13.5e6 / 48000.0) - 1) * 1e6;
            have_slope = 1;
            fprintf(stderr, "clocks: %.8f video pairs per audio frame (nominal 281.25): LLC/2 vs 48 kHz %+.4f ppm "
                    "(%.0f stamps, largest step deviation %.1f pairs)\n", slope, ppm, w.st_n, w.st_dev_max);
        }
    }
    if (have_fin)
        fprintf(stderr, "design: %u packets sent, %u pairs dropped, status %02x\n", fin.packets, fin.dropped_pairs,
                fin.status);
    if (w.write_error) {
        fprintf(stderr, "error: writing the output failed (disk full?)\n");
        code = EXIT_STREAM;
    }

    if (w.audio) {
        wav_header(w.audio, (uint32_t)w.audio_bytes);
        fclose(w.audio);
    }
    if (w.video)
        fclose(w.video);
    if (w.packets)
        fclose(w.packets);
    if (w.stamps)
        fclose(w.stamps);
    if (clockf)
        fclose(clockf);
    if (base) {
        snprintf(path, sizeof(path), "%s.txt", base);
        FILE *f = fopen(path, "w");
        if (f) {
            int is60 = pinnacle_std_is_60hz(cfg.analog.standard);
            fprintf(f, "source: MarvinRawCapture, SAA7113 ADC bypass (VIPB=1)%s\n", cfg.test_pattern ? ", TEST PATTERN" : "");
            fprintf(f, "input: %s\nstandard: %s\n", cfg.analog.input == PINNACLE_INPUT_SVIDEO ? "svideo" : "composite",
                    pinnacle_std_name(cfg.analog.standard));
            fprintf(f, "video_file: %s.u8\nsample_format: u8 (%d bits on the USB%s, shifted to 8)\n", base, cfg.bits,
                    cfg.round ? ", rounded" : "");
            fprintf(f, "sample_rate_hz: %.0f (line-locked: %d samples per line at the nominal rate)\n", sps,
                    (is60 ? 858 : 864) * (cfg.decimate ? 1 : 2));
            fprintf(f, "layout: %s\n", cfg.decimate ? "one ADC phase per sample"
                    : cfg.analog.input == PINNACLE_INPUT_SVIDEO ? "Y and C interleaved (even/odd: see the statistics)"
                    : "two bytes per ADC sample period (even/odd)");
            for (int ph = 0; ph < 2; ph++)
                if (w.ph_n[ph])
                    fprintf(f, "%s_samples: min %u max %u mean %.2f\n", ph ? "odd" : "even", w.ph_min[ph], w.ph_max[ph],
                            (double)w.ph_sum[ph] / w.ph_n[ph]);
            if (cfg.analog.input == PINNACLE_INPUT_SVIDEO && !cfg.decimate && w.ph_n[0] && w.ph_n[1])
                /* Y spends ~7 % of each line at the sync tips; C stays around 128 (it can touch 0 once, at a
                 * glitch, so the minimum alone does not tell them apart) */
                fprintf(f, "y_phase: %s (the phase with more samples below 32, the sync tips; the pair phase is set when the stream starts)\n",
                        w.ph_low[0] > w.ph_low[1] ? "even" : "odd");
            fprintf(f, "video_samples: %llu\nfilled_samples: %llu\ndropped_pairs: %llu\nseq_gaps: %llu\n",
                    (unsigned long long)p->video_samples + w.fill_samples, (unsigned long long)w.fill_samples,
                    (unsigned long long)p->dropped_pairs, (unsigned long long)p->seq_gaps);
            fprintf(f, "audio_file: %s.wav\naudio_frames: %llu\n", base, (unsigned long long)p->audio_frames);
            fprintf(f, "free_run: %s (SAA7113 reg 0x08 = %02x)\n", cfg.free_run ? "yes, HPLL open" : "no, line-locked",
                    pinnacle_rawcap_saa_reg08(&cfg));
            if (cfg.analog.picture.video_agc)
                fprintf(f, "front_end_gain: AGC\n");
            else
                fprintf(f, "front_end_gain: fixed %.1f dB (SAA7113 0x03-0x05 = %02x %02x %02x)\n",
                        cfg.analog.picture.video_gain / 10.0, pinnacle_saa7113_reg(&cfg.analog, 0x03),
                        pinnacle_saa7113_reg(&cfg.analog, 0x04), pinnacle_saa7113_reg(&cfg.analog, 0x05));
            for (int i = 0; i < cfg.saa_extra_n; i++)
                fprintf(f, "saa7113_extra_write: %02x = %02x\n", cfg.saa_extra[i][0], cfg.saa_extra[i][1]);
            if (cfg.audio)
                fprintf(f, "stamps_file: %s.stamps.csv (wav_frame, video_pair: the LLC/2 pair counter, from 0 at "
                        "stream start, at that WAV frame; video sample = pair x %d)\nclock_file: %s.clock.csv\n",
                        base, cfg.decimate ? 1 : 2, base);
            if (have_slope)
                fprintf(f, "pairs_per_audio_frame: %.8f (nominal 281.25; %+.4f ppm)\nstamp_step_max_deviation_pairs: %.1f\n",
                        slope, ppm, w.st_dev_max);
            fprintf(f, "capture_seconds_host: %.3f\n", elapsed);
            fclose(f);
        }
    }
    if (code == EXIT_OK && (p->seq_gaps || p->bad_packets))
        code = EXIT_STREAM;

out_dev:
    pinnacle_close(&dev);
    pinnacle_lock_release(lock);
    return code;
}
