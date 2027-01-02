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
 * elsewhere (marvin_usb_model, marvin_device_fd_problem), opening one by file descriptor
 * (marvin_open("fd:N")), the app's own directories (marvin_set_app_dirs), the per-platform format
 * list and warnings (with the H.264 / HEVC formats that depend on the encoder probe), the
 * format settings (the size-versioned marvin_capture_opts_t and
 * marvin_format_info_t, an older caller's single aspect for HDV too), and the keep-busy mode. Hardware-free; links src/api/marvin_api.c. */

#include "../../src/api/marvin_api.h"
#include "../../src/core/marvin_thread_boost.h"
#include "../../src/core/marvin_hw_lock.h"
#include "../../src/engine/marvin_settings.h"
#include "../../src/sinks/marvin_sink.h"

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

/* marvin_api.c: an older caller's marvin_capture_opts_t as today's (not in marvin_api.h) */
const marvin_capture_opts_t *marvin_capture_opts_import(const marvin_capture_opts_t *o, marvin_capture_opts_t *buf);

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

static marvin_device_info_t info(void)
{
    marvin_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.size = sizeof(d);
    return d;
}

static void test_usb_model(void)
{
    marvin_device_info_t d = info();
    char b[512];
    CHECK(marvin_usb_model(0x2304, 0x0213, &d) == MARVIN_OK, "500-USB known");
    CHECK(strcmp(d.name, "Pinnacle 500-USB") == 0, "500-USB name");
    CHECK(d.vid == 0x2304 && d.pid == 0x0213, "vid/pid");
    CHECK(d.state == MARVIN_DEV_READY, "500-USB ready");
    CHECK(d.hub_depth == -1, "hub depth unknown");
    CHECK(d.id[0] == 0 && d.serial[0] == 0 && d.owner_pid == 0, "no id, serial, owner");
    CHECK(d.size == sizeof(d), "size kept");
    CHECK(marvin_device_fd_problem(&d, b, sizeof(b)) == 0 && b[0] == 0, "500-USB works from an fd");

    /* the MovieBox Deluxe: described as the table has it, but not usable from an fd yet */
    d = info();
    CHECK(marvin_usb_model(0x2304, 0x0206, &d) == MARVIN_OK && d.state == MARVIN_DEV_READY,
          "Deluxe described truthfully");
    CHECK(marvin_device_fd_problem(&d, b, sizeof(b)) == 1 && strstr(b, "MovieBox Deluxe"), "Deluxe fd problem");

    d = info();
    CHECK(marvin_usb_model(0x2304, 0x9999, &d) == MARVIN_ERR_NOT_FOUND, "unknown pid");
    CHECK(marvin_usb_model(0x1234, 0x0213, &d) == MARVIN_ERR_NOT_FOUND, "other vendor");
    CHECK(marvin_usb_model(0x2304, 0x0213, NULL) == MARVIN_ERR_ARG, "NULL out");
    CHECK(marvin_device_fd_problem(NULL, b, sizeof(b)) == 0 && b[0] == 0, "fd problem NULL");

    /* a caller compiled before hub_depth: nothing written past its size */
    unsigned char buf[sizeof(marvin_device_info_t) + 16];
    memset(buf, 0xAA, sizeof(buf));
    marvin_device_info_t *old = (marvin_device_info_t *)(void *)buf;
    old->size = (uint32_t)offsetof(marvin_device_info_t, hub_depth);
    CHECK(marvin_usb_model(0x2304, 0x0213, old) == MARVIN_OK, "old size");
    int untouched = 1;
    for (size_t i = offsetof(marvin_device_info_t, hub_depth); i < sizeof(buf); i++)
        if (buf[i] != 0xAA)
            untouched = 0;
    CHECK(untouched && strcmp(old->name, "Pinnacle 500-USB") == 0, "old layout respected");
}

static void test_open_fd(void)
{
    static const char *const bad[] = { "fd:", "fd:abc", "fd:-1", "fd: 3", "fd:3x", "fd:99999999999" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        marvin_session_t *s = NULL;
        CHECK(marvin_open(bad[i], &s) == MARVIN_ERR_ARG && s == NULL, bad[i]);
    }
#if !defined(_WIN32)
    /* a descriptor that was open once and is closed now */
    int fd = open("/dev/null", O_RDONLY);
    CHECK(fd >= 0, "open /dev/null");
    close(fd);
    char id[32];
    snprintf(id, sizeof(id), "fd:%d", fd);
    marvin_session_t *s = NULL;
    CHECK(marvin_open(id, &s) == MARVIN_ERR_ARG && s == NULL, "closed fd");

#if defined(__linux__)
    /* an open descriptor that is no USB device: marvin_open() takes it (the device is opened
     * by the bring-up), the bring-up then fails cleanly */
    fd = open("/dev/null", O_RDWR);
    CHECK(fd >= 0, "open /dev/null rw");
    snprintf(id, sizeof(id), "fd:%d", fd);
    s = NULL;
    CHECK(marvin_open(id, &s) == MARVIN_OK && s, "open fd session");
    if (s) {
        CHECK(marvin_set_input(s, MARVIN_INPUT_DV) == MARVIN_OK, "set input");
        marvin_status_snapshot_t st;
        int state = MARVIN_STATE_CLOSED;
        for (int i = 0; i < 200 && state != MARVIN_STATE_ERROR; i++) {
            memset(&st, 0, sizeof(st));
            st.size = sizeof(st);
            if (marvin_get_status(s, &st) == MARVIN_OK)
                state = st.state;
            if (state != MARVIN_STATE_ERROR)
                sleep_ms(25);
        }
        CHECK(state == MARVIN_STATE_ERROR && st.last_error != MARVIN_OK && st.error_text[0],
              "not a USB device: error state");
        marvin_close(s);
    }
    CHECK(fcntl(fd, F_GETFD) != -1, "the core does not close the caller's descriptor");
    close(fd);
#else
    /* macOS: libusb cannot wrap a descriptor there */
    fd = open("/dev/null", O_RDWR);
    snprintf(id, sizeof(id), "fd:%d", fd);
    s = NULL;
    CHECK(marvin_open(id, &s) == MARVIN_ERR_ARG && s == NULL, "fd unsupported here");
    close(fd);
#endif
#else
    marvin_session_t *s = NULL;
    CHECK(marvin_open("fd:3", &s) == MARVIN_ERR_ARG && s == NULL, "fd unsupported on Windows");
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
    marvin_settings_default_path(before, sizeof(before));

    char longp[600];
    memset(longp, 'x', sizeof(longp) - 1);
    longp[sizeof(longp) - 1] = 0;
    CHECK(marvin_set_app_dirs(longp, NULL, NULL) == MARVIN_ERR_ARG, "too long");
    char now[1024] = "";
    marvin_settings_default_path(now, sizeof(now));
    CHECK(strcmp(now, before) == 0, "nothing changed by a refused call");

    CHECK(marvin_set_app_dirs(cfg, run, tdir) == MARVIN_OK, "set app dirs");
    marvin_settings_default_path(now, sizeof(now));
    CHECK(strcmp(now, ini) == 0, "settings path in config_dir");
    CHECK(marvin_settings_set("test.app_dirs", "yes") == MARVIN_OK, "settings write");
    CHECK(exists(ini), "settings.ini in config_dir");
    char v[64] = "";
    CHECK(marvin_settings_get("test.app_dirs", v, sizeof(v)) == MARVIN_OK && strcmp(v, "yes") == 0, "read back");

    /* a value the file cannot hold, and a section name of 64+ characters, are errors */
    CHECK(marvin_settings_set("test.nl", "a\nb=c") == MARVIN_ERR_ARG, "newline in a value refused");
    CHECK(marvin_settings_set("test.;k", "x") == MARVIN_ERR_ARG, "key starting with ; refused");
    char longsec[100];
    memset(longsec, 's', 64);
    strcpy(longsec + 64, ".k");
    CHECK(marvin_settings_set(longsec, "x") == MARVIN_ERR_ARG, "64-char section refused on set");
    CHECK(marvin_settings_get(longsec, v, sizeof(v)) == MARVIN_ERR_ARG, "64-char section refused on get");
    /* a value longer than the buffer: cut on a character boundary and reported */
    CHECK(marvin_settings_set("test.utf", "ab\xc3\xa9\xc3\xa9") == MARVIN_OK, "utf-8 value");
    char small[5] = "";
    CHECK(marvin_settings_get("test.utf", small, sizeof(small)) == MARVIN_ERR_ARG && strcmp(small, "ab\xc3\xa9") == 0,
          "truncation is reported and ends on a character");
    /* a settings file that exists but cannot be read is an error, not an empty value */
#if !defined(_WIN32)
    if (geteuid() != 0) {
        chmod(ini, 0);
        v[0] = 'x';
        v[1] = 0;
        CHECK(marvin_settings_get("test.app_dirs", v, sizeof(v)) == MARVIN_ERR_IO && v[0] == 0,
              "unreadable settings: IO error, empty out");
        CHECK(marvin_settings_set("test.app_dirs", "no") == MARVIN_ERR_IO, "unreadable settings: set refused");
        chmod(ini, 0600);
        CHECK(marvin_settings_get("test.app_dirs", v, sizeof(v)) == MARVIN_OK && strcmp(v, "yes") == 0,
              "readable again");
    }
#endif
    /* the per-device key follows a serial that becomes known later */
    {
        char k1[128], k2[128];
        CHECK(marvin_device_settings_key("", "usb:7-1", "gui.name", k1, sizeof(k1)) == MARVIN_OK, "key by id");
        CHECK(marvin_settings_set(k1, "mine") == MARVIN_OK, "device setting by id");
        CHECK(marvin_device_settings_key("0123456789ABCDEF", "usb:7-1", "gui.name", k2, sizeof(k2)) == MARVIN_OK,
              "key by serial");
        CHECK(marvin_settings_get(k2, v, sizeof(v)) == MARVIN_OK && strcmp(v, "mine") == 0,
              "the setting moved to the serial's key");
        CHECK(marvin_settings_get(k1, v, sizeof(v)) == MARVIN_OK && v[0] == 0, "the id's key is empty now");
    }

    /* device labels: stored per device, the serial as on the box label when there is none */
    {
        char b[256];
        marvin_device_label("0123456789abcdef", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "1732584193") == 0, "no label: the serial as on the label");
        marvin_device_label("", "usb:7-2", b, sizeof(b));
        CHECK(strcmp(b, "usb:7-2") == 0, "no label, no serial: the id");
        CHECK(marvin_device_label_set("0123456789abcdef", "usb:7-1", " Sony\nDSR-11 ") == MARVIN_OK, "label set");
        marvin_device_label("0123456789ABCDEF", "usb:9-9", b, sizeof(b));
        CHECK(strcmp(b, "Sony DSR-11") == 0, "label read back, cleaned, by serial on another port");
        CHECK(marvin_device_label_set("0123456789abcdef", "usb:7-1", "0123456789ABCDEF") == MARVIN_OK,
              "label set to the serial");
        marvin_device_label("0123456789abcdef", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "1732584193") == 0, "the serial again");
        CHECK(marvin_device_settings_key("0123456789abcdef", "usb:7-1", "label", b, sizeof(b)) == MARVIN_OK
              && marvin_settings_get(b, v, sizeof(v)) == MARVIN_OK && v[0] == 0, "label removed");
        CHECK(marvin_device_label_set("0123456789abcdef", "usb:7-1", "Canon") == MARVIN_OK
              && marvin_device_label_set("0123456789abcdef", "usb:7-1", " \t") == MARVIN_OK, "blank label");
        marvin_device_label("0123456789abcdef", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "1732584193") == 0, "blank: the serial again");
        CHECK(marvin_device_label_set("0123456789abcdef", "usb:7-1", "Canon") == MARVIN_OK
              && marvin_device_label_set("0123456789abcdef", "usb:7-1", "1732584193") == MARVIN_OK, "label = default");
        marvin_device_label("0123456789abcdef", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "1732584193") == 0, "set to the default text: removed");
        marvin_device_label_default("00308d1203ad82fb", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "61702907") == 0, "500-USB label serial");
        marvin_device_label_default("FFFF01010909A4A4", "usb:7-1", b, sizeof(b));
        CHECK(strcmp(b, "16908287 (not unique)") == 0, "Deluxe: flagged");
        marvin_format_serial("00308D1200000005", b, sizeof(b));
        CHECK(strcmp(b, "00000005") == 0, "zero-padded to 8");
        marvin_format_serial("REPLAY", b, sizeof(b));
        CHECK(strcmp(b, "REPLAY") == 0, "not a GUID: as is");
        marvin_format_serial("", b, sizeof(b));
        CHECK(b[0] == 0, "empty");
        CHECK(marvin_device_label_set("", "", "x") == MARVIN_ERR_ARG, "no serial, no id");
        marvin_device_label_clean("a\r\nb", b, sizeof(b));
        CHECK(strcmp(b, "a b") == 0, "clean");
        CHECK(strcmp(marvin_device_label_title(), "Relabel device") == 0, "title");
        CHECK(strstr(marvin_device_label_help(), "not on the device") != NULL, "help");
        CHECK(strstr(marvin_device_label_reset_help(), "serial") != NULL, "reset help");
    }

#if !defined(_WIN32)
    /* lock files in runtime_dir */
    marvin_hw_lock_t *lk = NULL;
    CHECK(marvin_hw_lock_acquire("usb:99-9", &lk) == MARVIN_HW_OK && lk, "lock in runtime_dir");
    char lockf[700];
    snprintf(lockf, sizeof(lockf), "%s/usb_99-9.lock", run);
    CHECK(exists(lockf), "lock file in runtime_dir");
    marvin_hw_lock_release(lk);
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
    marvin_sink_t *sk = marvin_sink_create(MARVIN_FMT_HDV_MOV);
    CHECK(sk != NULL, "HDV MOV sink");
    if (sk) {
        marvin_sink_params_t p;
        memset(&p, 0, sizeof(p));
        p.kind = MARVIN_KIND_HDV;
        p.width = 1440;
        p.height = 1080;
        p.fps_num = 25;
        p.fps_den = 1;
        p.aspect = MARVIN_ASPECT_16_9;
        p.audio_rate = 48000;
        p.audio_channels = 2;
        CHECK(sk->open(sk, out, &p) == MARVIN_OK, "HDV MOV open");
        CHECK(!exists(raw) && !exists(beside), "no temp file");
        sk->close(sk);       /* nothing written: no output */
        CHECK(!exists(out), "no pictures, no file");
    }

    /* back to the defaults */
    CHECK(marvin_set_app_dirs(NULL, "", NULL) == MARVIN_OK, "restore");
    marvin_settings_default_path(now, sizeof(now));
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
    marvin_format_info_t f[MARVIN_FMT_COUNT];
    for (int i = 0; i < MARVIN_FMT_COUNT; i++) {
        memset(&f[i], 0, sizeof(f[i]));
        f[i].size = sizeof(f[i]);
    }
    int n = marvin_formats(MARVIN_KIND_HDV, f, MARVIN_FMT_COUNT);
    /* every platform: the raw transport stream (the default), the repaired one, MOV and MKV */
    CHECK(n == 4 && f[0].format == MARVIN_FMT_HDV_TS && f[0].is_default && f[1].format == MARVIN_FMT_HDV_TS_REPAIR &&
          !f[1].scene_split_forced && strcmp(f[1].extension, "m2t") == 0 && f[2].format == MARVIN_FMT_HDV_MOV &&
          f[3].format == MARVIN_FMT_HDV_MKV && f[2].scene_split_forced && f[3].scene_split_forced,
          "every platform: HDV raw TS, repaired TS, MOV, MKV");
    marvin_format_info_t fi;
    memset(&fi, 0, sizeof(fi));
    fi.size = sizeof(fi);
    CHECK(marvin_format_info(MARVIN_FMT_HDV_MOV, &fi) == MARVIN_OK && strcmp(fi.extension, "mov") == 0,
          "format info answers for every format");

    /* supports_aspect: what the sinks store (raw .dv / .m2t carry no aspect flag of ours) */
    for (int i = 0; i < MARVIN_FMT_COUNT; i++) {
        memset(&fi, 0, sizeof(fi));
        fi.size = sizeof(fi);
        CHECK(marvin_format_info((marvin_format_t)i, &fi) == MARVIN_OK && fi.size == sizeof(fi), "format info");
        int raw = i == MARVIN_FMT_DV_RAW || i == MARVIN_FMT_HDV_TS || i == MARVIN_FMT_HDV_TS_REPAIR;
        CHECK(fi.supports_aspect == !raw, "supports_aspect: every format but raw .dv and .m2t");
        CHECK(fi.supports_title == (i != MARVIN_FMT_DV_RAW),
              "supports_title: every format but raw .dv (raw .m2t: its DVB service name)");
    }
    /* a caller from before supports_aspect: its own entry size, nothing written past it */
    const size_t old_fi = offsetof(marvin_format_info_t, supports_aspect);
    unsigned char fbuf[MARVIN_FMT_COUNT * sizeof(marvin_format_info_t)];
    memset(fbuf, 0xAA, sizeof(fbuf));
    ((marvin_format_info_t *)fbuf)->size = (uint32_t)old_fi;
    int nd = marvin_formats(MARVIN_KIND_DV, (marvin_format_info_t *)fbuf, MARVIN_FMT_COUNT);
    CHECK(nd >= 3, "DV formats");
    for (int i = 0; i < nd; i++) {
        marvin_format_info_t e;
        memset(&e, 0, sizeof(e));
        memcpy(&e, fbuf + (size_t)i * old_fi, old_fi);
        CHECK(e.size == old_fi && e.kind == MARVIN_KIND_DV, "old stride: each entry at its own place");
    }
    int untouched_f = 1;
    for (size_t i = (size_t)nd * old_fi; i < sizeof(fbuf); i++)
        if (fbuf[i] != 0xAA)
            untouched_f = 0;
    CHECK(untouched_f, "old stride: nothing written past the caller's entries");
    memset(fbuf, 0xAA, sizeof(fbuf));
    ((marvin_format_info_t *)fbuf)->size = (uint32_t)old_fi;
    CHECK(marvin_format_info(MARVIN_FMT_DV_AVI, (marvin_format_info_t *)fbuf) == MARVIN_OK &&
          ((marvin_format_info_t *)fbuf)->format == MARVIN_FMT_DV_AVI && fbuf[old_fi] == 0xAA,
          "format info, old size: nothing written past it");
    CHECK(marvin_format_info(MARVIN_FMT_COUNT, &fi) == MARVIN_ERR_ARG && marvin_format_info(MARVIN_FMT_DV_AVI, NULL) == MARVIN_ERR_ARG,
          "format info: bad arguments");

    char w[512];
    for (int i = 0; i < MARVIN_FMT_COUNT; i++) {
        memset(w, 'x', sizeof(w));
        marvin_format_warning((marvin_format_t)i, w, sizeof(w));
        int lossy = i == MARVIN_FMT_ANALOG_H264_MKV || i == MARVIN_FMT_ANALOG_HEVC_MKV ||
                    i == MARVIN_FMT_DV_H264_MKV || i == MARVIN_FMT_DV_HEVC_MKV;
        if (lossy)
            CHECK(strstr(w, "lossy") != NULL, "every platform: H.264 / HEVC are lossy");
#if defined(__ANDROID__)
        else if (i == MARVIN_FMT_ANALOG_AVI)
            CHECK(strstr(w, "75 GB") != NULL, "Android: uncompressed AVI warning");
        else
            CHECK(w[0] == 0, "Android: no warning");
#else
        else
            CHECK(w[0] == 0, "desktop: no other format warnings");
#endif
    }
    marvin_format_warning(MARVIN_FMT_ANALOG_AVI, NULL, 0);  /* no crash */
}

static int listed(marvin_kind_t kind, marvin_format_t f)
{
    marvin_format_info_t l[MARVIN_FMT_COUNT];
    for (int i = 0; i < MARVIN_FMT_COUNT; i++) {
        memset(&l[i], 0, sizeof(l[i]));
        l[i].size = sizeof(l[i]);
    }
    int n = marvin_formats(kind, l, MARVIN_FMT_COUNT);
    for (int i = 0; i < n; i++)
        if (l[i].format == f) {
            CHECK(!l[i].is_default, "an H.264 / HEVC format is never the default");
            return 1;
        }
    return 0;
}

/* The H.264 / HEVC formats: listed only where the encoder probe found them. Linux has no
 * encoder; MARVIN_HWENC_ENCODER (tests only) makes FFV1 stand in for it. */
static void test_hwenc_formats(void)
{
    marvin_format_info_t fi;
    memset(&fi, 0, sizeof(fi));
    fi.size = sizeof(fi);
    CHECK(marvin_format_info(MARVIN_FMT_DV_HEVC_MKV, &fi) == MARVIN_OK && fi.kind == MARVIN_KIND_DV &&
          strcmp(fi.extension, "mkv") == 0 && fi.supports_title && fi.supports_scene_split &&
          fi.supports_retry && !fi.is_default, "DV HEVC: like the other DV formats");
    CHECK(strstr(fi.label, "HEVC") != NULL && strstr(fi.label, "hardware encoder") != NULL, "label");
    CHECK(marvin_format_info(MARVIN_FMT_ANALOG_H264_MKV, &fi) == MARVIN_OK && fi.kind == MARVIN_KIND_ANALOG &&
          strcmp(fi.extension, "mkv") == 0 && fi.supports_title && !fi.supports_scene_split &&
          !fi.supports_retry && !fi.is_default, "analog H.264");

#if defined(__linux__) && !defined(__ANDROID__)
    CHECK(marvin_encoders_probe() == 0, "Linux: no H.264 / HEVC encoder");
    CHECK(!listed(MARVIN_KIND_ANALOG, MARVIN_FMT_ANALOG_H264_MKV) && !listed(MARVIN_KIND_DV, MARVIN_FMT_DV_HEVC_MKV),
          "Linux: not listed");
    CHECK(listed(MARVIN_KIND_ANALOG, MARVIN_FMT_ANALOG_FFV1_MKV), "the others still are");
    setenv("MARVIN_HWENC_ENCODER", "ffv1", 1);
    CHECK(marvin_encoders_probe() == (MARVIN_ENC_H264 | MARVIN_ENC_HEVC), "the stand-in opens for both");
    CHECK(listed(MARVIN_KIND_ANALOG, MARVIN_FMT_ANALOG_H264_MKV) && listed(MARVIN_KIND_ANALOG, MARVIN_FMT_ANALOG_HEVC_MKV) &&
          listed(MARVIN_KIND_DV, MARVIN_FMT_DV_H264_MKV) && listed(MARVIN_KIND_DV, MARVIN_FMT_DV_HEVC_MKV),
          "listed once the probe finds an encoder");
    CHECK(!listed(MARVIN_KIND_HDV, MARVIN_FMT_DV_H264_MKV), "not for HDV");
    setenv("MARVIN_HWENC_ENCODER", "no-such-encoder", 1);
    CHECK(marvin_encoders_probe() == 0 && !listed(MARVIN_KIND_ANALOG, MARVIN_FMT_ANALOG_H264_MKV),
          "an encoder that is not there is not listed");
    unsetenv("MARVIN_HWENC_ENCODER");
    CHECK(marvin_encoders_probe() == 0, "back to none");
#else
    int m = marvin_encoders_probe();
    CHECK(listed(MARVIN_KIND_ANALOG, MARVIN_FMT_ANALOG_H264_MKV) == ((m & MARVIN_ENC_H264) != 0) &&
          listed(MARVIN_KIND_DV, MARVIN_FMT_DV_HEVC_MKV) == ((m & MARVIN_ENC_HEVC) != 0), "listed as probed");
    printf("encoders here: H.264 %s, HEVC %s\n", m & MARVIN_ENC_H264 ? "yes" : "no", m & MARVIN_ENC_HEVC ? "yes" : "no");
#endif
    CHECK(marvin_encoders_probe() == marvin_encoders_probe(), "cached");
}

/* marvin_format_options() and the appended marvin_capture_opts_t / marvin_script_settings_t fields. */
static void test_format_settings(void)
{
    marvin_capture_opts_t d;
    memset(&d, 0, sizeof(d));
    marvin_capture_opts_defaults(&d);
    CHECK(d.size == sizeof(d) && d.deinterlace == MARVIN_DEINTERLACE_DOUBLE_RATE && d.video_quality == 18 &&
          d.ffv1_compression == MARVIN_FFV1_SMALLEST && d.format_analog == MARVIN_FMT_ANALOG_AVI, "defaults");
    CHECK(d.pcm_audio == -1 && d.timecode_track == 1, "defaults: PCM audio by format, timecode on");
    CHECK(d.aspect == MARVIN_ASPECT_AUTO && d.aspect_hdv == MARVIN_ASPECT_AUTO, "defaults: both aspects AUTO");

    /* attempts per section: the items, and what goes into the options */
    CHECK(d.retry_attempts == MARVIN_RETRY_ATTEMPTS_AUTO(3), "defaults: auto, up to 3");
    CHECK(marvin_retry_attempts_count() == 8 && !strcmp(marvin_retry_attempts_label(0), "None") &&
          !strcmp(marvin_retry_attempts_label(1), "Auto, up to 3") && !strcmp(marvin_retry_attempts_label(7), "5"), "attempts: labels");
    for (int i = 0; i < marvin_retry_attempts_count(); i++) {
        marvin_capture_opts_t o = d;
        o.retry = 1;
        o.retry_attempts = marvin_retry_attempts_value(i);
        CHECK(marvin_retry_attempts_item(o.retry_attempts) == i, "attempts: value and back");
        marvin_capture_opts_normalize(&o);
        CHECK(o.retry == (i > 0) && o.retry_attempts == marvin_retry_attempts_value(i), "attempts: kept; None: no retry");
    }
    CHECK(marvin_retry_attempts_item(0) == 1 && marvin_retry_attempts_item(10) == 1, "attempts: missing or no item: the default");
    static const int A[][2] = { { 0, 103 }, { -5, 103 }, { 10, 10 }, { 11, 10 }, { 101, 10 }, { 102, 102 }, { 110, 110 }, { 111, 10 } };
    for (unsigned i = 0; i < sizeof(A) / sizeof(A[0]); i++) {
        marvin_capture_opts_t o = d;
        o.retry = 1;
        o.retry_attempts = A[i][0];
        marvin_capture_opts_normalize(&o);
        CHECK(o.retry == 1 && o.retry_attempts == A[i][1], "attempts: into the range");
    }

    /* a caller compiled before the format settings: only its own bytes are written */
    const size_t old = offsetof(marvin_capture_opts_t, deinterlace);
    unsigned char buf[sizeof(marvin_capture_opts_t) + 16];
    memset(buf, 0xAA, sizeof(buf));
    marvin_capture_opts_t *oldo = (marvin_capture_opts_t *)buf;
    oldo->size = (uint32_t)old;
    marvin_capture_opts_defaults(oldo);
    CHECK(oldo->size == old && oldo->retry == 0 && oldo->format_dv == MARVIN_FMT_DV_RAW, "old size: filled");
    int untouched = 1;
    for (size_t i = old; i < sizeof(buf); i++)
        if (buf[i] != 0xAA)
            untouched = 0;
    CHECK(untouched, "old size: nothing written past it");

    /* a caller from before aspect_hdv had one aspect for every file: HDV files keep getting it */
    const size_t old4 = offsetof(marvin_capture_opts_t, aspect_hdv);
    memset(buf, 0xAA, sizeof(buf));
    oldo->size = (uint32_t)old4;
    marvin_capture_opts_defaults(oldo);
    untouched = 1;
    for (size_t i = old4; i < sizeof(buf); i++)
        if (buf[i] != 0xAA)
            untouched = 0;
    CHECK(oldo->size == old4 && oldo->ffv1_compression == MARVIN_FFV1_SMALLEST && untouched,
          "size before aspect_hdv: filled, nothing written past it");
    oldo->aspect = MARVIN_ASPECT_16_9;
    marvin_capture_opts_t imp;
    const marvin_capture_opts_t *in = marvin_capture_opts_import(oldo, &imp);
    CHECK(in == &imp && in->size == sizeof(imp) && in->aspect == MARVIN_ASPECT_16_9 &&
          in->aspect_hdv == MARVIN_ASPECT_16_9 && in->ffv1_compression == MARVIN_FFV1_SMALLEST,
          "size before aspect_hdv: aspect_hdv = aspect");
    memset(buf, 0xAA, sizeof(buf));
    oldo->size = (uint32_t)old;
    marvin_capture_opts_defaults(oldo);
    oldo->aspect = MARVIN_ASPECT_4_3;
    in = marvin_capture_opts_import(oldo, &imp);
    CHECK(in == &imp && in->aspect_hdv == MARVIN_ASPECT_4_3 && in->video_quality == 18 &&
          in->pcm_audio == -1 && in->timecode_track == 1,
          "size before the format settings: aspect_hdv = aspect, the rest defaults");
    marvin_capture_opts_defaults(&d);
    d.aspect = MARVIN_ASPECT_16_9;
    d.aspect_hdv = MARVIN_ASPECT_4_3;
    CHECK(marvin_capture_opts_import(&d, &imp) == &d, "today's size: taken as it is");

    marvin_script_t *sc = NULL;
    char err[256];
    const char *argv[] = { "-i", "svideo", "--quality", "23", "--deinterlace", "no",
                           "--format", "hevc-mkv" };
    CHECK(marvin_script_parse(8, argv, &sc, err, sizeof(err)) == MARVIN_OK, "parse");
    marvin_script_settings_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.size = sizeof(ss);
    CHECK(marvin_script_settings(sc, &ss) == MARVIN_OK && ss.has_video_quality && ss.video_quality == 23 &&
          ss.has_deinterlace && ss.deinterlace == MARVIN_DEINTERLACE_KEEP_FIELDS && !ss.has_ffv1_compression &&
          ss.has_format_analog &&
          ss.format_analog == MARVIN_FMT_ANALOG_HEVC_MKV, "script settings");
    const size_t old_ss = offsetof(marvin_script_settings_t, has_deinterlace);
    unsigned char sbuf[sizeof(marvin_script_settings_t) + 16];
    memset(sbuf, 0xAA, sizeof(sbuf));
    marvin_script_settings_t *olds = (marvin_script_settings_t *)sbuf;
    olds->size = (uint32_t)old_ss;
    CHECK(marvin_script_settings(sc, olds) == MARVIN_OK && olds->size == old_ss && olds->has_input, "old size accepted");
    untouched = 1;
    for (size_t i = old_ss; i < sizeof(sbuf); i++)
        if (sbuf[i] != 0xAA)
            untouched = 0;
    CHECK(untouched, "script settings, old size: nothing written past it");
    olds->size = 7;
    CHECK(marvin_script_settings(sc, olds) == MARVIN_ERR_ABI, "a size it does not know");
    marvin_script_free(sc);
}

static void test_keep_busy(void)
{
    marvin_set_cpu_keep_busy(MARVIN_KEEP_BUSY_ON);
    CHECK(marvin_thread_get_keep_busy() == MARVIN_KEEP_BUSY_ON, "on");
    marvin_set_cpu_keep_busy(MARVIN_KEEP_BUSY_OFF);
    CHECK(marvin_thread_get_keep_busy() == MARVIN_KEEP_BUSY_OFF, "off");
    marvin_set_cpu_keep_busy(7);
    marvin_set_cpu_keep_busy(-1);
    CHECK(marvin_thread_get_keep_busy() == MARVIN_KEEP_BUSY_OFF, "other values ignored");
    marvin_set_cpu_keep_busy(MARVIN_KEEP_BUSY_AUTO);
    CHECK(marvin_thread_get_keep_busy() == MARVIN_KEEP_BUSY_AUTO, "auto");

#if defined(__linux__)
    /* what the read loops do with it */
    marvin_thread_boost_t b;
    marvin_set_cpu_keep_busy(MARVIN_KEEP_BUSY_ON);
    marvin_thread_boost(&b);
    CHECK(b.busy == 1, "on: a core is kept busy");
    marvin_thread_unboost(&b);
    CHECK(b.busy == 0, "on: stopped again");
    marvin_set_cpu_keep_busy(MARVIN_KEEP_BUSY_OFF);
    marvin_thread_boost(&b);
    CHECK(b.busy == 0, "off: never");
    marvin_thread_unboost(&b);
    marvin_set_cpu_keep_busy(MARVIN_KEEP_BUSY_AUTO);
    marvin_thread_boost(&b);
    CHECK(b.busy == (b.pmqos_fd < 0), "auto: only without the latency request");
    marvin_thread_unboost(&b);
#endif
}

/* The front-end driven update check: weekly rule, what is remembered (needs its own config dir). */
static void test_update_state(void)
{
    char base[512], cfg[600];
    temp_base(base, sizeof(base), "update");
    snprintf(cfg, sizeof(cfg), "%s/config", base);
    CHECK(marvin_set_app_dirs(cfg, NULL, NULL) == MARVIN_OK, "update: app dirs");

    const char *ver = marvin_app_version();
    const char *date = marvin_app_build_date();
    CHECK(strlen(date) == 10 && date[4] == '-' && date[7] == '-', "build date is YYYY-MM-DD");
    char newer[64], same[64], file[256];
    snprintf(newer, sizeof(newer), "%s.1", ver);   /* "1.0" -> "1.0.1": newer */
    snprintf(same, sizeof(same), "%s", ver);
    const int64_t t0 = 1800000000, week = 7 * 24 * 60 * 60;
    marvin_update_info_t u;
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);

    CHECK(strncmp(marvin_update_url(), "https://", 8) == 0 || getenv("MARVIN_UPDATE_URL"), "default address");
    CHECK(marvin_update_due(t0) == 1, "never checked: due");
    CHECK(marvin_update_known(&u) == 0 && u.available == 0, "nothing known yet");

    snprintf(file, sizeof(file), "{\"version\": \"%s\", \"release_notes\": \"First line.\\nSecond \\\"line\\\".\", \"download_url\": \"https://example.com/get\"}", newer);
    CHECK(marvin_update_check_json("junk", 4, t0, &u) == MARVIN_ERR_IO, "invalid file rejected");
    CHECK(marvin_update_due(t0) == 1 && marvin_update_known(&u) == 0, "invalid file remembers nothing");
    CHECK(marvin_update_check_json(file, strlen(file), t0, &u) == MARVIN_OK && u.available == 1, "newer found");
    CHECK(marvin_update_due(t0 + 60) == 0, "not due right after");
    CHECK(marvin_update_due(t0 + week - 1) == 0, "not due within the week");
    CHECK(marvin_update_due(t0 + week) == 1, "due after a week");
    CHECK(marvin_update_due(t0 - 3600) == 1, "due when the clock went back");

    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(marvin_update_known(&u) == 1 && u.available == 1, "remembered");
    CHECK(strcmp(u.latest, newer) == 0 && strcmp(u.current, ver) == 0, "remembered versions");
    CHECK(strcmp(u.download_url, "https://example.com/get") == 0, "remembered address");
    CHECK(strcmp(u.notes, "First line.\nSecond \"line\".") == 0, "remembered release notes");
    char text[256];
    marvin_format_update(&u, text, sizeof(text));
    CHECK(strstr(text, newer) != NULL && strstr(text, "is available") != NULL, "notice text");

    /* a later check finds nothing newer (the app was updated, or the release was withdrawn) */
    snprintf(file, sizeof(file), "{\"version\": \"%s\"}", same);
    CHECK(marvin_update_check_json(file, strlen(file), t0 + week, &u) == MARVIN_OK && u.available == 0, "same: not available");
    CHECK(marvin_update_known(&u) == 0, "notice gone");
    CHECK(marvin_update_due(t0 + week + 60) == 0, "the second check counted too");

    CHECK(marvin_update_check_json(NULL, 0, t0, &u) == MARVIN_ERR_ARG, "no json");
    u.size = 4;
    CHECK(marvin_update_check_json(file, strlen(file), t0, &u) == MARVIN_ERR_ABI, "small struct");

    /* marvin_update_refresh(): downloads (here: reads a local file) only when due, else uses what is remembered */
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
    marvin_set_app_dirs(cfg, NULL, NULL);
    marvin_settings_set("update.last_check", "");
    marvin_settings_set("update.latest", "");
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(marvin_update_refresh(&u, 1000) == 1 && u.available == 1, "refresh: downloads when due");
    CHECK(strcmp(u.latest, newer) == 0 && strcmp(u.notes, "Notes.\nMore.") == 0, "refresh: fresh notes");
    CHECK(marvin_update_due((int64_t)time(NULL)) == 0, "refresh: counted as checked");
    f = fopen(vf, "wb");
    if (f) {
        fputs("garbage", f);
        fclose(f);
    }
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(marvin_update_refresh(&u, 1000) == 1 && strcmp(u.latest, newer) == 0 && strcmp(u.notes, "Notes.\nMore.") == 0,
          "refresh: not due, uses the remembered result and notes");
    marvin_settings_set("update.last_check", "1");  /* long ago: due, but the file is now invalid */
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(marvin_update_refresh(&u, 1000) == 1 && strcmp(u.latest, newer) == 0, "refresh: failed download keeps the old result");
    CHECK(marvin_update_due((int64_t)time(NULL)) == 1, "refresh: a failed download is retried");
#if !defined(_WIN32)
    /* "set empty" turns the check off; the Windows C runtime cannot hold an empty variable
     * (putenv("X=") removes it, and the default address applies), so this is POSIX only */
    putenv("MARVIN_UPDATE_URL=");
    CHECK(marvin_update_due((int64_t)time(NULL)) == 0, "turned off: never due");
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    CHECK(marvin_update_refresh(&u, 1000) == 1, "turned off: still shows the remembered one");
#else
    putenv("MARVIN_UPDATE_URL=");
#endif

    CHECK(marvin_set_app_dirs(NULL, "", NULL) == MARVIN_OK, "update: restore app dirs");
}

int main(void)
{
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
