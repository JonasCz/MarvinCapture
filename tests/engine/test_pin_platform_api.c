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

/* The calls an app on Android needs and the desktop GUIs do not: naming a USB device found
 * elsewhere (pin_usb_model, pin_device_fd_problem), opening one by file descriptor
 * (pin_open("fd:N")), the app's own directories (pin_set_app_dirs), the per-platform format
 * list and warnings (with the H.264 / HEVC formats that depend on the encoder probe), the
 * format settings (pin_format_options, the size-versioned pin_capture_opts_t and
 * pin_format_info_t, an older caller's single aspect for HDV too), and the keep-busy mode. Hardware-free; links src/api/pin_api.c. */

#include "../../src/api/pin_api.h"
#include "../../src/core/pin_thread_boost.h"
#include "../../src/core/pinnacle_lock.h"
#include "../../src/engine/pin_settings.h"
#include "../../src/sinks/pin_sink.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#else
#include <process.h>
#endif

/* pin_api.c: an older caller's pin_capture_opts_t as today's (not in pin_api.h) */
const pin_capture_opts_t *pin_capture_opts_import(const pin_capture_opts_t *o, pin_capture_opts_t *buf);

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static int exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* A fresh directory name under the temp directory: the time alone repeats when the test is run
 * again within the same second, and the second run then found the first one's files. */
static void temp_base(char *out, size_t cap, const char *what)
{
    static unsigned counter;
    const char *tmp = getenv("TMPDIR");
#if defined(_WIN32)
    if (!tmp || !tmp[0])
        tmp = getenv("TEMP");
    long pid = (long)_getpid();
#else
    long pid = (long)getpid();
#endif
    snprintf(out, cap, "%s/marvin-%s-%ld-%ld-%u", tmp && tmp[0] ? tmp : "/tmp", what,
             (long)time(NULL), pid, ++counter);
}

#if defined(__linux__)   /* only the Linux / Android fd test waits */
static void sleep_ms(int ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

static pin_device_info_t info(void)
{
    pin_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.size = sizeof(d);
    return d;
}

static void test_usb_model(void)
{
    pin_device_info_t d = info();
    char b[512];
    CHECK(pin_usb_model(0x2304, 0x0213, &d) == PIN_OK, "500-USB known");
    CHECK(strcmp(d.name, "Pinnacle Studio 500-USB") == 0, "500-USB name");
    CHECK(d.vid == 0x2304 && d.pid == 0x0213, "vid/pid");
    CHECK(d.state == PIN_DEV_READY, "500-USB ready");
    CHECK(d.hub_depth == -1, "hub depth unknown");
    CHECK(d.id[0] == 0 && d.serial[0] == 0 && d.owner_pid == 0, "no id, serial, owner");
    CHECK(d.size == sizeof(d), "size kept");
    CHECK(pin_device_fd_problem(&d, b, sizeof(b)) == 0 && b[0] == 0, "500-USB works from an fd");

    d = info();
    CHECK(pin_usb_model(0x2304, 0x0223, &d) == PIN_OK, "510-USB");
    d = info();
    CHECK(pin_usb_model(0x2304, 0x0212, &d) == PIN_OK && d.state == PIN_DEV_READY, "700-USB: supported");
    pin_device_display_name(&d, b, sizeof(b));
    CHECK(strcmp(b, "Pinnacle Studio 700-USB") == 0, "display name");

    /* the MovieBox Deluxe: described as the table has it, but not usable from an fd yet */
    d = info();
    CHECK(pin_usb_model(0x2304, 0x0206, &d) == PIN_OK && d.state == PIN_DEV_READY,
          "Deluxe described truthfully");
    CHECK(pin_device_fd_problem(&d, b, sizeof(b)) == 1 && strstr(b, "MovieBox Deluxe"), "Deluxe fd problem");

    d = info();
    CHECK(pin_usb_model(0x2304, 0x9999, &d) == PIN_ERR_NOT_FOUND, "unknown pid");
    CHECK(pin_usb_model(0x1234, 0x0213, &d) == PIN_ERR_NOT_FOUND, "other vendor");
    CHECK(pin_usb_model(0x2304, 0x0213, NULL) == PIN_ERR_ARG, "NULL out");
    CHECK(pin_device_fd_problem(NULL, b, sizeof(b)) == 0 && b[0] == 0, "fd problem NULL");

    /* a caller compiled before hub_depth: nothing written past its size */
    unsigned char buf[sizeof(pin_device_info_t) + 16];
    memset(buf, 0xAA, sizeof(buf));
    pin_device_info_t *old = (pin_device_info_t *)(void *)buf;
    old->size = (uint32_t)offsetof(pin_device_info_t, hub_depth);
    CHECK(pin_usb_model(0x2304, 0x0213, old) == PIN_OK, "old size");
    int untouched = 1;
    for (size_t i = offsetof(pin_device_info_t, hub_depth); i < sizeof(buf); i++)
        if (buf[i] != 0xAA)
            untouched = 0;
    CHECK(untouched && strcmp(old->name, "Pinnacle Studio 500-USB") == 0, "old layout respected");
}

static void test_open_fd(void)
{
    static const char *const bad[] = { "fd:", "fd:abc", "fd:-1", "fd: 3", "fd:3x", "fd:99999999999" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        pin_session_t *s = NULL;
        CHECK(pin_open(bad[i], &s) == PIN_ERR_ARG && s == NULL, bad[i]);
    }
#if !defined(_WIN32)
    /* a descriptor that was open once and is closed now */
    int fd = open("/dev/null", O_RDONLY);
    CHECK(fd >= 0, "open /dev/null");
    close(fd);
    char id[32];
    snprintf(id, sizeof(id), "fd:%d", fd);
    pin_session_t *s = NULL;
    CHECK(pin_open(id, &s) == PIN_ERR_ARG && s == NULL, "closed fd");

#if defined(__linux__)
    /* an open descriptor that is no USB device: pin_open() takes it (the device is opened
     * by the bring-up), the bring-up then fails cleanly */
    fd = open("/dev/null", O_RDWR);
    CHECK(fd >= 0, "open /dev/null rw");
    snprintf(id, sizeof(id), "fd:%d", fd);
    s = NULL;
    CHECK(pin_open(id, &s) == PIN_OK && s, "open fd session");
    if (s) {
        CHECK(pin_set_input(s, PIN_INPUT_DV) == PIN_OK, "set input");
        pin_status_snapshot_t st;
        int state = PIN_STATE_CLOSED;
        for (int i = 0; i < 200 && state != PIN_STATE_ERROR; i++) {
            memset(&st, 0, sizeof(st));
            st.size = sizeof(st);
            if (pin_get_status(s, &st) == PIN_OK)
                state = st.state;
            if (state != PIN_STATE_ERROR)
                sleep_ms(25);
        }
        CHECK(state == PIN_STATE_ERROR && st.last_error != PIN_OK && st.error_text[0],
              "not a USB device: error state");
        pin_close(s);
    }
    CHECK(fcntl(fd, F_GETFD) != -1, "the core does not close the caller's descriptor");
    close(fd);
#else
    /* macOS: libusb cannot wrap a descriptor there */
    fd = open("/dev/null", O_RDWR);
    snprintf(id, sizeof(id), "fd:%d", fd);
    s = NULL;
    CHECK(pin_open(id, &s) == PIN_ERR_ARG && s == NULL, "fd unsupported here");
    close(fd);
#endif
#else
    pin_session_t *s = NULL;
    CHECK(pin_open("fd:3", &s) == PIN_ERR_ARG && s == NULL, "fd unsupported on Windows");
#endif
}

static void test_app_dirs(void)
{
    char base[512];
    temp_base(base, sizeof(base), "appdirs");
    char cfg[600], run[600], tdir[600], ini[700];
    snprintf(cfg, sizeof(cfg), "%s/config/sub", base);   /* created by the core */
    snprintf(run, sizeof(run), "%s/run", base);
    snprintf(tdir, sizeof(tdir), "%s/tmp", base);
#if defined(_WIN32)
    snprintf(ini, sizeof(ini), "%s\\settings.ini", cfg);  /* joined with the native separator */
#else
    snprintf(ini, sizeof(ini), "%s/settings.ini", cfg);
#endif

    char before[1024] = "";
    pin_settings_default_path(before, sizeof(before));

    char longp[600];
    memset(longp, 'x', sizeof(longp) - 1);
    longp[sizeof(longp) - 1] = 0;
    CHECK(pin_set_app_dirs(longp, NULL, NULL) == PIN_ERR_ARG, "too long");
    char now[1024] = "";
    pin_settings_default_path(now, sizeof(now));
    CHECK(strcmp(now, before) == 0, "nothing changed by a refused call");

    CHECK(pin_set_app_dirs(cfg, run, tdir) == PIN_OK, "set app dirs");
    pin_settings_default_path(now, sizeof(now));
    CHECK(strcmp(now, ini) == 0, "settings path in config_dir");
    CHECK(pin_settings_set("test.app_dirs", "yes") == PIN_OK, "settings write");
    CHECK(exists(ini), "settings.ini in config_dir");
    char v[64] = "";
    CHECK(pin_settings_get("test.app_dirs", v, sizeof(v)) == PIN_OK && strcmp(v, "yes") == 0, "read back");

    /* a value the file cannot hold, and a section name of 64+ characters, are errors */
    CHECK(pin_settings_set("test.nl", "a\nb=c") == PIN_ERR_ARG, "newline in a value refused");
    CHECK(pin_settings_set("test.;k", "x") == PIN_ERR_ARG, "key starting with ; refused");
    char longsec[100];
    memset(longsec, 's', 64);
    strcpy(longsec + 64, ".k");
    CHECK(pin_settings_set(longsec, "x") == PIN_ERR_ARG, "64-char section refused on set");
    CHECK(pin_settings_get(longsec, v, sizeof(v)) == PIN_ERR_ARG, "64-char section refused on get");
    /* a value longer than the buffer: cut on a character boundary and reported */
    CHECK(pin_settings_set("test.utf", "ab\xc3\xa9\xc3\xa9") == PIN_OK, "utf-8 value");
    char small[5] = "";
    CHECK(pin_settings_get("test.utf", small, sizeof(small)) == PIN_ERR_ARG && strcmp(small, "ab\xc3\xa9") == 0,
          "truncation is reported and ends on a character");
    /* a settings file that exists but cannot be read is an error, not an empty value */
#if !defined(_WIN32)
    if (geteuid() != 0) {
        chmod(ini, 0);
        v[0] = 'x';
        v[1] = 0;
        CHECK(pin_settings_get("test.app_dirs", v, sizeof(v)) == PIN_ERR_IO && v[0] == 0,
              "unreadable settings: IO error, empty out");
        CHECK(pin_settings_set("test.app_dirs", "no") == PIN_ERR_IO, "unreadable settings: set refused");
        chmod(ini, 0600);
        CHECK(pin_settings_get("test.app_dirs", v, sizeof(v)) == PIN_OK && strcmp(v, "yes") == 0,
              "readable again");
    }
#endif
    /* the per-device key follows a serial that becomes known later */
    {
        char k1[128], k2[128];
        CHECK(pin_device_settings_key("", "usb:7-1", "gui.name", k1, sizeof(k1)) == PIN_OK, "key by id");
        CHECK(pin_settings_set(k1, "mine") == PIN_OK, "device setting by id");
        CHECK(pin_device_settings_key("0123456789ABCDEF", "usb:7-1", "gui.name", k2, sizeof(k2)) == PIN_OK,
              "key by serial");
        CHECK(pin_settings_get(k2, v, sizeof(v)) == PIN_OK && strcmp(v, "mine") == 0,
              "the setting moved to the serial's key");
        CHECK(pin_settings_get(k1, v, sizeof(v)) == PIN_OK && v[0] == 0, "the id's key is empty now");
    }

    /* device labels: stored per device, the serial as on the box label when there is none */
    {
        char b[256];
        pin_device_label("0123456789abcdef", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "...1732584193") == 0, "no label: the serial as on the label");
        pin_device_label("", "usb:7-2", b, sizeof(b));
        CHECK(strcmp(b, "usb:7-2") == 0, "no label, no serial: the id");
        CHECK(pin_device_label_set("0123456789abcdef", "usb:7-1", " Sony\nDSR-11 ") == PIN_OK, "label set");
        pin_device_label("0123456789ABCDEF", "usb:9-9", b, sizeof(b));
        CHECK(strcmp(b, "Sony DSR-11") == 0, "label read back, cleaned, by serial on another port");
        CHECK(pin_device_label_set("0123456789abcdef", "usb:7-1", "0123456789ABCDEF") == PIN_OK,
              "label set to the serial");
        pin_device_label("0123456789abcdef", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "...1732584193") == 0, "the serial again");
        CHECK(pin_device_settings_key("0123456789abcdef", "usb:7-1", "label", b, sizeof(b)) == PIN_OK
              && pin_settings_get(b, v, sizeof(v)) == PIN_OK && v[0] == 0, "label removed");
        CHECK(pin_device_label_set("0123456789abcdef", "usb:7-1", "Canon") == PIN_OK
              && pin_device_label_set("0123456789abcdef", "usb:7-1", " \t") == PIN_OK, "blank label");
        pin_device_label("0123456789abcdef", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "...1732584193") == 0, "blank: the serial again");
        CHECK(pin_device_label_set("0123456789abcdef", "usb:7-1", "Canon") == PIN_OK
              && pin_device_label_set("0123456789abcdef", "usb:7-1", "...1732584193") == PIN_OK, "label = default");
        pin_device_label("0123456789abcdef", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "...1732584193") == 0, "set to the default text: removed");
        pin_device_label_default("00308d1203ad82fb", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "...61702907") == 0, "500-USB label serial");
        pin_device_label_default("FFFF01010909A4A4", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "...16908287 (not unique)") == 0, "Deluxe: flagged");
        pin_format_serial("00308D1200000005", b, sizeof(b));
        CHECK(strcmp(b, "...00000005") == 0, "zero-padded to 8");
        pin_format_serial("REPLAY", b, sizeof(b));
        CHECK(strcmp(b, "REPLAY") == 0, "not a GUID: as is");
        pin_format_serial("", b, sizeof(b));
        CHECK(b[0] == 0, "empty");
        CHECK(pin_device_label_set("", "", "x") == PIN_ERR_ARG, "no serial, no id");
        pin_device_label_clean("a\r\nb", b, sizeof(b));
        CHECK(strcmp(b, "a b") == 0, "clean");
        CHECK(strcmp(pin_device_label_title(), "Relabel device") == 0, "title");
        CHECK(strstr(pin_device_label_help(), "not on the device") != NULL, "help");
        CHECK(strstr(pin_device_label_reset_help(), "serial") != NULL, "reset help");
    }

#if !defined(_WIN32)
    /* lock files in runtime_dir */
    pinnacle_lock_t *lk = NULL;
    CHECK(pinnacle_lock_acquire("usb:99-9", &lk) == PINNACLE_OK && lk, "lock in runtime_dir");
    char lockf[700];
    snprintf(lockf, sizeof(lockf), "%s/usb_99-9.lock", run);
    CHECK(exists(lockf), "lock file in runtime_dir");
    pinnacle_lock_release(lk);
#endif

    /* HDV MOV is written live: no temp file, neither in temp_dir nor next to the output */
#if defined(_WIN32)
    mkdir(tdir);
#else
    mkdir(tdir, 0700);
#endif
    char out[700], raw[800], beside[800];
    snprintf(out, sizeof(out), "%s/clip-0001.mov", base);
    snprintf(raw, sizeof(raw), "%s/clip-0001.mov.rawts.tmp", tdir);
    snprintf(beside, sizeof(beside), "%s.rawts.tmp", out);
    pin_sink_t *sk = pin_sink_create(PIN_FMT_HDV_MOV);
    CHECK(sk != NULL, "HDV MOV sink");
    if (sk) {
        pin_sink_params_t p;
        memset(&p, 0, sizeof(p));
        p.kind = PIN_KIND_HDV;
        p.width = 1440;
        p.height = 1080;
        p.fps_num = 25;
        p.fps_den = 1;
        p.aspect = PIN_ASPECT_16_9;
        p.audio_rate = 48000;
        p.audio_channels = 2;
        CHECK(sk->open(sk, out, &p) == PIN_OK, "HDV MOV open");
        CHECK(!exists(raw) && !exists(beside), "no temp file");
        sk->close(sk);       /* nothing written: no output */
        CHECK(!exists(out), "no pictures, no file");
    }

    /* back to the defaults */
    CHECK(pin_set_app_dirs(NULL, "", NULL) == PIN_OK, "restore");
    pin_settings_default_path(now, sizeof(now));
    CHECK(strcmp(now, before) == 0, "settings path restored");

    /* clean up (the lock file may stay behind after release) */
    remove(ini);
    char d[700];
    snprintf(d, sizeof(d), "%s/config", base);
    rmdir(cfg);
    rmdir(d);
#if !defined(_WIN32)
    remove(lockf);
#endif
    rmdir(run);
    rmdir(tdir);
    rmdir(base);
}

static void test_formats(void)
{
    pin_format_info_t f[PIN_FMT_COUNT];
    for (int i = 0; i < PIN_FMT_COUNT; i++) {
        memset(&f[i], 0, sizeof(f[i]));
        f[i].size = sizeof(f[i]);
    }
    int n = pin_formats(PIN_KIND_HDV, f, PIN_FMT_COUNT);
    /* every platform: the raw transport stream (the default), MOV and MKV */
    CHECK(n == 3 && f[0].format == PIN_FMT_HDV_TS && f[0].is_default && f[1].format == PIN_FMT_HDV_MOV &&
          f[2].format == PIN_FMT_HDV_MKV && f[1].scene_split_forced && f[2].scene_split_forced,
          "every platform: HDV raw TS, MOV, MKV");
    pin_format_info_t fi;
    memset(&fi, 0, sizeof(fi));
    fi.size = sizeof(fi);
    CHECK(pin_format_info(PIN_FMT_HDV_MOV, &fi) == PIN_OK && strcmp(fi.extension, "mov") == 0,
          "format info answers for every format");

    /* supports_aspect: what the sinks store (raw .dv / .m2t carry no aspect flag of ours) */
    for (int i = 0; i < PIN_FMT_COUNT; i++) {
        memset(&fi, 0, sizeof(fi));
        fi.size = sizeof(fi);
        CHECK(pin_format_info((pin_format_t)i, &fi) == PIN_OK && fi.size == sizeof(fi), "format info");
        int raw = i == PIN_FMT_DV_RAW || i == PIN_FMT_HDV_TS;
        CHECK(fi.supports_aspect == !raw, "supports_aspect: every format but raw .dv and .m2t");
        CHECK(fi.supports_title == (i != PIN_FMT_DV_RAW),
              "supports_title: every format but raw .dv (raw .m2t: its DVB service name)");
    }
    /* a caller from before supports_aspect: its own entry size, nothing written past it */
    const size_t old_fi = offsetof(pin_format_info_t, supports_aspect);
    unsigned char fbuf[PIN_FMT_COUNT * sizeof(pin_format_info_t)];
    memset(fbuf, 0xAA, sizeof(fbuf));
    ((pin_format_info_t *)fbuf)->size = (uint32_t)old_fi;
    int nd = pin_formats(PIN_KIND_DV, (pin_format_info_t *)fbuf, PIN_FMT_COUNT);
    CHECK(nd >= 3, "DV formats");
    for (int i = 0; i < nd; i++) {
        pin_format_info_t e;
        memset(&e, 0, sizeof(e));
        memcpy(&e, fbuf + (size_t)i * old_fi, old_fi);
        CHECK(e.size == old_fi && e.kind == PIN_KIND_DV, "old stride: each entry at its own place");
    }
    int untouched_f = 1;
    for (size_t i = (size_t)nd * old_fi; i < sizeof(fbuf); i++)
        if (fbuf[i] != 0xAA)
            untouched_f = 0;
    CHECK(untouched_f, "old stride: nothing written past the caller's entries");
    memset(fbuf, 0xAA, sizeof(fbuf));
    ((pin_format_info_t *)fbuf)->size = (uint32_t)old_fi;
    CHECK(pin_format_info(PIN_FMT_DV_AVI, (pin_format_info_t *)fbuf) == PIN_OK &&
          ((pin_format_info_t *)fbuf)->format == PIN_FMT_DV_AVI && fbuf[old_fi] == 0xAA,
          "format info, old size: nothing written past it");
    CHECK(pin_format_info(PIN_FMT_COUNT, &fi) == PIN_ERR_ARG && pin_format_info(PIN_FMT_DV_AVI, NULL) == PIN_ERR_ARG,
          "format info: bad arguments");

    char w[512];
    for (int i = 0; i < PIN_FMT_COUNT; i++) {
        memset(w, 'x', sizeof(w));
        pin_format_warning((pin_format_t)i, w, sizeof(w));
        int lossy = i == PIN_FMT_ANALOG_H264_MKV || i == PIN_FMT_ANALOG_HEVC_MKV ||
                    i == PIN_FMT_DV_H264_MKV || i == PIN_FMT_DV_HEVC_MKV;
        if (lossy)
            CHECK(strstr(w, "lossy") != NULL, "every platform: H.264 / HEVC are lossy");
#if defined(__ANDROID__)
        else if (i == PIN_FMT_ANALOG_AVI)
            CHECK(strstr(w, "75 GB") != NULL, "Android: uncompressed AVI warning");
        else
            CHECK(w[0] == 0, "Android: no warning");
#else
        else
            CHECK(w[0] == 0, "desktop: no other format warnings");
#endif
    }
    pin_format_warning(PIN_FMT_ANALOG_AVI, NULL, 0);    /* no crash */
}

static int listed(pin_kind_t kind, pin_format_t f)
{
    pin_format_info_t l[PIN_FMT_COUNT];
    for (int i = 0; i < PIN_FMT_COUNT; i++) {
        memset(&l[i], 0, sizeof(l[i]));
        l[i].size = sizeof(l[i]);
    }
    int n = pin_formats(kind, l, PIN_FMT_COUNT);
    for (int i = 0; i < n; i++)
        if (l[i].format == f) {
            CHECK(!l[i].is_default, "an H.264 / HEVC format is never the default");
            return 1;
        }
    return 0;
}

/* The H.264 / HEVC formats: listed only where the encoder probe found them. Linux has no
 * encoder; PIN_HWENC_ENCODER (tests only) makes FFV1 stand in for it. */
static void test_hwenc_formats(void)
{
    pin_format_info_t fi;
    memset(&fi, 0, sizeof(fi));
    fi.size = sizeof(fi);
    CHECK(pin_format_info(PIN_FMT_DV_HEVC_MKV, &fi) == PIN_OK && fi.kind == PIN_KIND_DV &&
          strcmp(fi.extension, "mkv") == 0 && fi.supports_title && fi.supports_scene_split &&
          fi.supports_retry && !fi.is_default, "DV HEVC: like the other DV formats");
    CHECK(strstr(fi.label, "HEVC") != NULL && strstr(fi.label, "hardware encoder") != NULL, "label");
    CHECK(pin_format_info(PIN_FMT_ANALOG_H264_MKV, &fi) == PIN_OK && fi.kind == PIN_KIND_ANALOG &&
          strcmp(fi.extension, "mkv") == 0 && fi.supports_title && !fi.supports_scene_split &&
          !fi.supports_retry && !fi.is_default, "analog H.264");

#if defined(__linux__) && !defined(__ANDROID__)
    CHECK(pin_encoders_probe() == 0, "Linux: no H.264 / HEVC encoder");
    CHECK(!listed(PIN_KIND_ANALOG, PIN_FMT_ANALOG_H264_MKV) && !listed(PIN_KIND_DV, PIN_FMT_DV_HEVC_MKV),
          "Linux: not listed");
    CHECK(listed(PIN_KIND_ANALOG, PIN_FMT_ANALOG_FFV1_MKV), "the others still are");
    setenv("PIN_HWENC_ENCODER", "ffv1", 1);
    CHECK(pin_encoders_probe() == (PIN_ENC_H264 | PIN_ENC_HEVC), "the stand-in opens for both");
    CHECK(listed(PIN_KIND_ANALOG, PIN_FMT_ANALOG_H264_MKV) && listed(PIN_KIND_ANALOG, PIN_FMT_ANALOG_HEVC_MKV) &&
          listed(PIN_KIND_DV, PIN_FMT_DV_H264_MKV) && listed(PIN_KIND_DV, PIN_FMT_DV_HEVC_MKV),
          "listed once the probe finds an encoder");
    CHECK(!listed(PIN_KIND_HDV, PIN_FMT_DV_H264_MKV), "not for HDV");
    setenv("PIN_HWENC_ENCODER", "no-such-encoder", 1);
    CHECK(pin_encoders_probe() == 0 && !listed(PIN_KIND_ANALOG, PIN_FMT_ANALOG_H264_MKV),
          "an encoder that is not there is not listed");
    unsetenv("PIN_HWENC_ENCODER");
    CHECK(pin_encoders_probe() == 0, "back to none");
#else
    int m = pin_encoders_probe();
    CHECK(listed(PIN_KIND_ANALOG, PIN_FMT_ANALOG_H264_MKV) == ((m & PIN_ENC_H264) != 0) &&
          listed(PIN_KIND_DV, PIN_FMT_DV_HEVC_MKV) == ((m & PIN_ENC_HEVC) != 0), "listed as probed");
    printf("encoders here: H.264 %s, HEVC %s\n", m & PIN_ENC_H264 ? "yes" : "no", m & PIN_ENC_HEVC ? "yes" : "no");
#endif
    CHECK(pin_encoders_probe() == pin_encoders_probe(), "cached");
}

/* pin_format_options() and the appended pin_capture_opts_t / pin_script_settings_t fields. */
static void test_format_settings(void)
{
    pin_format_options_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o) - 4;
    CHECK(pin_format_options(PIN_FMT_ANALOG_H264_MKV, &o) == PIN_ERR_ABI, "a size it does not know");
    o.size = sizeof(o);
    CHECK(pin_format_options(PIN_FMT_ANALOG_H264_MKV, &o) == PIN_OK && o.has_quality && o.has_deinterlace &&
          !o.has_ffv1_compression && o.quality_default == 18, "H.264 options");
    CHECK(pin_format_options(PIN_FMT_ANALOG_FFV1_MKV, &o) == PIN_OK && !o.has_quality &&
          !o.has_ffv1_compression, "FFV1 options: none (always smallest)");
    CHECK(pin_format_options(PIN_FMT_COUNT, &o) == PIN_ERR_ARG, "unknown format");
    char h[128];
    pin_format_quality_hint(PIN_FMT_DV_H264_MKV, 18, PIN_DEINTERLACE_DOUBLE_RATE, 0, h, sizeof(h));
    CHECK(strncmp(h, "About ", 6) == 0, "quality hint");

    pin_capture_opts_t d;
    memset(&d, 0, sizeof(d));
    pin_capture_opts_defaults(&d);
    CHECK(d.size == sizeof(d) && d.deinterlace == PIN_DEINTERLACE_DOUBLE_RATE && d.video_quality == 18 &&
          d.ffv1_compression == PIN_FFV1_SMALLEST && d.format_analog == PIN_FMT_ANALOG_AVI, "defaults");
    CHECK(d.aspect == PIN_ASPECT_AUTO && d.aspect_hdv == PIN_ASPECT_AUTO, "defaults: both aspects AUTO");

    /* a caller compiled before the format settings: only its own bytes are written */
    const size_t old = offsetof(pin_capture_opts_t, deinterlace);
    unsigned char buf[sizeof(pin_capture_opts_t) + 16];
    memset(buf, 0xAA, sizeof(buf));
    pin_capture_opts_t *oldo = (pin_capture_opts_t *)buf;
    oldo->size = (uint32_t)old;
    pin_capture_opts_defaults(oldo);
    CHECK(oldo->size == old && oldo->retry == 0 && oldo->format_dv == PIN_FMT_DV_RAW, "old size: filled");
    int untouched = 1;
    for (size_t i = old; i < sizeof(buf); i++)
        if (buf[i] != 0xAA)
            untouched = 0;
    CHECK(untouched, "old size: nothing written past it");

    /* a caller from before aspect_hdv had one aspect for every file: HDV files keep getting it */
    const size_t old4 = offsetof(pin_capture_opts_t, aspect_hdv);
    memset(buf, 0xAA, sizeof(buf));
    oldo->size = (uint32_t)old4;
    pin_capture_opts_defaults(oldo);
    untouched = 1;
    for (size_t i = old4; i < sizeof(buf); i++)
        if (buf[i] != 0xAA)
            untouched = 0;
    CHECK(oldo->size == old4 && oldo->ffv1_compression == PIN_FFV1_SMALLEST && untouched,
          "size before aspect_hdv: filled, nothing written past it");
    oldo->aspect = PIN_ASPECT_16_9;
    pin_capture_opts_t imp;
    const pin_capture_opts_t *in = pin_capture_opts_import(oldo, &imp);
    CHECK(in == &imp && in->size == sizeof(imp) && in->aspect == PIN_ASPECT_16_9 &&
          in->aspect_hdv == PIN_ASPECT_16_9 && in->ffv1_compression == PIN_FFV1_SMALLEST,
          "size before aspect_hdv: aspect_hdv = aspect");
    memset(buf, 0xAA, sizeof(buf));
    oldo->size = (uint32_t)old;
    pin_capture_opts_defaults(oldo);
    oldo->aspect = PIN_ASPECT_4_3;
    in = pin_capture_opts_import(oldo, &imp);
    CHECK(in == &imp && in->aspect_hdv == PIN_ASPECT_4_3 && in->video_quality == 18,
          "size before the format settings: aspect_hdv = aspect, the rest defaults");
    pin_capture_opts_defaults(&d);
    d.aspect = PIN_ASPECT_16_9;
    d.aspect_hdv = PIN_ASPECT_4_3;
    CHECK(pin_capture_opts_import(&d, &imp) == &d, "today's size: taken as it is");

    pin_script_t *sc = NULL;
    char err[256];
    const char *argv[] = { "-i", "svideo", "--quality", "23", "--deinterlace", "no",
                           "--format", "hevc-mkv" };
    CHECK(pin_script_parse(8, argv, &sc, err, sizeof(err)) == PIN_OK, "parse");
    pin_script_settings_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.size = sizeof(ss);
    CHECK(pin_script_settings(sc, &ss) == PIN_OK && ss.has_video_quality && ss.video_quality == 23 &&
          ss.has_deinterlace && ss.deinterlace == PIN_DEINTERLACE_KEEP_FIELDS && !ss.has_ffv1_compression &&
          ss.has_format_analog &&
          ss.format_analog == PIN_FMT_ANALOG_HEVC_MKV, "script settings");
    const size_t old_ss = offsetof(pin_script_settings_t, has_deinterlace);
    unsigned char sbuf[sizeof(pin_script_settings_t) + 16];
    memset(sbuf, 0xAA, sizeof(sbuf));
    pin_script_settings_t *olds = (pin_script_settings_t *)sbuf;
    olds->size = (uint32_t)old_ss;
    CHECK(pin_script_settings(sc, olds) == PIN_OK && olds->size == old_ss && olds->has_input, "old size accepted");
    untouched = 1;
    for (size_t i = old_ss; i < sizeof(sbuf); i++)
        if (sbuf[i] != 0xAA)
            untouched = 0;
    CHECK(untouched, "script settings, old size: nothing written past it");
    olds->size = 7;
    CHECK(pin_script_settings(sc, olds) == PIN_ERR_ABI, "a size it does not know");
    pin_script_free(sc);
}

static void test_keep_busy(void)
{
    pin_set_cpu_keep_busy(PIN_KEEP_BUSY_ON);
    CHECK(pin_thread_get_keep_busy() == PIN_KEEP_BUSY_ON, "on");
    pin_set_cpu_keep_busy(PIN_KEEP_BUSY_OFF);
    CHECK(pin_thread_get_keep_busy() == PIN_KEEP_BUSY_OFF, "off");
    pin_set_cpu_keep_busy(7);
    pin_set_cpu_keep_busy(-1);
    CHECK(pin_thread_get_keep_busy() == PIN_KEEP_BUSY_OFF, "other values ignored");
    pin_set_cpu_keep_busy(PIN_KEEP_BUSY_AUTO);
    CHECK(pin_thread_get_keep_busy() == PIN_KEEP_BUSY_AUTO, "auto");

#if defined(__linux__)
    /* what the read loops do with it */
    pin_thread_boost_t b;
    pin_set_cpu_keep_busy(PIN_KEEP_BUSY_ON);
    pin_thread_boost(&b);
    CHECK(b.busy == 1, "on: a core is kept busy");
    pin_thread_unboost(&b);
    CHECK(b.busy == 0, "on: stopped again");
    pin_set_cpu_keep_busy(PIN_KEEP_BUSY_OFF);
    pin_thread_boost(&b);
    CHECK(b.busy == 0, "off: never");
    pin_thread_unboost(&b);
    pin_set_cpu_keep_busy(PIN_KEEP_BUSY_AUTO);
    pin_thread_boost(&b);
    CHECK(b.busy == (b.pmqos_fd < 0), "auto: only without the latency request");
    pin_thread_unboost(&b);
#endif
}

/* The About text every GUI shows: one paragraph naming the whole family, not one model. */
static void test_about(void)
{
    const char *a = pin_app_about();
    CHECK(a && strlen(a) > 40, "about: text");
    CHECK(strchr(a, '\n') == NULL, "about: one paragraph");
    CHECK(strstr(a, "500-USB") && strstr(a, "510-USB") && strstr(a, "700-USB") && strstr(a, "710-USB")
          && strstr(a, "Deluxe"), "about: every model");
}

/* The front-end driven update check: weekly rule, what is remembered (needs its own config dir). */
static void test_update_state(void)
{
    char base[512], cfg[600];
    temp_base(base, sizeof(base), "update");
    snprintf(cfg, sizeof(cfg), "%s/config", base);
    CHECK(pin_set_app_dirs(cfg, NULL, NULL) == PIN_OK, "update: app dirs");

    const char *ver = pin_app_version();
    char newer[64], same[64], file[256];
    snprintf(newer, sizeof(newer), "%s.1", ver);   /* "1.0" -> "1.0.1": newer */
    snprintf(same, sizeof(same), "%s", ver);
    const int64_t t0 = 1800000000, week = 7 * 24 * 60 * 60;
    pin_update_info_t u;
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);

    CHECK(strncmp(pin_update_url(), "https://", 8) == 0 || getenv("MARVIN_UPDATE_URL"), "default address");
    CHECK(pin_update_due(t0) == 1, "never checked: due");
    CHECK(pin_update_known(&u) == 0 && u.available == 0, "nothing known yet");

    snprintf(file, sizeof(file), "{\"version\": \"%s\", \"release_notes\": \"First line.\\nSecond \\\"line\\\".\", \"download_url\": \"https://example.com/get\"}", newer);
    CHECK(pin_update_check_json("junk", 4, t0, &u) == PIN_ERR_IO, "invalid file rejected");
    CHECK(pin_update_due(t0) == 1 && pin_update_known(&u) == 0, "invalid file remembers nothing");
    CHECK(pin_update_check_json(file, strlen(file), t0, &u) == PIN_OK && u.available == 1, "newer found");
    CHECK(pin_update_due(t0 + 60) == 0, "not due right after");
    CHECK(pin_update_due(t0 + week - 1) == 0, "not due within the week");
    CHECK(pin_update_due(t0 + week) == 1, "due after a week");
    CHECK(pin_update_due(t0 - 3600) == 1, "due when the clock went back");

    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(pin_update_known(&u) == 1 && u.available == 1, "remembered");
    CHECK(strcmp(u.latest, newer) == 0 && strcmp(u.current, ver) == 0, "remembered versions");
    CHECK(strcmp(u.download_url, "https://example.com/get") == 0, "remembered address");
    CHECK(strcmp(u.notes, "First line.\nSecond \"line\".") == 0, "remembered release notes");
    char text[256];
    pin_format_update(&u, text, sizeof(text));
    CHECK(strstr(text, newer) != NULL && strstr(text, "is available") != NULL, "notice text");

    /* a later check finds nothing newer (the app was updated, or the release was withdrawn) */
    snprintf(file, sizeof(file), "{\"version\": \"%s\"}", same);
    CHECK(pin_update_check_json(file, strlen(file), t0 + week, &u) == PIN_OK && u.available == 0, "same: not available");
    CHECK(pin_update_known(&u) == 0, "notice gone");
    CHECK(pin_update_due(t0 + week + 60) == 0, "the second check counted too");

    CHECK(pin_update_check_json(NULL, 0, t0, &u) == PIN_ERR_ARG, "no json");
    u.size = 4;
    CHECK(pin_update_check_json(file, strlen(file), t0, &u) == PIN_ERR_ABI, "small struct");

    /* pin_update_refresh(): downloads (here: reads a local file) only when due, else uses what is remembered */
    char vf[700];
    snprintf(vf, sizeof(vf), "%s/VERSION", base);
    FILE *f = fopen(vf, "wb");
    CHECK(f != NULL, "update: write VERSION file");
    if (f) {
        fprintf(f, "{\"version\": \"%s\", \"release_notes\": \"Notes.\\nMore.\", \"download_url\": \"https://example.com/x\"}", newer);
        fclose(f);
    }
    char envs[800];
    snprintf(envs, sizeof(envs), "MARVIN_UPDATE_URL=%s", vf);
    putenv(envs);
    pin_set_app_dirs(cfg, NULL, NULL);
    pin_settings_set("update.last_check", "");
    pin_settings_set("update.latest", "");
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(pin_update_refresh(&u, 1000) == 1 && u.available == 1, "refresh: downloads when due");
    CHECK(strcmp(u.latest, newer) == 0 && strcmp(u.notes, "Notes.\nMore.") == 0, "refresh: fresh notes");
    CHECK(pin_update_due((int64_t)time(NULL)) == 0, "refresh: counted as checked");
    f = fopen(vf, "wb");
    if (f) {
        fputs("garbage", f);
        fclose(f);
    }
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(pin_update_refresh(&u, 1000) == 1 && strcmp(u.latest, newer) == 0 && strcmp(u.notes, "Notes.\nMore.") == 0,
          "refresh: not due, uses the remembered result and notes");
    pin_settings_set("update.last_check", "1");   /* long ago: due, but the file is now invalid */
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(pin_update_refresh(&u, 1000) == 1 && strcmp(u.latest, newer) == 0, "refresh: failed download keeps the old result");
    CHECK(pin_update_due((int64_t)time(NULL)) == 1, "refresh: a failed download is retried");
#if !defined(_WIN32)
    /* "set empty" turns the check off; the Windows C runtime cannot hold an empty variable
     * (putenv("X=") removes it, and the default address applies), so this is POSIX only */
    putenv("MARVIN_UPDATE_URL=");
    CHECK(pin_update_due((int64_t)time(NULL)) == 0, "turned off: never due");
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(pin_update_refresh(&u, 1000) == 1, "turned off: still shows the remembered one");
#else
    putenv("MARVIN_UPDATE_URL=");
#endif

    CHECK(pin_set_app_dirs(NULL, "", NULL) == PIN_OK, "update: restore app dirs");
}

int main(void)
{
    test_about();
    test_update_state();
    test_usb_model();
    test_open_fd();
    test_app_dirs();
    test_formats();
    test_hwenc_formats();
    test_format_settings();
    test_keep_busy();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK\n");
    return 0;
}
