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

/* MarvinPlayoutAnalog's command line, help text and exit code (marvin_aplayout.h); the program itself
 * (src/cli/marvin_playout_analog.c) only runs marvin_playout_* with what this parses. */

#include "marvin_aplayout.h"
#include "marvin_script.h"  /* marvin_dur_parse */

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *marvin_aplayout_help_text(void)
{
    /* No fixed line width: every entry is one line, the terminal wraps it (as MarvinCaptureCLI's). */
    return
        "Usage: MarvinPlayoutAnalog [options] INPUT\n"
        "       MarvinPlayoutAnalog [options] --bars\n"
        "\n"
        "Plays INPUT (a file, or - for stdin) out of the unit's analog outputs: S-Video, composite and the audio out at once. Only the MovieBox Deluxe, 700-USB and 710-USB have them (the 500-USB and 510-USB have none). Ends at the end of the input, after --duration, or with Ctrl+C (a second Ctrl+C quits at once); the outputs then go dark. DV / HDV playout over FireWire is MarvinPlayoutDV; capture is MarvinCaptureCLI (on another unit at the same time: a second program).\n"
        "\n"
        "Signal path: INPUT -> this program (decoded, the sound resampled to 48 kHz stereo) -> USB -> the playout image in the unit (one line of picture with its samples at a time, on the unit's clock: a line that comes late is shown as a repeat and counted) -> video encoder (ADV7179: the Video options below) -> S-Video and composite; audio codec (AC'97: --volume, --mute-audio) -> audio out.\n"
        "\n"
        "General:\n"
        "  -d, --device ID          the unit (an id or serial as MarvinCaptureCLI --list-devices shows it); default: the first free one with analog outputs\n"
        "  --log FILE               also write everything printed into FILE\n"
        "  --debug                  status as one plain line per second, plus the debug log\n"
        "  --quiet                  no status line: only warnings, errors and the end\n"
        "  --version                the version\n"
        "\n"
        "Input:\n"
        "  INPUT                    a file, or - for stdin (a stream; NUT is the best container for a pipe), in NUT, Matroska, AVI, MOV, MPEG-TS or raw DV. The picture: 720 x 576 at 25 fps (625 lines) or 720 x 480 at 29.97 fps (525 lines), no scaling; uncompressed (yuyv422, uyvy422, yuv422p, yuv420p, yuv411p), DV, MPEG-2 or FFV1: what the captures write. The sound: PCM s16, FLAC or MP2, any rate, mono or stereo; none plays silence. Anything else: convert it with ffmpeg and pipe it in (see Examples)\n"
        "  --bars                   no INPUT: the playout image's own 75 % colour bars, with silence, until --duration or Ctrl+C\n"
        "\n"
        "Video (the video encoder's settings):\n"
        "  --std S                  pal or pal-n (625 lines); ntsc, ntsc-j, pal-60 or ntsc-443 (525 lines). Default: from the picture's height (pal for --bars). The picture must have the standard's lines. No PAL-M (the ADV7179 cannot make it) and no SECAM\n"
        "  --output O               both (default), composite or svideo: the other output is switched off\n"
        "  --pedestal on|off        the 7.5 IRE setup, 525-line standards only (default: on for ntsc, off for the others)\n"
        "  --luma-filter F          lp-ntsc, lp-pal, notch-ntsc, notch-pal, ssaf, cif or qcif (default: the standard's low-pass: lp-pal for pal, pal-n and pal-60, lp-ntsc for the others)\n"
        "  --chroma-filter F        the colour bandwidth in MHz: 1.3 (default), 0.65, 1.0, 2.0, cif or qcif\n"
        "  --luma-delay NS          brightness later than colour: 0 (default), 74, 148 or 222 ns\n"
        "  --mono                   no colour (colour kill)\n"
        "  --no-burst               no colour burst\n"
        "  --narrow-line            710 (525 lines) or 702 (625 lines) active pixels per line instead of 720\n"
        "  --black-zero             pixel code 0 shows black\n"
        "  --active-video-filter    keeps the sync edges in spec whatever the luma filter\n"
        "  --low-power              the video converters' current 45 % lower\n"
        "  --sch-phase N            subcarrier phase, 0 to 255 (1.41 degrees each; default 0)\n"
        "  --wss A                  625-line wide-screen signalling on line 23: 4:3, 14:9, 16:9, 14:9-top, 16:9-top, 14:9-letterbox, 16:9-letterbox, wide-letterbox, or a 14-bit number\n"
        "  --cgms C                 525-line CGMS-A on lines 20 and 283: copy-free, copy-once, copy-never, or a 14-bit number (the encoder adds the CRC). There is no Macrovision: the ADV7179 has none\n"
        "\n"
        "  --field-order O          which field of a frame goes out first: auto (default) as the file says (when it does not: top for 576 lines, bottom for 480), tff or bff\n"
        "\n"
        "Audio (the audio codec's settings):\n"
        "  --volume DB              line out level, 0 (default) down to -46.5 dB in 1.5 dB steps\n"
        "  --mute-audio             line out muted\n"
        "\n"
        "Playing:\n"
        "  --duration DUR           stop after DUR (HH:MM:SS, 80s, 1m30s, 2h or a number of seconds), the --hold time included\n"
        "  --loop                   play the file over and over (not stdin), until --duration or Ctrl+C\n"
        "  --hold SEC               after the end keep the last frame up SEC seconds, with silence (default 0; -1 = until Ctrl+C)\n"
        "  When the input cannot keep up (a slow pipe), the last frame is shown again and the status counts it as repeated; a file read fast enough never repeats. With stdin, Ctrl+C also ends the program that writes it.\n"
        "\n"
        "Exit codes: 0 played, 1 usage error or the input cannot be played, 2 device error, 130 stopped with Ctrl+C.\n"
        "\n"
        "Examples:\n"
        "  MarvinPlayoutAnalog capture.avi                    a capture; PAL or NTSC from its size\n"
        "  MarvinPlayoutAnalog --bars --std ntsc --duration 30\n"
        "  MarvinPlayoutAnalog --loop --hold -1 clip.mkv\n"
        "  ffmpeg -i in.mp4 -vf scale=720:576,fps=25 -c:v rawvideo -pix_fmt yuyv422 -c:a pcm_s16le -ar 48000 -f nut - | MarvinPlayoutAnalog -\n";
}

static marvin_status_t cl_fail(char *err, size_t cap, const char *fmt, ...)
{
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return MARVIN_ERR_ARG;
}

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
    return *a == *b;
}

static int parse_long(const char *s, long lo, long hi, long *v)
{
    char *end = NULL;
    long x = strtol(s, &end, 0);
    if (end == s || *end || x < lo || x > hi)
        return -1;
    *v = x;
    return 0;
}

static int parse_double(const char *s, double *v)
{
    char *end = NULL;
    *v = strtod(s, &end);
    return end != s && *end == 0 ? 0 : -1;
}

/* WSS group 1 (aspect, bits b0..b3, b3 = odd parity of b0..b2), or a 14-bit number */
static int parse_wss(const char *s, int *out)
{
    static const struct { const char *n; int v; } t[] = {
        { "4:3", 0x8 }, { "14:9", 0xe }, { "16:9", 0x7 }, { "14:9-top", 0x2 }, { "16:9-top", 0x4 },
        { "16:9-letterbox", 0xb }, { "wide-letterbox", 0xd }, { "14:9-letterbox", 0x1 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (ieq(s, t[i].n)) {
            *out = t[i].v;
            return 0;
        }
    long v;
    if (parse_long(s, 0, 0x3fff, &v) == 0) {
        *out = (int)v;
        return 0;
    }
    return -1;
}

/* CGMS-A (IEC 61880): word 1's first two bits (C6 C7) are the copy generation management: 00 copy free,
 * 10 copy once, 11 copy never; or a 14-bit number */
static int parse_cgms(const char *s, int *out)
{
    if (ieq(s, "copy-free")) { *out = 0x000; return 0; }
    if (ieq(s, "copy-once")) { *out = 0x040; return 0; }
    if (ieq(s, "copy-never")) { *out = 0x0c0; return 0; }
    long v;
    if (parse_long(s, 0, 0x3fff, &v) == 0) {
        *out = (int)v;
        return 0;
    }
    return -1;
}

static const char *const g_flags[] = { "--debug", "--quiet", "--bars", "--loop", "--mono", "--no-burst",
                                       "--narrow-line", "--black-zero", "--active-video-filter", "--low-power",
                                       "--mute-audio" };
static const char *const g_values[] = { "--device", "--log", "--std", "--output", "--pedestal", "--luma-filter",
                                        "--chroma-filter", "--luma-delay", "--sch-phase", "--wss", "--cgms",
                                        "--volume", "--duration", "--hold",
                                        "--field-order" };

static int in_list(const char *nm, const char *const *l, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!strcmp(nm, l[i]))
            return 1;
    return 0;
}

marvin_status_t marvin_aplayout_cmdline_parse(int argc, const char *const *argv, marvin_playout_cmdline_t *out, char *err,
                                              size_t err_cap)
{
    if (err && err_cap)
        err[0] = 0;
    if (!out || out->size < sizeof(*out))
        return MARVIN_ERR_ARG;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    marvin_playout_opts_t *o = &out->opts;
    o->size = sizeof(*o);
    if (argc <= 0) {
        out->help = 1;
        return MARVIN_OK;
    }
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            out->help = 1;
            return MARVIN_OK;
        }
        if (!strcmp(argv[i], "--version")) {
            out->version = 1;
            return MARVIN_OK;
        }
    }
    int have_input = 0, bars = 0, std_given = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1] || !strcmp(a, "-")) {
            if (have_input)
                return cl_fail(err, err_cap, "one INPUT only (\"%s\" and \"%s\")", o->path, a);
            if (strlen(a) >= sizeof(o->path))
                return cl_fail(err, err_cap, "the file name is too long");
            snprintf(o->path, sizeof(o->path), "%s", a);
            have_input = 1;
            continue;
        }
        const char *eq = !strncmp(a, "--", 2) ? strchr(a, '=') : NULL;
        char nm[32];
        size_t n = eq ? (size_t)(eq - a) : strlen(a);
        if (n >= sizeof(nm))
            return cl_fail(err, err_cap, "unknown option \"%s\" (MarvinPlayoutAnalog --help)", a);
        memcpy(nm, a, n);
        nm[n] = 0;
        if (!strcmp(nm, "-d"))
            snprintf(nm, sizeof(nm), "--device");
        if (in_list(nm, g_flags, sizeof(g_flags) / sizeof(g_flags[0]))) {
            if (eq)
                return cl_fail(err, err_cap, "%s takes no value", nm);
            if (!strcmp(nm, "--debug")) out->debug = 1;
            else if (!strcmp(nm, "--quiet")) out->quiet = 1;
            else if (!strcmp(nm, "--bars")) bars = 1;
            else if (!strcmp(nm, "--loop")) o->loop = 1;
            else if (!strcmp(nm, "--mono")) o->mono = 1;
            else if (!strcmp(nm, "--no-burst")) o->no_burst = 1;
            else if (!strcmp(nm, "--narrow-line")) o->narrow_line = 1;
            else if (!strcmp(nm, "--black-zero")) o->black_zero = 1;
            else if (!strcmp(nm, "--active-video-filter")) o->active_video_filter = 1;
            else if (!strcmp(nm, "--low-power")) o->low_power = 1;
            else o->mute_audio = 1;
            continue;
        }
        if (!in_list(nm, g_values, sizeof(g_values) / sizeof(g_values[0])))
            return cl_fail(err, err_cap, "unknown option \"%s\" (MarvinPlayoutAnalog --help)", a);
        /* the value: after '=' or the next word (--hold -1 takes a negative number) */
        const char *v = eq ? eq + 1 : (i + 1 < argc ? argv[++i] : NULL);
        if (!v || !*v)
            return cl_fail(err, err_cap, "%s needs a value", nm);
        long l;
        double d;
        if (!strcmp(nm, "--device") || !strcmp(nm, "--log")) {
            char *dst = !strcmp(nm, "--log") ? out->log_path : out->device;
            if (strlen(v) >= MARVIN_PATH_MAX)
                return cl_fail(err, err_cap, "%s: the value is too long", nm);
            snprintf(dst, MARVIN_PATH_MAX, "%s", v);
        } else if (!strcmp(nm, "--field-order")) {
            if (ieq(v, "auto")) o->field_order = 0;
            else if (ieq(v, "tff")) o->field_order = 1;
            else if (ieq(v, "bff")) o->field_order = 2;
            else return cl_fail(err, err_cap, "--field-order %s: auto, tff or bff", v);
        } else if (!strcmp(nm, "--std")) {
            static const struct { const char *n; marvin_std_t s; } t[] = {
                { "pal", MARVIN_STD_PAL }, { "pal-n", MARVIN_STD_PAL_N }, { "ntsc", MARVIN_STD_NTSC },
                { "ntsc-j", MARVIN_STD_NTSC_J }, { "pal-60", MARVIN_STD_PAL_60 }, { "ntsc-443", MARVIN_STD_NTSC_443 },
                { "pal-m", MARVIN_STD_PAL_M }, { "secam", MARVIN_STD_SECAM },
            };
            int found = 0;
            for (size_t k = 0; k < sizeof(t) / sizeof(t[0]); k++)
                if (ieq(v, t[k].n)) {
                    o->std = t[k].s;
                    found = 1;
                }
            if (!found)
                return cl_fail(err, err_cap, "--std %s: pal, pal-n, ntsc, ntsc-j, pal-60 or ntsc-443", v);
            if (o->std == MARVIN_STD_PAL_M || o->std == MARVIN_STD_SECAM)
                return cl_fail(err, err_cap, "--std %s: the video encoder (ADV7179) cannot make %s", v,
                               o->std == MARVIN_STD_PAL_M ? "PAL-M" : "SECAM");
            std_given = 1;
        } else if (!strcmp(nm, "--output")) {
            if (ieq(v, "both")) o->output = 0;
            else if (ieq(v, "composite")) o->output = 1;
            else if (ieq(v, "svideo") || ieq(v, "s-video")) o->output = 2;
            else return cl_fail(err, err_cap, "--output %s: both, composite or svideo", v);
        } else if (!strcmp(nm, "--pedestal")) {
            if (ieq(v, "on")) o->pedestal = 1;
            else if (ieq(v, "off")) o->pedestal = 2;
            else return cl_fail(err, err_cap, "--pedestal %s: on or off", v);
        } else if (!strcmp(nm, "--luma-filter")) {
            static const char *const names[] = { "lp-ntsc", "lp-pal", "notch-ntsc", "notch-pal", "ssaf", "cif", "qcif" };
            o->luma_filter = 0;
            for (int k = 0; k < 7; k++)
                if (ieq(v, names[k]))
                    o->luma_filter = k + 1;
            if (!o->luma_filter)
                return cl_fail(err, err_cap, "--luma-filter %s: lp-ntsc, lp-pal, notch-ntsc, notch-pal, ssaf, cif or qcif", v);
        } else if (!strcmp(nm, "--chroma-filter")) {
            if (!strcmp(v, "1.3")) o->chroma_filter = 0;
            else if (!strcmp(v, "0.65")) o->chroma_filter = 1;
            else if (!strcmp(v, "1.0") || !strcmp(v, "1")) o->chroma_filter = 2;
            else if (!strcmp(v, "2.0") || !strcmp(v, "2")) o->chroma_filter = 3;
            else if (ieq(v, "cif")) o->chroma_filter = 5;
            else if (ieq(v, "qcif")) o->chroma_filter = 6;
            else return cl_fail(err, err_cap, "--chroma-filter %s: 1.3, 0.65, 1.0, 2.0, cif or qcif", v);
        } else if (!strcmp(nm, "--luma-delay")) {
            if (parse_long(v, 0, 222, &l) || (l != 0 && l != 74 && l != 148 && l != 222))
                return cl_fail(err, err_cap, "--luma-delay %s: 0, 74, 148 or 222 (ns)", v);
            o->luma_delay = (int)(l / 74);
        } else if (!strcmp(nm, "--sch-phase")) {
            if (parse_long(v, 0, 255, &l))
                return cl_fail(err, err_cap, "--sch-phase %s: 0 to 255", v);
            o->sch_phase = (int)l;
        } else if (!strcmp(nm, "--wss")) {
            if (parse_wss(v, &o->wss))
                return cl_fail(err, err_cap, "--wss %s: 4:3, 14:9, 16:9, 14:9-top, 16:9-top, 14:9-letterbox, "
                               "16:9-letterbox, wide-letterbox or a 14-bit number", v);
            o->wss_on = 1;
        } else if (!strcmp(nm, "--cgms")) {
            if (parse_cgms(v, &o->cgms))
                return cl_fail(err, err_cap, "--cgms %s: copy-free, copy-once, copy-never or a 14-bit number", v);
            o->cgms_on = 1;
        } else if (!strcmp(nm, "--volume")) {
            if (parse_double(v, &d) || d > 0 || d < -46.5)
                return cl_fail(err, err_cap, "--volume %s: 0 down to -46.5 (dB)", v);
            o->volume_steps = (int)(-d / 1.5 + 0.5);
        } else if (!strcmp(nm, "--duration")) {
            marvin_tc_t t;
            char why[128];
            if (!marvin_dur_parse(v, &t, why, sizeof(why)))
                return cl_fail(err, err_cap, "--duration %s: %s", v, why);
            o->seconds = marvin_tc_seconds(&t, 25.0);
            if (o->seconds <= 0)
                return cl_fail(err, err_cap, "--duration %s: give a duration above zero", v);
        } else {   /* --hold */
            if (parse_double(v, &d) || (d < 0 && d != -1) || d > 86400)
                return cl_fail(err, err_cap, "--hold %s: seconds, or -1 (until Ctrl+C)", v);
            o->hold = d;
        }
    }
    if (bars && have_input)
        return cl_fail(err, err_cap, "--bars plays no INPUT (got \"%s\")", o->path);
    if (!bars && !have_input)
        return cl_fail(err, err_cap, "no INPUT (a file, - for stdin, or --bars; MarvinPlayoutAnalog --help)");
    o->source = bars ? MARVIN_PLAYOUT_BARS : MARVIN_PLAYOUT_FILE;
    if (o->loop && (bars || !strcmp(o->path, "-")))
        return cl_fail(err, err_cap, "--loop needs a file (not %s)", bars ? "--bars" : "stdin");
    if (bars && o->hold != 0)
        return cl_fail(err, err_cap, "--hold is for an INPUT that ends, not --bars");
    if (o->wss_on && o->cgms_on)
        return cl_fail(err, err_cap, "--wss is for 625-line standards, --cgms for 525-line ones: not both");
    if (std_given || bars) {
        marvin_std_t s = o->std == MARVIN_STD_AUTO ? MARVIN_STD_PAL : o->std;
        const char *name = marvin_aplayout_std_name(s);
        if (o->pedestal == 1 && !marvin_aplayout_std_525(s))
            return cl_fail(err, err_cap, "--pedestal on is for 525-line standards (ntsc, ntsc-j, pal-60, ntsc-443), not %s", name);
        if (o->wss_on && marvin_aplayout_std_525(s))
            return cl_fail(err, err_cap, "--wss is for 625-line standards (pal, pal-n): use --cgms with %s", name);
        if (o->cgms_on && !marvin_aplayout_std_525(s))
            return cl_fail(err, err_cap, "--cgms is for 525-line standards (ntsc, ...): use --wss with %s", name);
    }
    char why[256];
    if (marvin_aplayout_opts_check(o, why, sizeof(why)) != 0)
        return cl_fail(err, err_cap, "%s", why);
    return MARVIN_OK;
}

int marvin_aplayout_exit_code_of(const marvin_playout_status_t *st, int cancelled)
{
    if (!st)
        return 2;
    if (st->state == MARVIN_PLAYOUT_FAILED)
        return st->error == MARVIN_ERR_CODEC || st->error == MARVIN_ERR_IO || st->error == MARVIN_ERR_ARG ? 1 : 2;
    if (cancelled)
        return 130;
    return 0;
}
