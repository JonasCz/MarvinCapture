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

#include "pout_analog_opts.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char HELP[] =
"MarvinPlayoutAnalog: play uncompressed video and PCM audio out of the analog outputs\n"
"(composite, S-Video, line out) of a Pinnacle Studio 700-USB / 710-USB / MovieBox Deluxe.\n"
"\n"
"Usage: MarvinPlayoutAnalog [options] INPUT\n"
"       MarvinPlayoutAnalog [options] --bars\n"
"\n"
"INPUT is a file or - for stdin, in any container FFmpeg's NUT, Matroska, AVI or MOV demuxer\n"
"reads, with uncompressed video (rawvideo: yuyv422, uyvy422, yuv422p, yuv420p, yuv411p,\n"
"yuv444p, gray) of 720, 704, 480, 360 or 352 x 576 / 288 (PAL) or 480 / 240 (NTSC) pixels\n"
"and PCM audio (s16, s24, s32, f32; 32, 44.1 or 48 kHz; mono or stereo). For example:\n"
"\n"
"  ffmpeg -i in.mkv -c:v rawvideo -pix_fmt yuyv422 -c:a pcm_s16le -ar 48000 -f nut - |\n"
"      MarvinPlayoutAnalog -\n"
"\n"
"Video:\n"
"  --std S              pal, ntsc, ntsc-j, pal-m, pal-n, pal-60, ntsc-443 (default: pal for\n"
"                       576 / 288 lines, ntsc for 480 / 240)\n"
"  --field-order F      tff or bff: which field of the frames is earlier (default: the\n"
"                       input's, else tff for PAL, bff for NTSC)\n"
"  --progressive        non-interlaced output: 288p / 240p, one field per frame\n"
"  --output O           both (composite and S-Video, default), composite, svideo, rgb, ypbpr\n"
"  --pedestal on|off    7.5 IRE setup (default: on for ntsc and pal-n)\n"
"  --luma-filter F      lp-ntsc, lp-pal, notch-ntsc, notch-pal, ssaf, cif, qcif (default: the\n"
"                       standard's low-pass)\n"
"  --chroma-filter F    1.3 (default), 0.65, 1.0, 2.0, cif, qcif (MHz)\n"
"  --luma-delay NS      0, 74, 148 or 222: delay of Y against C\n"
"  --bars               the encoder's colour bars instead of a picture (no INPUT needed)\n"
"  --mono               no colour (colour kill)\n"
"  --no-burst           no colour burst\n"
"  --half-width         USB bandwidth saving: every second pixel is dropped before sending, which\n"
"                       halves the USB data rate (720x576 at 25 fps is 20.7 MB/s; two devices on one\n"
"                       USB 2.0 host controller exceed what its shared bus carries). The device\n"
"                       scales the line back to full width; the horizontal resolution is halved.\n"
"                       The picture must be 720 or 704 wide\n"
"  --narrow-line        710 (NTSC) / 702 (PAL) active pixels per line instead of 720\n"
"  --black-zero         pixel code 0 shows black\n"
"  --active-video-filter  keep sync edges in spec whatever the luma filter\n"
"  --low-power          DAC current -45%\n"
"  --sch-phase N        subcarrier phase, 0..255 (1.41 degrees each)\n"
"  --wss A              PAL wide-screen signalling on line 23: 4:3, 14:9, 16:9, 14:9-top,\n"
"                       16:9-top, 16:9-letterbox, wide-letterbox, or a 14-bit number\n"
"  --cgms C             NTSC CGMS-A: copy-free, copy-once, copy-never, or a 14-bit number\n"
"Audio:\n"
"  --volume DB          line out level, 0 (default) down to -46.5 dB in 1.5 dB steps\n"
"  --mute-audio         line out muted\n"
"Playing:\n"
"  -d, --device ID      device id (usb:2-1) or serial (as on the label: its last 8 digits), as\n"
"                       --list-devices shows them (default: the first free device with analog\n"
"                       outputs; the one used is printed)\n"
"  --list-devices       list the Marvin devices, with a column that says which have analog\n"
"                       outputs (700-USB, 710-USB, MovieBox Deluxe; not the 500/510-USB), and exit\n"
"  --loop               play the file over and over (not stdin)\n"
"  --hold SEC           after the end keep the last frame up SEC seconds (default 0; -1 =\n"
"                       until Ctrl-C)\n"
"  --duration SEC       stop after SEC seconds of output\n"
"  --prebuffer N        frames read ahead before the output starts (default 25)\n"
"  --queue N            frames queued at the device, 1..8 (default 8 for a file or --bars,\n"
"                       4 for stdin)\n"
"  --quiet              no status line\n"
"  --debug              debug log\n"
"  -h, --help, --version\n"
"\n"
"When the input cannot keep up the device shows the last frame again (with silence) and the\n"
"status line counts it as repeated; a file that is read fast enough never repeats.\n"
"Exit codes: 0 ok, 1 usage, 2 device or input error, 130 Ctrl-C.\n";

const char *pout_analog_help_text(void) { return HELP; }

void pout_analog_opts_defaults(pout_analog_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    pinnacle_render_config_defaults(&o->rc);
    o->prebuffer = 25;
}

static int eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
    return *a == *b;
}

int pout_analog_parse_std(const char *s, pinnacle_std_t *out)
{
    static const struct { const char *n; pinnacle_std_t s; } t[] = {
        { "pal", PINNACLE_STD_PAL }, { "ntsc", PINNACLE_STD_NTSC }, { "ntsc-j", PINNACLE_STD_NTSC_J },
        { "pal-m", PINNACLE_STD_PAL_M }, { "pal-n", PINNACLE_STD_PAL_N },
        { "pal-60", PINNACLE_STD_PAL_60 }, { "ntsc-443", PINNACLE_STD_NTSC_443 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (eq(s, t[i].n)) {
            *out = t[i].s;
            return 0;
        }
    return -1;
}

static int parse_num(const char *s, double *v)
{
    char *end;
    *v = strtod(s, &end);
    return end != s && *end == 0 ? 0 : -1;
}

static int parse_int(const char *s, long lo, long hi, long *v)
{
    char *end;
    long x = strtol(s, &end, 0);
    if (end == s || *end || x < lo || x > hi)
        return -1;
    *v = x;
    return 0;
}

/* WSS group 1 (aspect, bits b0..b3, b3 = odd parity of b0..b2) */
static int parse_wss(const char *s, int *out)
{
    static const struct { const char *n; int v; } t[] = {
        { "4:3", 0x8 }, { "14:9", 0xe }, { "16:9", 0x7 }, { "14:9-top", 0x2 }, { "16:9-top", 0x4 },
        { "16:9-letterbox", 0xb }, { "wide-letterbox", 0xd }, { "14:9-letterbox", 0x1 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (eq(s, t[i].n)) {
            *out = t[i].v;
            return 0;
        }
    long v;
    if (parse_int(s, 0, 0x3fff, &v) == 0) {
        *out = (int)v;
        return 0;
    }
    return -1;
}

/* CGMS-A (IEC 61880): word 1's first two bits, b7 b8 = C6 C7, copy generation management:
 * 00 copy free, 10 copy once, 11 copy never */
static int parse_cgms(const char *s, int *out)
{
    if (eq(s, "copy-free")) { *out = 0x000; return 0; }
    if (eq(s, "copy-once")) { *out = 0x040; return 0; }
    if (eq(s, "copy-never")) { *out = 0x0c0; return 0; }
    long v;
    if (parse_int(s, 0, 0x3fff, &v) == 0) {
        *out = (int)v;
        return 0;
    }
    return -1;
}

#define FAIL(...) do { snprintf(err, err_cap, __VA_ARGS__); return -1; } while (0)

int pout_analog_opts_parse(pout_analog_opts_t *o, int argc, const char *const *argv, char *err,
                           size_t err_cap)
{
    pinnacle_render_config_t *rc = &o->rc;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEED() do { if (!v) FAIL("%s needs a value", a); i++; } while (0)
        double d;
        long n;
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            o->help = 1;
        } else if (!strcmp(a, "--version")) {
            o->version = 1;
        } else if (!strcmp(a, "--list-devices")) {
            o->list_devices = 1;
        } else if (!strcmp(a, "--debug")) {
            o->debug = 1;
        } else if (!strcmp(a, "--quiet")) {
            o->quiet = 1;
        } else if (!strcmp(a, "-d") || !strcmp(a, "--device")) {
            NEED();
            o->device = v;
        } else if (!strcmp(a, "--std")) {
            NEED();
            if (pout_analog_parse_std(v, &rc->standard))
                FAIL("unknown --std '%s' (pal, ntsc, ntsc-j, pal-m, pal-n, pal-60, ntsc-443)", v);
            o->std_given = 1;
        } else if (!strcmp(a, "--field-order")) {
            NEED();
            if (eq(v, "tff")) rc->bottom_field_first = 0;
            else if (eq(v, "bff")) rc->bottom_field_first = 1;
            else FAIL("--field-order takes tff or bff");
            o->field_order_given = 1;
        } else if (!strcmp(a, "--progressive")) {
            rc->progressive = 1;
        } else if (!strcmp(a, "--output")) {
            NEED();
            if (eq(v, "both")) rc->output = PINNACLE_RENDER_OUT_BOTH;
            else if (eq(v, "composite")) rc->output = PINNACLE_RENDER_OUT_COMPOSITE;
            else if (eq(v, "svideo") || eq(v, "s-video")) rc->output = PINNACLE_RENDER_OUT_SVIDEO;
            else if (eq(v, "rgb")) rc->output = PINNACLE_RENDER_OUT_RGB;
            else if (eq(v, "ypbpr")) rc->output = PINNACLE_RENDER_OUT_YPBPR;
            else FAIL("--output takes both, composite, svideo, rgb or ypbpr");
        } else if (!strcmp(a, "--pedestal")) {
            NEED();
            if (eq(v, "on")) rc->pedestal = 1;
            else if (eq(v, "off")) rc->pedestal = 0;
            else FAIL("--pedestal takes on or off");
        } else if (!strcmp(a, "--luma-filter")) {
            static const char *const names[] = { "lp-ntsc", "lp-pal", "notch-ntsc", "notch-pal",
                                                 "ssaf", "cif", "qcif" };
            NEED();
            rc->luma_filter = -2;
            for (int k = 0; k < 7; k++)
                if (eq(v, names[k]))
                    rc->luma_filter = k;
            if (rc->luma_filter == -2)
                FAIL("--luma-filter takes lp-ntsc, lp-pal, notch-ntsc, notch-pal, ssaf, cif or qcif");
        } else if (!strcmp(a, "--chroma-filter")) {
            NEED();
            if (!strcmp(v, "1.3")) rc->chroma_filter = 0;
            else if (!strcmp(v, "0.65")) rc->chroma_filter = 1;
            else if (!strcmp(v, "1.0") || !strcmp(v, "1")) rc->chroma_filter = 2;
            else if (!strcmp(v, "2.0") || !strcmp(v, "2")) rc->chroma_filter = 3;
            else if (eq(v, "cif")) rc->chroma_filter = 5;
            else if (eq(v, "qcif")) rc->chroma_filter = 6;
            else FAIL("--chroma-filter takes 1.3, 0.65, 1.0, 2.0, cif or qcif");
        } else if (!strcmp(a, "--luma-delay")) {
            NEED();
            if (parse_int(v, 0, 222, &n) || (n != 0 && n != 74 && n != 148 && n != 222))
                FAIL("--luma-delay takes 0, 74, 148 or 222 (ns)");
            rc->luma_delay = (int)(n / 74);
        } else if (!strcmp(a, "--bars")) {
            rc->colour_bars = 1;
        } else if (!strcmp(a, "--mono")) {
            rc->colour_kill = 1;
        } else if (!strcmp(a, "--no-burst")) {
            rc->burst_kill = 1;
        } else if (!strcmp(a, "--half-width")) {
            rc->half_width = 1;
        } else if (!strcmp(a, "--narrow-line")) {
            rc->active_line_702 = 1;
        } else if (!strcmp(a, "--black-zero")) {
            rc->black_for_zero = 1;
        } else if (!strcmp(a, "--active-video-filter")) {
            rc->active_video_filter = 1;
        } else if (!strcmp(a, "--low-power")) {
            rc->low_power = 1;
        } else if (!strcmp(a, "--sch-phase")) {
            NEED();
            if (parse_int(v, 0, 255, &n))
                FAIL("--sch-phase takes 0..255");
            rc->sch_phase = (int)n;
        } else if (!strcmp(a, "--wss")) {
            NEED();
            if (parse_wss(v, &rc->wss))
                FAIL("--wss takes 4:3, 14:9, 16:9, 14:9-top, 16:9-top, 16:9-letterbox, "
                     "wide-letterbox or a 14-bit number");
        } else if (!strcmp(a, "--cgms")) {
            NEED();
            if (parse_cgms(v, &rc->cgms))
                FAIL("--cgms takes copy-free, copy-once, copy-never or a 14-bit number");
        } else if (!strcmp(a, "--volume")) {
            NEED();
            if (parse_num(v, &d) || d > 0 || d < -46.5)
                FAIL("--volume takes 0 down to -46.5 (dB)");
            rc->audio_volume = (int)(-d / 1.5 + 0.5);
        } else if (!strcmp(a, "--mute-audio")) {
            rc->audio_volume = -1;
        } else if (!strcmp(a, "--loop")) {
            o->loop = 1;
        } else if (!strcmp(a, "--hold")) {
            NEED();
            if (parse_num(v, &d) || (d < 0 && d != -1))
                FAIL("--hold takes seconds, or -1");
            o->hold_s = d;
        } else if (!strcmp(a, "--duration")) {
            NEED();
            if (parse_num(v, &d) || d <= 0)
                FAIL("--duration takes seconds");
            o->duration_s = d;
        } else if (!strcmp(a, "--prebuffer")) {
            NEED();
            if (parse_int(v, 1, 500, &n))
                FAIL("--prebuffer takes 1..500 frames");
            o->prebuffer = (unsigned)n;
        } else if (!strcmp(a, "--queue")) {
            NEED();
            if (parse_int(v, 1, 8, &n))
                FAIL("--queue takes 1..8");
            o->queue = (unsigned)n;
        } else if (a[0] == '-' && a[1]) {
            FAIL("unknown option '%s'", a);
        } else {
            if (o->input)
                FAIL("only one INPUT (got '%s' and '%s')", o->input, a);
            o->input = a;
        }
#undef NEED
    }
    if (o->help || o->version || o->list_devices)
        return 0;
    /* The queue is the slack a stalled host has before the device runs dry and shows black
     * (a loaded PC held the loop up to 85 ms; the vendor's 2 frames are 80 ms). A file or the
     * bars cannot be late, so the most; stdin may be a live source, where each frame queued
     * delays the picture a frame more. */
    if (!o->queue)
        o->queue = o->input && !strcmp(o->input, "-") ? POUT_ANALOG_QUEUE_STDIN : POUT_ANALOG_QUEUE_FILE;
    if (!o->input && !o->rc.colour_bars)
        FAIL("no INPUT given (a file, - for stdin, or --bars)");
    if (o->loop && o->input && !strcmp(o->input, "-"))
        FAIL("--loop needs a file, not stdin");
    if (o->rc.wss >= 0 && o->std_given && pinnacle_std_is_60hz(o->rc.standard))
        FAIL("--wss is for 625-line standards; use --cgms with %s", "NTSC");
    if (o->rc.cgms >= 0 && o->std_given && !pinnacle_std_is_60hz(o->rc.standard))
        FAIL("--cgms is for 525-line standards; use --wss with %s", "PAL");
    return 0;
}
