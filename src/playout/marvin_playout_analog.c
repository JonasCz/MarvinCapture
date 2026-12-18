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

/* MarvinPlayoutAnalog: uncompressed video + PCM out of the analog outputs (docs/playout-analog.md). */

#include "analog_source.h"
#include "pin_devsel.h"
#include "pin_exe_dir.h"
#include "pin_log.h"
#include "pin_settings.h"
#include "pinnacle_enum.h"
#include "pinnacle_lock.h"
#include "pinnacle_render.h"
#include "pout_analog_opts.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#define DIR_SEP "\\"
#else
#include <unistd.h>
#define DIR_SEP "/"
#endif

#define EXIT_OK 0
#define EXIT_USAGE 1
#define EXIT_DEVICE 2
#define EXIT_CANCELLED 130
#define RENDER_BITSTREAM "fpga-render.bin"
#define BITSTREAM_BYTES 78422

#ifndef PIN_VERSION_STRING
#define PIN_VERSION_STRING ""
#endif

static volatile int g_stop;
static volatile sig_atomic_t g_interrupts;

static void note_interrupt(void)
{
    g_stop = 1;
    if (++g_interrupts >= 2)
        _exit(EXIT_CANCELLED);
}

#if defined(_WIN32)
static HANDLE g_finished;   /* set once the device is stopped and closed: the console handler waits for it */

static BOOL WINAPI on_console_ctrl(DWORD type)
{
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        note_interrupt();
        return TRUE;
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        /* Windows ends the process when this handler returns (for a closed console window
         * after 5 s at the latest): ask for the stop, then wait until main has stopped the
         * device and closed it, so the stream is not cut off in the middle of a transfer. */
        g_stop = 1;
        if (g_finished)
            WaitForSingleObject(g_finished, 4500);
        return TRUE;
    }
    return FALSE;
}
static void install_interrupt_handler(void)
{
    g_finished = CreateEventW(NULL, TRUE, FALSE, NULL);
    SetConsoleCtrlHandler(on_console_ctrl, TRUE);
}
static void signal_finished(void)
{
    if (g_finished)
        SetEvent(g_finished);
}
#else
static void on_signal(int sig) { (void)sig; note_interrupt(); }
static void install_interrupt_handler(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
}
static void signal_finished(void) {}
#endif

static int g_debug;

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

static long long file_size(const char *p)
{
    struct stat sb;
    return stat(p, &sb) == 0 ? (long long)sb.st_size : -1;
}

/* firmware/fpga-render.bin: the firmware_dir setting, next to the program, ./firmware */
static int find_bitstream(char *path, size_t cap)
{
    char dirs[3][1024], base[1000];
    int nd = 0;
    char settings_path[1024];
    pin_settings_t st;
    pin_settings_init(&st);
    if (pin_settings_default_path(settings_path, sizeof(settings_path)) == 0 &&
        pin_settings_load(&st, settings_path) == 0) {
        const char *o = pin_settings_get_string(&st, "Paths", "firmware_dir", "");
        if (o[0])
            snprintf(dirs[nd++], sizeof(dirs[0]), "%s", o);
    }
    pin_settings_free(&st);
    if (pin_exe_dir(base, sizeof(base)) == 0)
        snprintf(dirs[nd++], sizeof(dirs[0]), "%s" DIR_SEP "firmware", base);
    snprintf(dirs[nd++], sizeof(dirs[0]), "firmware");
    for (int i = 0; i < nd; i++) {
        char p[1100];
        snprintf(p, sizeof(p), "%s" DIR_SEP RENDER_BITSTREAM, dirs[i]);
        if (file_size(p) == BITSTREAM_BYTES) {
            snprintf(path, cap, "%s", p);
            return 0;
        }
    }
    return -1;
}

/* ---- the source the render loop pulls from ---- */

typedef struct {
    analog_source_t *src;       /* NULL: black frames (colour bars) */
    pinnacle_render_config_t *rc;
    const pout_analog_opts_t *o;
    pinnacle_render_stats_t *stats;
    uint8_t *black;
    int ended;                  /* the input has ended */
    double end_t;               /* when it ended */
    unsigned long hold_frames;  /* repeats after the end (--hold), not underruns */
    double t0, last_status;
    uint64_t frame_limit;       /* --duration in frames, 0 = none */
} run_ctx_t;

static double fps_of(const pinnacle_render_config_t *rc)
{
    return pinnacle_std_is_60hz(rc->standard) ? 30000.0 / 1001.0 : 25.0;
}

static int src_next(void *user, const uint8_t **yuyv, const uint8_t **pcm, unsigned *samples)
{
    run_ctx_t *c = user;
    if (c->frame_limit && c->stats->frames >= c->frame_limit)
        return -1;
    if (!c->src) {
        *yuyv = c->black;
        *pcm = NULL;
        *samples = 0;
        return 1;
    }
    if (!c->ended) {
        int r = analog_source_next(c->src, yuyv, pcm, samples);
        if (r >= 0)
            return r;
        c->ended = 1;
        c->end_t = mono_s();
    }
    /* after the end: hold the last frame (as a repeat) or stop */
    if (c->o->hold_s < 0 || (c->o->hold_s > 0 && mono_s() - c->end_t < c->o->hold_s)) {
        c->hold_frames++;
        return 0;
    }
    return -1;
}

static void tc(char *out, size_t cap, unsigned long frames, const pinnacle_render_config_t *rc)
{
    unsigned fps = pinnacle_std_is_60hz(rc->standard) ? 30 : 25;
    unsigned long s = frames / fps;
    snprintf(out, cap, "%02lu:%02lu:%02lu:%02lu", s / 3600, s / 60 % 60, s % 60, frames % fps);
}

static void print_status(run_ctx_t *c, int final)
{
    pinnacle_render_stats_t *s = c->stats;
    char t[32];
    tc(t, sizeof(t), s->frames, c->rc);
    unsigned long under = s->frames_repeated - (c->hold_frames < s->frames_repeated ? c->hold_frames
                                                                                   : s->frames_repeated);
    fprintf(stderr, "%s  %s  frames %lu  from input %lu  repeated %lu%s", final ? "End " : "PLAY", t,
            s->frames, s->frames_source, under, c->ended && c->hold_frames ? " (holding)" : "");
    if (c->src)
        fprintf(stderr, "  buffer %u", analog_source_queued(c->src));
    if (s->frame_ms_avg > 0)
        fprintf(stderr, "  frame %.2f ms (%.1f..%.1f)", s->frame_ms_avg, s->frame_ms_min,
                s->frame_ms_max);
    if (s->audio_clock_ppm != 0)
        fprintf(stderr, "  audio clock %+.1f ppm (%+lld samples)", s->audio_clock_ppm,
                s->audio_adjust);
    fputc('\n', stderr);
    fflush(stderr);
}

static int src_tick(void *user)
{
    run_ctx_t *c = user;
    double t = mono_s();
    if (!c->o->quiet && t - c->last_status >= 1.0) {
        c->last_status = t;
        print_status(c, 0);
    }
    return g_stop;
}

static int run(int argc, char **argv)
{
    char err[512] = "";
    pout_analog_opts_t o;
    pout_analog_opts_defaults(&o);
    if (pout_analog_opts_parse(&o, argc - 1, (const char *const *)argv + 1, err, sizeof(err))) {
        fprintf(stderr, "error: %s\nRun MarvinPlayoutAnalog --help for usage.\n", err);
        return EXIT_USAGE;
    }
    if (o.help) {
        fputs(pout_analog_help_text(), stdout);
        return EXIT_OK;
    }
    if (o.version) {
        printf("MarvinPlayoutAnalog %s\n", PIN_VERSION_STRING);
        return EXIT_OK;
    }
    g_debug = o.debug;
    pin_log_set_sink(log_sink, NULL);
    if (o.list_devices) {
        pin_devsel_print_list(stdout, PINNACLE_OUT_ANALOG);
        return EXIT_OK;
    }
    install_interrupt_handler();

    pinnacle_render_config_t *rc = &o.rc;
    analog_source_t *src = NULL;
    if (o.input) {
        analog_source_info_t info;
        src = analog_source_open(o.input, &info, err, sizeof(err));
        if (!src) {
            fprintf(stderr, "error: %s\n", err);
            return EXIT_DEVICE;
        }
        fprintf(stderr, "Input: %s, %ux%u %s", info.container, info.width, info.height, info.pix_fmt);
        if (info.fps_num && info.fps_den)
            fprintf(stderr, " %.3f fps", (double)info.fps_num / info.fps_den);
        fprintf(stderr, ", %s", info.field_order == 0 ? "progressive" : info.field_order == 1 ? "top field first"
                                : info.field_order == 2 ? "bottom field first" : "field order unknown");
        if (info.has_audio)
            fprintf(stderr, ", audio %s %u Hz %d ch", info.audio_fmt, info.audio_rate, info.audio_channels);
        else
            fprintf(stderr, ", no audio");
        if (info.duration_s > 0)
            fprintf(stderr, ", %.1f s", info.duration_s);
        fputc('\n', stderr);

        rc->width = info.width;
        rc->height = info.height;
        if (!o.std_given)
            rc->standard = (info.height == 480 || info.height == 240) ? PINNACLE_STD_NTSC : PINNACLE_STD_PAL;
        if (!o.field_order_given)
            rc->bottom_field_first = info.field_order == 2 ||
                                     (info.field_order < 1 && pinnacle_std_is_60hz(rc->standard));
        if (info.has_audio)
            rc->audio_rate = info.audio_rate;
        double want = fps_of(rc);
        if (info.fps_num && info.fps_den) {
            double fps = (double)info.fps_num / info.fps_den;
            if (fps < want * 0.995 || fps > want * 1.005)
                fprintf(stderr, "warning: the input is %.3f fps, %s plays %.3f: it will play at that "
                        "rate, frame by frame\n", fps, pinnacle_std_name(rc->standard), want);
        }
    } else {
        rc->width = 720;
        rc->height = pinnacle_std_is_60hz(rc->standard) ? 480 : 576;
    }
    if (rc->wss >= 0 && pinnacle_std_is_60hz(rc->standard)) {
        fprintf(stderr, "error: --wss is for 625-line standards (the output is %s)\n",
                pinnacle_std_name(rc->standard));
        analog_source_close(src);
        return EXIT_USAGE;
    }
    if (rc->cgms >= 0 && !pinnacle_std_is_60hz(rc->standard)) {
        fprintf(stderr, "error: --cgms is for 525-line standards (the output is %s)\n",
                pinnacle_std_name(rc->standard));
        analog_source_close(src);
        return EXIT_USAGE;
    }
    const char *bad = pinnacle_render_config_check(rc);
    if (bad) {
        fprintf(stderr, "error: %s\n", bad);
        analog_source_close(src);
        return EXIT_USAGE;
    }

    char bitstream[1200];
    if (find_bitstream(bitstream, sizeof(bitstream)) != 0) {
        fprintf(stderr, "error: firmware" DIR_SEP RENDER_BITSTREAM " not found next to the program "
                "(scripts/extract-bitstreams.py writes it)\n");
        analog_source_close(src);
        return EXIT_DEVICE;
    }

    /* the device: -d (an id or a serial), else the first free one with analog outputs */
    char id[PINNACLE_ENUM_ID_MAX] = "";
    pin_device_info_t info;
    if (pin_devsel_choose(PINNACLE_OUT_ANALOG, o.device, id, sizeof(id), &info, err, sizeof(err)) != 0) {
        fprintf(stderr, "error: %s\n", err);
        analog_source_close(src);
        return EXIT_DEVICE;
    }

    pinnacle_lock_t *lock = NULL;
    pinnacle_device_t dev;
    memset(&dev, 0, sizeof(dev));
    int code = EXIT_OK;
    pinnacle_status_t st = pinnacle_lock_acquire(id, &lock);
    if (st != PINNACLE_OK) {
        if (st == PINNACLE_ERR_BUSY)
            fprintf(stderr, "error: the device %s is in use by another process\n", id);
        else
            fprintf(stderr, "error: cannot take the device lock: %s\n", pinnacle_strerror(st));
        analog_source_close(src);
        return EXIT_DEVICE;
    }
    st = pinnacle_open_by_id(&dev, id);
    if (st != PINNACLE_OK) {
        fprintf(stderr, "error: cannot open the device %s: %s\n", id, pinnacle_strerror(st));
        pinnacle_lock_release(lock);
        analog_source_close(src);
        return EXIT_DEVICE;
    }
    if (dev.model && !pinnacle_render_supported(dev.model->pid)) {
        fprintf(stderr, "error: the %s has no analog outputs (only the 700-USB, 710-USB and MovieBox "
                "Deluxe do)\n", dev.model->name);
        code = EXIT_DEVICE;
        goto close_dev;
    }
    char sn[PIN_NAME_MAX];
    pin_devsel_serial_text(info.serial, sn, sizeof(sn));
    fprintf(stderr, "Device: %s (%s)%s%s\n", dev.model ? dev.model->name : info.name, id,
            sn[0] ? ", serial " : "", sn);

    /* read ahead while the device comes up */
    unsigned ring = o.prebuffer * 2 < 50 ? 50 : o.prebuffer * 2;
    if (src && analog_source_start(src, rc, ring, o.loop, err, sizeof(err)) != 0) {
        fprintf(stderr, "error: %s\n", err);
        code = EXIT_DEVICE;
        goto close_dev;
    }

    pinnacle_render_t r;
    st = pinnacle_render_open(&r, &dev, bitstream, rc);
    if (st != PINNACLE_OK) {
        fprintf(stderr, "error: cannot start analog output: %s\n", pinnacle_strerror(st));
        code = EXIT_DEVICE;
        goto close_dev;
    }
    pinnacle_lock_update(lock, PINNACLE_LOCK_CAPTURING, dev.guid_hi, dev.guid_lo);
    fprintf(stderr, "Output: %s %ux%u%s, %s%s, %s\n", pinnacle_std_name(rc->standard), rc->width,
            rc->height, rc->half_width ? " (half width on the USB)" : "", rc->progressive ? "progressive" : rc->bottom_field_first ? "bottom field first"
                                                                                 : "top field first",
            rc->colour_bars ? ", colour bars" : "",
            rc->output == PINNACLE_RENDER_OUT_BOTH ? "composite + S-Video"
            : rc->output == PINNACLE_RENDER_OUT_COMPOSITE ? "composite"
            : rc->output == PINNACLE_RENDER_OUT_SVIDEO ? "S-Video"
            : rc->output == PINNACLE_RENDER_OUT_RGB ? "RGB" : "YPbPr");

    if (src) {
        analog_source_wait(src, o.prebuffer, &g_stop);
        if (analog_source_error(src)) {
            fprintf(stderr, "error: %s\n", analog_source_error(src));
            code = EXIT_DEVICE;
            pinnacle_render_close(&r);
            goto close_dev;
        }
    }

    pinnacle_render_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    run_ctx_t c;
    memset(&c, 0, sizeof(c));
    c.src = src;
    c.rc = rc;
    c.o = &o;
    c.stats = &stats;
    c.t0 = c.last_status = mono_s();
    if (o.duration_s > 0)
        c.frame_limit = (uint64_t)(o.duration_s * fps_of(rc) + 0.5);
    if (!src || o.hold_s != 0) {
        size_t n = (size_t)rc->width * rc->height * 2;
        c.black = malloc(n);
        for (size_t i = 0; c.black && i < n; i += 2) {
            c.black[i] = 0x10;
            c.black[i + 1] = 0x80;
        }
    }
    if (!src && o.duration_s <= 0 && o.hold_s == 0)
        fprintf(stderr, "Colour bars until Ctrl-C\n");

    pinnacle_render_source_t rs = { src_next, src_tick, &c };
    st = pinnacle_render_run(&r, &rs, o.queue, &stats, &g_stop);
    if (!o.quiet)
        print_status(&c, 1);
    unsigned long under = stats.frames_repeated - (c.hold_frames < stats.frames_repeated ? c.hold_frames
                                                                                       : stats.frames_repeated);
    fprintf(stderr, "%lu frames sent, %lu from the input, %lu repeated because the input was late; "
            "%lu audio samples (%lu silence)\n", stats.frames, stats.frames_source, under,
            stats.audio_samples, stats.audio_silence);
    if (stats.audio_adjust || stats.audio_clock_ppm != 0)
        fprintf(stderr, "Audio kept on the video clock: %lld samples %s (the device's audio clock "
                "%+.1f ppm against its video clock)\n",
                stats.audio_adjust < 0 ? -stats.audio_adjust : stats.audio_adjust,
                stats.audio_adjust < 0 ? "dropped" : "added", stats.audio_clock_ppm);
    if (st != PINNACLE_OK) {
        fprintf(stderr, "error: playout failed: %s\n", pinnacle_strerror(st));
        code = EXIT_DEVICE;
    } else if (src && analog_source_error(src)) {
        fprintf(stderr, "error: %s\n", analog_source_error(src));
        code = EXIT_DEVICE;
    } else if (g_stop) {
        fprintf(stderr, "Cancelled.\n");
        code = EXIT_CANCELLED;
    }
    pinnacle_render_close(&r);
    free(c.black);

close_dev:
    analog_source_close(src);
    pinnacle_close(&dev);
    pinnacle_lock_release(lock);
    return code;
}

int main(int argc, char **argv)
{
    int code = run(argc, argv);
    signal_finished();
    return code;
}
