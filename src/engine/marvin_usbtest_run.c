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

/* MarvinUSBtest on a unit (marvin_usbtest_run.h). Stream start and stop as the analog source does them
 * (marvin_asrc_anacap.c), with the same queue policy, so a result shows what a capture would see. */

#include "marvin_usbtest_run.h"

#include "marvin_ajoin.h"
#include "marvin_devsel.h"
#include "marvin_exe_dir.h"
#include "marvin_keepup.h"

#include "../core/marvin_fs.h"
#include "../core/marvin_host_perf.h"
#include "../core/marvin_log.h"
#include "../core/marvin_thread_boost.h"
#include "../core/marvin_usbring.h"
#include "../core/marvin_hw_bringup.h"
#include "../core/marvin_hw_enum.h"
#include "../core/marvin_hw_fpkt.h"
#include "../core/marvin_hw_mode.h"
#include "marvin_usb_topology.h"
#include "fx2fw_proto.h"

#include <libusb-1.0/libusb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#include <cfgmgr32.h>
#else
#include <limits.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#define IMAGE_NAME    "usbtest"
#define IMAGE_DESIGN  6u
#define IMAGE_MAX     (4u << 20)
#define REG_GEN       0x20
#define REG_PEAKS     0x30      /* 30-33: FIFO high-water, longest wait (cleared by reading) */
#define REG_CUT       0x34      /* 34-3f: records cut, record counter, samples */
#define CTRL_ON       (MARVIN_FPKT_CTRL_STREAMS | MARVIN_FPKT_CTRL_TEST)
#define BAD_SAVE_MAX  1000u     /* entries in the --save-bad file */

struct marvin_usbtest_run {
    marvin_usbtest_run_cfg_t cfg;
    marvin_hw_device_t dev;
    marvin_hw_lock_t *lock;
    marvin_hw_bringup_t bu;
    int dev_open, image_loaded;
    int direct, audio;
    unsigned transfers, transfer_bytes, audio_transfers;
    size_t ring_bytes;
    marvin_usbtest_info_t info;
    char unit[80], firmware[64], image[96], os[96], libusb[32], controller[192], speed[32], boost[64];
    FILE *bad;
    unsigned bad_n;
    int bad_error;

    /* one step */
    marvin_hw_fpkt_t fp;
    marvin_hw_fpkt_loop_cfg_t lc;
    marvin_hw_fpkt_loop_stats_t ls;
    marvin_hw_status_t reader_st;
    volatile int reader_stop, reader_done, producer_done;
    marvin_usbring_t *ring;
    pthread_t reader, worker;
    int reader_on, worker_on, audio_on;
    pthread_mutex_t mu;             /* what follows: the worker's, read by the caller */
    marvin_fpkt_t *f;
    marvin_usbtest_t *v;
    marvin_usbtest_meter_t meter;
    uint64_t feed_ms, last_data_ms;
    int frozen;                     /* past the judged window: the data is thrown away */
    uint8_t prev[MARVIN_USBTEST_RECORD_MAX + 1];
    unsigned prev_len;
};

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms_(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static int stopped(const marvin_usbtest_run_t *h)
{
    return h->cfg.stop && *h->cfg.stop;
}

/* ------------------------------------------------------------------ the host, for the report */

static void os_text(char *out, size_t cap)
{
#if defined(_WIN32)
    OSVERSIONINFOW v;
    memset(&v, 0, sizeof(v));
    v.dwOSVersionInfoSize = sizeof(v);
    typedef LONG(WINAPI * rtl_fn)(OSVERSIONINFOW *);
    rtl_fn rtl = (rtl_fn)(void (*)(void))GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (rtl && rtl(&v) == 0)
        snprintf(out, cap, "Windows %lu.%lu.%lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    else
        snprintf(out, cap, "Windows");
#else
    struct utsname u;
    if (uname(&u) == 0)
        snprintf(out, cap, "%.30s %.40s %.20s", u.sysname, u.release, u.machine);
    else
        snprintf(out, cap, "unknown");
#endif
}

#if defined(_WIN32)
/* a devnode's registry property as UTF-8 (a multi-string: its first) */
static int devnode_text(DEVINST inst, ULONG prop, char *out, size_t cap)
{
    WCHAR w[512];
    ULONG size = sizeof(w) - sizeof(WCHAR);
    memset(w, 0, sizeof(w));
    out[0] = 0;
    if (CM_Get_DevNode_Registry_PropertyW(inst, prop, NULL, w, &size, 0) != CR_SUCCESS)
        return 0;
    /* cut in UTF-16 first, so that what fits is whole characters */
    int n = (int)wcslen(w);
    while (n > 0 && WideCharToMultiByte(CP_UTF8, 0, w, n, NULL, 0, NULL, NULL) >= (int)cap)
        n--;
    if (n > 0 && w[n - 1] >= 0xD800 && w[n - 1] < 0xDC00)
        n--;
    int got = n > 0 ? WideCharToMultiByte(CP_UTF8, 0, w, n, out, (int)cap - 1, NULL, NULL) : 0;
    out[got > 0 ? got : 0] = 0;
    return got > 0;
}

/* The host controller above the unit found by VID/PID and hub port chain (as marvin_hw_enum.c does). */
static void controller_text(const uint8_t *ports, int nports, unsigned vid, unsigned pid, int bus, char *out,
                            size_t cap)
{
    (void)bus;
    snprintf(out, cap, "unknown");
    ULONG len = 0;
    const ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    if (nports <= 0 || CM_Get_Device_ID_List_SizeW(&len, L"USB", flags) != CR_SUCCESS || !len)
        return;
    WCHAR *ids = calloc(len, sizeof(WCHAR));
    if (!ids || CM_Get_Device_ID_ListW(L"USB", ids, len, flags) != CR_SUCCESS) {
        free(ids);
        return;
    }
    WCHAR prefix[40];
    _snwprintf(prefix, 39, L"USB\\VID_%04X&PID_%04X\\", vid, pid);
    prefix[39] = 0;
    int found = 0;
    for (WCHAR *id = ids; *id; id += wcslen(id) + 1) {
        DEVINST inst, up;
        char loc[512];
        uint8_t p[8];
        if (_wcsnicmp(id, prefix, wcslen(prefix)) != 0 ||
            CM_Locate_DevNodeW(&inst, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
            !devnode_text(inst, CM_DRP_LOCATION_PATHS, loc, sizeof(loc)) ||
            marvin_hw_enum_location_ports(loc, p, (int)sizeof(p)) != nports || memcmp(p, ports, (size_t)nports) != 0)
            continue;
        /* up past the hubs and the root hub: the first node that is no USB device */
        WCHAR pid_w[256];
        int levels = 0;
        while (levels++ < 12 && CM_Get_Parent(&up, inst, 0) == CR_SUCCESS &&
               CM_Get_Device_IDW(up, pid_w, 256, 0) == CR_SUCCESS) {
            inst = up;
            if (_wcsnicmp(pid_w, L"USB\\", 4) == 0)
                continue;
            char name[128] = "", svc[48] = "", inst_id[256] = "", ven[24] = "";
            devnode_text(inst, CM_DRP_DEVICEDESC, name, sizeof(name));
            devnode_text(inst, CM_DRP_SERVICE, svc, sizeof(svc));
            WideCharToMultiByte(CP_UTF8, 0, pid_w, -1, inst_id, sizeof(inst_id), NULL, NULL);
            /* only the vendor and device id of the instance id: nothing that names this PC */
            const char *v = strstr(inst_id, "VEN_");
            if (!strncmp(inst_id, "PCI\\", 4) && v)
                snprintf(ven, sizeof(ven), ", PCI %.17s", v);
            char line[192];
            snprintf(line, sizeof(line), "%s (%s%s)", name, svc, ven);
            if (found && strcmp(line, out) != 0) {
                snprintf(out, cap, "unknown (two units on the same ports of two controllers)");
                free(ids);
                return;
            }
            snprintf(out, cap, "%s", line);
            found = 1;
            break;
        }
    }
    free(ids);
}
#elif defined(__linux__)
static int sys_text(const char *dir, const char *name, char *out, size_t cap)
{
    char path[PATH_MAX];
    if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, name) >= sizeof(path))
        return 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    int ok = fgets(out, (int)cap, f) != NULL;
    fclose(f);
    if (ok)
        out[strcspn(out, "\n")] = 0;
    return ok;
}

static void controller_text(const uint8_t *ports, int nports, unsigned vid, unsigned pid, int bus, char *out,
                            size_t cap)
{
    (void)ports; (void)nports; (void)vid; (void)pid;
    snprintf(out, cap, "unknown");
    char link[64], real[PATH_MAX];
    snprintf(link, sizeof(link), "/sys/bus/usb/devices/usb%d", bus);
    if (!realpath(link, real))
        return;
    char *s = strrchr(real, '/');
    if (!s || s == real)
        return;
    *s = 0;                     /* the root hub's parent: the controller */
    char drv[PATH_MAX], target[PATH_MAX] = "";
    ssize_t n = -1;
    if ((size_t)snprintf(drv, sizeof(drv), "%s/driver", real) < sizeof(drv))
        n = readlink(drv, target, sizeof(target) - 1);
    target[n > 0 ? n : 0] = 0;
    const char *d = strrchr(target, '/');
    char ven[16], dev[16];
    if (sys_text(real, "vendor", ven, sizeof(ven)) && sys_text(real, "device", dev, sizeof(dev)))
        snprintf(out, cap, "%.40s, PCI %.6s:%.6s", d ? d + 1 : "?", ven, dev);
    else
        snprintf(out, cap, "%.40s (%.80s)", d ? d + 1 : "?", strrchr(real, '/') ? strrchr(real, '/') + 1 : real);
}
#else
static void controller_text(const uint8_t *ports, int nports, unsigned vid, unsigned pid, int bus, char *out,
                            size_t cap)
{
    (void)ports; (void)nports; (void)vid; (void)pid;
    snprintf(out, cap, "bus %d (libusb gives no controller name here)", bus);
}
#endif

static void host_info(marvin_usbtest_run_t *h)
{
    libusb_device *me = libusb_get_device(h->dev.handle);
    const struct libusb_version *lv = libusb_get_version();
    snprintf(h->libusb, sizeof(h->libusb), "%u.%u.%u.%u", lv->major, lv->minor, lv->micro, lv->nano);
    os_text(h->os, sizeof(h->os));
    switch (libusb_get_device_speed(me)) {
    case LIBUSB_SPEED_FULL: snprintf(h->speed, sizeof(h->speed), "full speed (12 Mbit/s)"); break;
    case LIBUSB_SPEED_HIGH: snprintf(h->speed, sizeof(h->speed), "high speed (480 Mbit/s)"); break;
    case LIBUSB_SPEED_SUPER: snprintf(h->speed, sizeof(h->speed), "SuperSpeed"); break;
    default: snprintf(h->speed, sizeof(h->speed), "unknown");
    }
    uint8_t ports[8];
    int nports = libusb_get_port_numbers(me, ports, (int)sizeof(ports));
    int bus = libusb_get_bus_number(me);
    h->info.hub_depth = marvin_usb_hub_depth(ports, nports);
    struct libusb_device_descriptor dd;
    unsigned vid = MARVIN_HW_VID, pid = h->dev.model ? h->dev.model->pid : 0;
    controller_text(ports, nports, vid, pid, bus, h->controller, sizeof(h->controller));
    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(h->dev.usb_ctx, &list);
    int others = n < 0 ? -1 : 0;
    for (ssize_t i = 0; i < n; i++) {
        /* devices sharing the bus: not the hubs, not this unit */
        if (libusb_get_bus_number(list[i]) == bus && libusb_get_device_address(list[i]) != libusb_get_device_address(me) &&
            libusb_get_device_descriptor(list[i], &dd) == 0 && dd.bDeviceClass != LIBUSB_CLASS_HUB)
            others++;
    }
    if (n >= 0)
        libusb_free_device_list(list, 1);
    h->info.other_devices = others;
    int perf = marvin_host_perf_check();
#if defined(_WIN32)
    h->info.power_plan = perf & MARVIN_HOST_PERF_POWER_PLAN ? "power saving (Balanced or Power saver)"
                                                         : "not a power saving plan";
#elif defined(__linux__)
    h->info.power_plan = perf & MARVIN_HOST_PERF_CPU_LATENCY ? "/dev/cpu_dma_latency not writable"
                                                          : "/dev/cpu_dma_latency writable";
#else
    (void)perf;
#endif
    h->info.version = MARVIN_APP_VERSION;
    h->info.unit = h->unit;
    h->info.firmware = h->firmware;
    h->info.image = h->image;
    h->info.os = h->os;
    h->info.libusb = h->libusb;
    h->info.controller = h->controller;
    h->info.speed = h->speed;
}

/* ------------------------------------------------------------------ open */

static int say(char *why, size_t cap, int code, const char *fmt, const char *a, const char *b)
{
    if (why && cap)
        snprintf(why, cap, fmt, a, b);
    return code;
}

static int reg_wr(marvin_usbtest_run_t *h, uint8_t reg, uint8_t v)
{
    return marvin_hw_bringup_reg_write(&h->bu, reg, &v, 1);
}

static int set_alt(marvin_usbtest_run_t *h, int alt)
{
    return libusb_set_interface_alt_setting(h->dev.handle, MARVIN_HW_INTERFACE_NUM, alt) == 0 ? 0 : -1;
}

/* This build's usbtest image: the listed bytes (SHA-256) with a passing .lint, at the manifest's clock. */
static int load_image(marvin_usbtest_run_t *h, char *why, size_t cap)
{
    const marvin_image_entry_t *e = marvin_image_find(MARVIN_IMAGE_FPGA, IMAGE_NAME);
    if (!e || e->design != IMAGE_DESIGN)
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "this build has no %s image in its manifest%s", IMAGE_NAME, "");
    char exe[1024] = "", beside[1100] = "firmware", path[1200];
    if (marvin_exe_dir(exe, sizeof(exe)) == 0)
        snprintf(beside, sizeof(beside), "%s/firmware", exe);
    const char *dirs[] = { beside, "firmware" };
#ifdef MARVIN_SOURCE_DIR
    const char *src = MARVIN_SOURCE_DIR;
#else
    const char *src = NULL;
#endif
    if (marvin_hw_mode_find_file(e, dirs, 2, src, path, sizeof(path)) != 0)
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "the FPGA image %s was not found (firmware/ next to the "
                   "program or in the current folder, or %s of the source tree; with its .lint)", IMAGE_NAME, e->file);
    int lint = marvin_fpkt_lint_check(path, NULL);
    if (lint != MARVIN_FPKT_LINT_OK)
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "%s: not loaded: %s", path, marvin_fpkt_lint_text(lint));
    FILE *f = marvin_fs_fopen(path, "rb");
    uint8_t *data = f ? malloc(IMAGE_MAX) : NULL;
    size_t n = data ? fread(data, 1, IMAGE_MAX, f) : 0;
    if (f)
        fclose(f);
    if (!n) {
        free(data);
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "%s cannot be read%s", path, "");
    }
    if (h->cfg.progress)
        h->cfg.progress(h->cfg.user, "Loading the FPGA image", -1);
    set_alt(h, MARVIN_HW_ALT_SETTING_IDLE);     /* a killed program may have left alt 3: no load there */
    marvin_hw_fx2fw_fpga_t st;
    memset(&st, 0, sizeof(st));
    marvin_hw_fx2fw_err_t le = marvin_hw_fx2fw_load_image(&h->bu.fw, e->design, 0, data, (uint32_t)n, h->bu.use_ep2, 50,
                                                          300, NULL, NULL, &st);
    free(data);
    if (le != MARVIN_HW_FX2FW_OK)
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "loading the FPGA image %s failed: %s", path,
                   le == MARVIN_HW_FX2FW_ERR_STATUS ? marvin_hw_fx2fw_status_name(h->bu.fw.last_status)
                                                   : marvin_hw_fx2fw_strerror(le));
    uint8_t id[4] = { 0 };
    int rd = marvin_hw_bringup_reg_read(&h->bu, 0x00, id, 4) == 0;
    if (!rd && marvin_hw_fx2fw_line(&h->bu.fw, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) == MARVIN_HW_FX2FW_OK) {
        rd = marvin_hw_bringup_reg_read(&h->bu, 0x00, id, 4) == 0;
        marvin_hw_fx2fw_raise_pa3(&h->bu.fw);
    }
    char m[200];
    if (marvin_image_running_check(1, rd, id, e->design, m, sizeof(m)) != MARVIN_RUNNING_OK)
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "the FPGA image was loaded, but its identity check failed: %s%s",
                   m, "");
    h->image_loaded = 1;
    snprintf(h->image, sizeof(h->image), "%s (design %u, HDL revision %u, format %u, sha256 %.12s)", e->name, id[1],
             id[3], id[2], e->sha256);
    h->fp.magic = id[0];
    h->fp.design = id[1];
    h->fp.version = id[2];
    h->fp.revision = id[3];
    return MARVIN_USBTEST_RUN_OK;
}

static int open_unit(marvin_usbtest_run_t *h, char *why, size_t cap)
{
    const char *want = h->cfg.opts->device;
    marvin_device_info_t devs[16];
    char err[512] = "";
    /* the quiet list opens no unit; a serial has to be read from them */
    int n = want && !marvin_devsel_is_explicit_id(want) ? marvin_devsel_list(devs, 16) : marvin_devsel_list_quiet(devs, 16);
    int idx = -1;
    if (n > 16)
        n = 16;
    if (marvin_devsel_pick(devs, n, MARVIN_HW_OUT_DV, want, &idx, err, sizeof(err)) != 0)
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "%s%s", err, "");
    marvin_hw_status_t st = marvin_hw_lock_acquire(devs[idx].id, &h->lock);
    if (st != MARVIN_HW_OK) {
        h->lock = NULL;
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "the device %s is %s", devs[idx].id,
                   st == MARVIN_HW_ERR_BUSY ? "in use" : "not lockable");
    }
    if ((st = marvin_hw_open_by_id(&h->dev, devs[idx].id)) != MARVIN_HW_OK)
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "cannot open %s: %s", devs[idx].id, marvin_hw_strerror(st));
    h->dev_open = 1;
    h->dev.progress = h->cfg.progress;
    h->dev.progress_user = h->cfg.user;
    h->dev.cancel = h->cfg.stop;
    snprintf(h->unit, sizeof(h->unit), "%s", h->dev.model ? h->dev.model->name : devs[idx].name);
    if (stopped(h))
        return MARVIN_USBTEST_RUN_CANCELLED;
    marvin_hw_bringup_init(&h->bu, &h->dev, h->lock);
    st = marvin_hw_bringup_open(&h->bu);
    if (st == MARVIN_HW_ERR_CANCELLED || stopped(h))
        return MARVIN_USBTEST_RUN_CANCELLED;
    if (st != MARVIN_HW_OK)
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "%s%s%s", h->bu.msg[0] ? h->bu.msg : marvin_hw_strerror(st), "");
    marvin_hw_lock_update(h->lock, MARVIN_HW_LOCK_CAPTURING, h->dev.guid_hi, h->dev.guid_lo);
    snprintf(h->firmware, sizeof(h->firmware), "%u.%u, protocol %u.%u%s", h->bu.probe.fw_major, h->bu.probe.fw_minor,
             h->bu.probe.proto_major, h->bu.probe.proto_minor, h->bu.loaded_fw ? ", loaded now" : "");

    const marvin_usbtest_opts_t *o = h->cfg.opts;
    int has = marvin_hw_fx2fw_has_audio(&h->bu.fw);
    if (o->route == MARVIN_USBTEST_ROUTE_CPU && !has)
        return say(why, cap, MARVIN_USBTEST_RUN_USAGE, "--route cpu: the %s has only the direct audio route%s", h->unit,
                   "");
    h->direct = o->route == MARVIN_USBTEST_ROUTE_DIRECT || !has;
    h->audio = !o->no_audio;

    int rc = load_image(h, why, cap);
    if (rc != MARVIN_USBTEST_RUN_OK)
        return rc;
    if (stopped(h))
        return MARVIN_USBTEST_RUN_CANCELLED;

    marvin_hw_usbq_t q;
    marvin_hw_mode_usbq(MARVIN_HW_MODE_ACAP, marvin_hw_platform_build(), o->transfer_bytes, o->queue_ms, &q);
    h->transfer_bytes = q.transfer_bytes;
    h->transfers = h->direct ? q.transfers * 2 : q.transfers;
    h->audio_transfers = !h->direct && h->audio ? q.audio_transfers : 0;
    size_t qbytes = (size_t)q.transfers * q.transfer_bytes * 2;
    size_t rmin = qbytes * 2 < (8u << 20) ? (8u << 20) : qbytes * 2;
    h->ring_bytes = marvin_keepup_ring_bytes(0, rmin, 0);
    return MARVIN_USBTEST_RUN_OK;
}

int marvin_usbtest_run_open(marvin_usbtest_run_t **out, const marvin_usbtest_run_cfg_t *cfg, char *why, size_t cap)
{
    *out = NULL;
    if (why && cap)
        why[0] = 0;
    marvin_usbtest_run_t *h = calloc(1, sizeof(*h));
    marvin_usbtest_t *v = h ? malloc(sizeof(*v)) : NULL;
    if (!v) {
        free(h);
        return say(why, cap, MARVIN_USBTEST_RUN_DEVICE, "out of memory%s%s", "", "");
    }
    h->v = v;
    h->cfg = *cfg;
    pthread_mutex_init(&h->mu, NULL);
    int rc = MARVIN_USBTEST_RUN_OK;
    if (cfg->opts->save_bad && !(h->bad = marvin_fs_fopen(cfg->opts->save_bad, "wb")))
        rc = say(why, cap, MARVIN_USBTEST_RUN_USAGE, "cannot create %s%s", cfg->opts->save_bad, "");
    if (rc == MARVIN_USBTEST_RUN_OK)
        rc = open_unit(h, why, cap);
    if (rc != MARVIN_USBTEST_RUN_OK) {
        marvin_usbtest_run_close(h);
        return rc;
    }
    host_info(h);
    *out = h;
    return MARVIN_USBTEST_RUN_OK;
}

const marvin_usbtest_info_t *marvin_usbtest_run_info(const marvin_usbtest_run_t *h)
{
    return &h->info;
}

double marvin_usbtest_run_cover_ms(const marvin_usbtest_run_t *h, double wire_mbs)
{
    const marvin_usbtest_opts_t *o = h->cfg.opts;
    /* video: CPU route both endpoints, direct route twice the reads on EP 0x82 */
    uint64_t video = (uint64_t)h->transfers * h->transfer_bytes * (h->direct ? 1u : 2u);
    double audio = 0;
    if (h->audio)
        audio = marvin_usbtest_audio_reads_ms(h->direct, h->direct ? 128 : h->audio_transfers, o->audio_hz);
    return marvin_usbtest_cover_ms(video, wire_mbs, audio);
}

void marvin_usbtest_run_queue_text(const marvin_usbtest_run_t *h, char *buf, size_t cap)
{
    char audio[64] = "no audio";
    if (h->audio && h->direct)
        snprintf(audio, sizeof(audio), "audio on EP 0x86 (direct, 128 x 512 B)");
    else if (h->audio)
        snprintf(audio, sizeof(audio), "audio through the FX2 (EP 0x81, %u reads)", h->audio_transfers);
    snprintf(buf, cap, "%u x %u B reads %s; %s; host ring %zu MiB", h->transfers, h->transfer_bytes,
             h->direct ? "on EP 0x82" : "per endpoint", audio, h->ring_bytes >> 20);
}

/* ------------------------------------------------------------------ the two threads */

static void save_bad(marvin_usbtest_run_t *h, unsigned type, const uint8_t *data, size_t len)
{
    if (!h->bad || h->bad_n >= BAD_SAVE_MAX)
        return;
    uint8_t hd[8] = { (uint8_t)type, 0, 0, 0, (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), 0 };
    if (fwrite(hd, 1, sizeof(hd), h->bad) != sizeof(hd) || fwrite(data, 1, len, h->bad) != len)
        h->bad_error = 1;
    h->bad_n++;
}

static uint64_t bad_count(const marvin_usbtest_counts_t *c)
{
    return c->corrupt + c->malformed + c->duplicates;
}

static void on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len)
{
    marvin_usbtest_run_t *h = user;
    uint64_t before = bad_count(&h->v->stats.video);
    marvin_usbtest_on_record(h->v, stream, rtype, payload, len, h->feed_ms);
    if (!h->bad)
        return;
    /* a fault may be settled only by the next record: keep the one before too */
    if (bad_count(&h->v->stats.video) != before) {
        if (h->prev_len)
            save_bad(h, 1, h->prev, h->prev_len);
        save_bad(h, 1, payload, len);
    }
    h->prev_len = len < sizeof(h->prev) ? len : (unsigned)sizeof(h->prev);
    memcpy(h->prev, payload, h->prev_len);
}

static void audio_in(marvin_usbtest_run_t *h, const uint8_t *data, size_t len)
{
    uint64_t before = bad_count(&h->v->stats.audio);
    marvin_usbtest_on_audio(h->v, data, len, h->feed_ms);
    if (h->bad && bad_count(&h->v->stats.audio) != before)
        save_bad(h, 2, data, len);
}

/* one transfer's data (the worker, mu held) */
static void feed(marvin_usbtest_run_t *h, unsigned ep, const uint8_t *data, size_t len, uint64_t t_ms)
{
    if (h->frozen)
        return;
    h->feed_ms = t_ms;
    h->last_data_ms = t_ms;
    if (ep == MARVIN_HW_FPKT_EP_AUDIO) {
        audio_in(h, data, len);
        return;
    }
    if (h->bad)
        for (size_t at = 0; at + MARVIN_FPKT_SIZE <= len; at += MARVIN_FPKT_SIZE) {
            marvin_fpkt_header_t ph;
            if (!(h->direct && ep == 1 && marvin_ajoin_is_audio(data + at)) &&
                marvin_fpkt_parse_header(data + at, IMAGE_DESIGN, &ph) != MARVIN_FPKT_OK)
                save_bad(h, 3, data + at, MARVIN_FPKT_SIZE);
        }
    if (h->direct && ep == 1) {
        /* direct route: audio packets and video packets (none expected) on EP 0x86 */
        for (size_t at = 0; at + MARVIN_FPKT_SIZE <= len; at += MARVIN_FPKT_SIZE)
            if (marvin_ajoin_is_audio(data + at))
                audio_in(h, data + at, MARVIN_FPKT_SIZE);
            else
                marvin_fpkt_feed(h->f, ep, data + at, MARVIN_FPKT_SIZE, t_ms);
        if (len % MARVIN_FPKT_SIZE)
            marvin_fpkt_feed(h->f, ep, data + len - len % MARVIN_FPKT_SIZE, len % MARVIN_FPKT_SIZE, t_ms);
        return;
    }
    marvin_usbtest_meter_add(&h->meter, len, t_ms);
    marvin_fpkt_feed(h->f, ep, data, len, t_ms);
}

static void *worker_main(void *arg)
{
    marvin_usbtest_run_t *h = arg;
    uint8_t *tmp = NULL;
    size_t cap = 0;
    for (;;) {
        int last = h->producer_done;
        unsigned ep = 0;
        uint64_t t = 0;
        size_t n = marvin_usbring_take(h->ring, &tmp, &cap, &ep, &t, last ? 0 : 20);
        pthread_mutex_lock(&h->mu);
        if (n)
            feed(h, ep, tmp, n, t);
        else if (!h->frozen)
            marvin_fpkt_poll(h->f, mono_ms());
        pthread_mutex_unlock(&h->mu);
        if (!n && last)
            break;
    }
    free(tmp);
    return NULL;
}

/* the event loop's callback: the ring, nothing else */
static int on_data(void *user, unsigned ep, const uint8_t *data, size_t len)
{
    marvin_usbtest_run_t *h = user;
    marvin_usbring_put(h->ring, ep, data, len, mono_ms());
    return 0;
}

static void *reader_main(void *arg)
{
    marvin_usbtest_run_t *h = arg;
    h->reader_st = marvin_hw_fpkt_read_loop(&h->fp, &h->lc, on_data, h, &h->reader_stop, &h->ls);
    h->reader_done = 1;
    return NULL;
}

/* ------------------------------------------------------------------ one step */

/* registers 10-13, or -1 */
static int read_dropped(marvin_usbtest_run_t *h, uint32_t *v)
{
    uint8_t b[4];
    if (marvin_hw_bringup_reg_read(&h->bu, MARVIN_FPKT_REG_DROPPED, b, 4) != 0)
        return -1;
    *v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return 0;
}

static int read_counters(marvin_usbtest_run_t *h, uint32_t *cut, uint32_t *records, uint32_t *samples)
{
    uint8_t b[12];
    if (marvin_hw_bringup_reg_read(&h->bu, REG_CUT, b, sizeof(b)) != 0)
        return -1;
    marvin_usbtest_unit_counters(b, cut, records, samples);
    return 0;
}

static int read_peaks(marvin_usbtest_run_t *h, marvin_usbtest_unit_t *u)
{
    uint8_t b[4];
    if (marvin_hw_bringup_reg_read(&h->bu, REG_PEAKS, b, sizeof(b)) != 0)
        return -1;
    marvin_usbtest_unit_peaks(u, b);
    return 0;
}

static void ring_status(marvin_usbtest_run_t *h, marvin_usbtest_unit_t *u, const marvin_hw_fx2fw_audio_t *a)
{
    (void)h;
    u->have_ring = 1;
    u->ring_size = FX2FW_AUDIO_RING;
    if (a->max > u->ring_max)
        u->ring_max = a->max;
}

/* The 1 Hz poll: AUDIO STATUS, 0c-13, 18-1b, 30-33 and 34-3f. 0, or -1 when a request failed. */
static int poll_unit(marvin_usbtest_run_t *h, marvin_usbtest_unit_t *u)
{
    int bad = 0;
    if (h->audio_on) {
        marvin_hw_fx2fw_audio_t a;
        if (marvin_hw_fx2fw_audio(&h->bu.fw, FX2FW_AUDIO_STATUS, &a) == MARVIN_HW_FX2FW_OK)
            ring_status(h, u, &a);
        else
            bad = -1;
    }
    uint8_t c[8], e6[4], r[12];
    if (marvin_hw_bringup_reg_read(&h->bu, MARVIN_FPKT_REG_PACKETS, c, sizeof(c)) != 0 ||
        marvin_hw_bringup_reg_read(&h->bu, 0x18, e6, sizeof(e6)) != 0 || read_peaks(h, u) != 0 ||
        marvin_hw_bringup_reg_read(&h->bu, REG_CUT, r, sizeof(r)) != 0)
        return -1;
    marvin_logf(MARVIN_LOG_DEBUG, "usbtest: unit packets %u (EP6 %u), dropped %u, cut %u, records %u\n",
                c[0] | c[1] << 8 | (unsigned)c[2] << 16, e6[0] | e6[1] << 8 | (unsigned)e6[2] << 16,
                c[4] | c[5] << 8 | (unsigned)c[6] << 16, r[0] | r[1] << 8 | (unsigned)r[2] << 16,
                r[4] | r[5] << 8 | (unsigned)r[6] << 16);
    return bad;
}

static uint64_t video_bytes(marvin_usbtest_run_t *h)
{
    pthread_mutex_lock(&h->mu);
    uint64_t b = h->meter.total;
    pthread_mutex_unlock(&h->mu);
    return b;
}

static void show(marvin_usbtest_run_t *h, const marvin_usbtest_unit_t *u, marvin_usbtest_live_t *l)
{
    if (!h->cfg.live)
        return;
    pthread_mutex_lock(&h->mu);
    const marvin_usbtest_stats_t *s = &h->v->stats;
    l->avg_mbs = marvin_usbtest_meter_avg(&h->meter);
    l->video_missing = s->video.missing;
    l->video_cut = s->video.cut;
    l->video_corrupt = s->video.corrupt;
    l->audio_missing = s->audio.missing;
    l->audio_corrupt = s->audio.corrupt;
    const marvin_fpkt_stats_t *fs = marvin_fpkt_stats(h->f);
    l->packets_lost = fs->stream[MARVIN_FPKT_ST_VIDEO].lost;
    l->crc_errors = fs->crc_errors[0] + fs->crc_errors[1];
    pthread_mutex_unlock(&h->mu);
    l->fifo_high_water = u->fifo_high_water;
    l->audio_ring_pct = u->have_ring && u->ring_size ? (int)(u->ring_max * 100u / u->ring_size) : -1;
    h->cfg.live(h->cfg.user, l);
}

static int any_fault(marvin_usbtest_run_t *h)
{
    pthread_mutex_lock(&h->mu);
    const marvin_fpkt_stats_t *fs = marvin_fpkt_stats(h->f);
    int bad = h->v->stats.nfaults || fs->crc_errors[0] || fs->crc_errors[1] || fs->bad_headers ||
              fs->stream[MARVIN_FPKT_ST_VIDEO].lost || fs->stream[MARVIN_FPKT_ST_VIDEO].framing_errors;
    pthread_mutex_unlock(&h->mu);
    marvin_usbring_stats_t rs;
    marvin_usbring_stats(h->ring, &rs);
    return bad || rs.overflows;
}

/* everything before the generator: 0, or -1 with r's error text */
static int step_start(marvin_usbtest_run_t *h, const marvin_usbtest_plan_t *p, marvin_usbtest_result_t *r,
                      marvin_usbtest_unit_t *u)
{
    if (set_alt(h, MARVIN_HW_ALT_SETTING_CAPTURE) != 0 ||
        marvin_hw_fx2fw_line(&h->bu.fw, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) != MARVIN_HW_FX2FW_OK) {
        marvin_usbtest_usb_error(r, "SET_INTERFACE 3 / PA3 low failed");
        return -1;
    }
    marvin_usbtest_gen_cfg_t gen = p->gen;
    gen.audio = h->audio;
    uint8_t regs[MARVIN_USBTEST_REGS];
    marvin_usbtest_regs(&gen, regs);
    if (reg_wr(h, MARVIN_FPKT_REG_CTRL, 0) != 0 || marvin_hw_bringup_reg_write(&h->bu, REG_GEN, regs, sizeof(regs)) != 0 ||
        reg_wr(h, MARVIN_FPKT_REG_FX2, h->direct ? MARVIN_FPKT_FX2_EP2_ONLY : 0) != 0) {
        marvin_usbtest_usb_error(r, "the image's registers could not be written");
        return -1;
    }
    /* the drop counter's value at the start (since configuration); the peaks cleared */
    marvin_usbtest_unit_t clear;
    memset(&clear, 0, sizeof(clear));
    if (read_peaks(h, &clear) != 0 || read_dropped(h, &u->dropped_start) != 0) {
        marvin_usbtest_usb_error(r, "the image's registers could not be read");
        return -1;
    }
    u->have_start = 1;

    marvin_usbtest_init(h->v, gen.pattern, gen.data_len);
    marvin_usbtest_expect(h->v, gen.burst, h->audio ? gen.audio_period : 0);
    h->frozen = 0;
    marvin_usbtest_meter_reset(&h->meter);
    h->last_data_ms = 0;
    h->prev_len = 0;
    marvin_fpkt_config_t pc;
    memset(&pc, 0, sizeof(pc));
    pc.expect_design = IMAGE_DESIGN;
    pc.endpoints = h->direct ? 1 : 2;
    pc.on_record = on_record;
    pc.user = h;
    pc.timeout_ms = marvin_usbtest_packet_timeout_ms(h->cfg.opts->stall_ms);
    h->f = marvin_fpkt_new(&pc);
    h->ring = marvin_usbring_new(h->ring_bytes, 0);
    if (!h->f || !h->ring) {
        marvin_usbtest_usb_error(r, "out of memory");
        return -1;
    }
    if (h->direct)
        marvin_fpkt_one_endpoint(h->f);

    if (!h->direct && h->audio) {
        /* after SET_INTERFACE 3, before 04 b0; its packets need the reads below */
        h->audio_on = 1;    /* before the call: only its reply may be lost */
        if (marvin_hw_fx2fw_audio(&h->bu.fw, FX2FW_AUDIO_ON, NULL) != MARVIN_HW_FX2FW_OK) {
            marvin_usbtest_usb_error(r, "the FX2 firmware did not take AUDIO on");
            return -1;
        }
    }

    memset(&h->lc, 0, sizeof(h->lc));
    memset(&h->ls, 0, sizeof(h->ls));
    h->lc.transfers = h->transfers;
    h->lc.transfer_bytes = h->transfer_bytes;
    if (h->direct) {
        h->lc.ep6_transfers = 128;
        h->lc.ep6_transfer_bytes = 512;
    }
    h->lc.audio_transfers = h->audio_transfers;
    h->lc.stall_ms = h->cfg.opts->stall_ms;
    h->lc.stall_every_ms = h->cfg.opts->stall_every_ms;
    h->fp.dev = &h->dev;
    h->reader_stop = h->reader_done = h->producer_done = 0;
    h->reader_st = MARVIN_HW_OK;
    h->worker_on = marvin_thread_create_masked(&h->worker, worker_main, h) == 0;
    h->reader_on = h->worker_on && marvin_thread_create_masked(&h->reader, reader_main, h) == 0;
    if (!h->reader_on) {
        marvin_usbtest_usb_error(r, "cannot start a thread");
        return -1;
    }
    sleep_ms_(100);     /* the reads queued before the first packets come */
    if (reg_wr(h, MARVIN_FPKT_REG_CTRL, 0) != 0 || marvin_hw_fx2fw_fifo_reset(&h->bu.fw) != MARVIN_HW_FX2FW_OK ||
        h->reader_done) {
        marvin_usbtest_usb_error(r, "the streams could not be prepared");
        return -1;
    }
    return 0;
}

/* What a step's judged window gave: the transport's counts and the ring's at the freeze. */
typedef struct {
    int judged;
    marvin_fpkt_stats_t fs;
    marvin_usbring_stats_t rs;
    uint64_t mark_ms;       /* when the counters were read */
    double slack_ms;        /* half of the read's own time */
    uint32_t cut_max;       /* the CUT counter, read again after the mark */
} window_t;

/* The end of the window, with the generator running. The mark: the drop counter (first, so that the drops
 * are no more than what is missing), then records, samples and CUT in one read; the worker waits
 * meanwhile, so nothing newer than the mark is processed before it is set. Then on until the verifier has
 * passed it, and freeze. -1: no mark. */
static int step_window(marvin_usbtest_run_t *h, marvin_usbtest_result_t *r, marvin_usbtest_unit_t *u, window_t *w)
{
    pthread_mutex_lock(&h->mu);
    int ok = read_dropped(h, &u->dropped_end) == 0;
    uint64_t before = mono_ms();
    ok = ok && read_counters(h, &u->cut, &u->records, &u->samples) == 0;
    w->mark_ms = before + (mono_ms() - before) / 2;
    w->slack_ms = (double)(mono_ms() - before) / 2;
    uint32_t r2, s2;
    ok = ok && read_counters(h, &w->cut_max, &r2, &s2) == 0;
    uint32_t samples = h->audio ? u->samples : 0;
    if (ok)
        marvin_usbtest_set_mark(h->v, u->records, samples);
    pthread_mutex_unlock(&h->mu);
    if (!ok) {
        marvin_usbtest_usb_error(r, "the unit's counters could not be read");
        return -1;
    }
    u->have_end = 1;
    uint64_t t0 = mono_ms();
    for (;;) {
        pthread_mutex_lock(&h->mu);
        int passed = marvin_usbtest_passed(h->v, h->audio);
        uint64_t last = h->last_data_ms > t0 ? h->last_data_ms : t0;
        uint64_t now = mono_ms();
        if (marvin_usbring_used(h->ring))
            last = now;     /* not quiet: the worker is behind */
        int d = h->reader_done ? MARVIN_USBTEST_DRAIN_TIMEOUT
                               : marvin_usbtest_drain(passed, now > last ? now - last : 0, now - t0,
                                                      h->cfg.opts->stall_ms);
        if (d != MARVIN_USBTEST_DRAIN_WAIT) {
            /* what is not here now is lost; packets marvin_fpkt still holds for reordering are none */
            h->frozen = 1;
            marvin_usbtest_finish(h->v, u->records, samples, now);
            w->fs = *marvin_fpkt_stats(h->f);
            marvin_usbring_stats(h->ring, &w->rs);
            pthread_mutex_unlock(&h->mu);
            if (d != MARVIN_USBTEST_DRAIN_DONE)
                marvin_logf(MARVIN_LOG_DEBUG, "usbtest: the data did not all arrive (%s)\n",
                            d == MARVIN_USBTEST_DRAIN_QUIET ? "quiet" : "given up");
            break;
        }
        pthread_mutex_unlock(&h->mu);
        sleep_ms_(10);
    }
    w->judged = !h->reader_done;
    return w->judged ? 0 : -1;
}

/* The generator off (04 b1). It ends at a record and a multiple of 120 samples (at 1000 samples/s that
 * takes up to 0.12 s): wait until the counts stand, then the unit's last peaks. */
static void step_generator_off(marvin_usbtest_run_t *h, marvin_usbtest_result_t *r, marvin_usbtest_unit_t *u)
{
    if (reg_wr(h, MARVIN_FPKT_REG_CTRL, MARVIN_FPKT_CTRL_STREAMS) != 0) {
        marvin_usbtest_usb_error(r, "the generator could not be stopped");
        return;
    }
    uint32_t cut, records = 0, samples = 0, r2, s2;
    int stable = 0;
    sleep_ms_(5);
    if (read_counters(h, &cut, &records, &samples) == 0) {
        for (uint64_t since = mono_ms(); !stable && mono_ms() - since < 500;) {
            sleep_ms_(5);
            if (read_counters(h, &cut, &r2, &s2) != 0)
                break;
            stable = r2 == records && s2 == samples && s2 % 120u == 0;
            records = r2;
            samples = s2;
        }
    }
    if (!stable)
        marvin_usbtest_usb_error(r, "the generator did not stop");
    if (read_peaks(h, u) != 0)
        marvin_usbtest_usb_error(r, "the unit's counters could not be read");
}

/* The stop, also after an error: AUDIO off FIRST (a stream that stops while the FX2 reads a packet leaves
 * garbage behind a good header), then 04 b0 = 0, then the reads, then alt 0. */
static void step_stop(marvin_usbtest_run_t *h, marvin_usbtest_result_t *r, marvin_usbtest_unit_t *u)
{
    if (h->audio_on) {
        marvin_hw_fx2fw_audio_t a;
        if (marvin_hw_fx2fw_audio(&h->bu.fw, FX2FW_AUDIO_OFF, &a) == MARVIN_HW_FX2FW_OK)
            ring_status(h, u, &a);
        else
            marvin_usbtest_usb_error(r, "AUDIO off: no answer");
        h->audio_on = 0;
    }
    if (reg_wr(h, MARVIN_FPKT_REG_CTRL, 0) != 0)
        marvin_usbtest_usb_error(r, "register 04 could not be written");
    if (h->reader_on) {
        sleep_ms_(30);
        h->reader_stop = 1;
        pthread_join(h->reader, NULL);  /* returns within ~2 s even with stuck transfers */
        h->reader_on = 0;
    }
    if (h->worker_on) {
        h->producer_done = 1;
        marvin_usbring_wake(h->ring);
        pthread_join(h->worker, NULL);
        h->worker_on = 0;
    }
    if (set_alt(h, MARVIN_HW_ALT_SETTING_IDLE) != 0)
        marvin_usbtest_usb_error(r, "SET_INTERFACE 0 failed");
}

int marvin_usbtest_run_step(marvin_usbtest_run_t *h, const marvin_usbtest_plan_t *p, marvin_usbtest_result_t *r)
{
    const marvin_usbtest_opts_t *o = h->cfg.opts;
    marvin_usbtest_result_init(r);
    r->wire_mbs = p->wire_mbs;
    r->data_len = p->gen.data_len;
    r->pattern = p->gen.pattern;
    r->burst = p->gen.burst;
    r->audio_period = h->audio ? p->gen.audio_period : 0;
    r->stall_ms = o->stall_ms;
    r->stall_every_ms = o->stall_ms ? o->stall_every_ms : 0;
    r->i2c_load = o->i2c_load;
    r->cpu_route = !h->direct;
    r->fifo_bytes = MARVIN_USBTEST_FIFO_BYTES;
    time_t wall = time(NULL);
    struct tm tm;
#if defined(_WIN32)
    localtime_s(&tm, &wall);
#else
    localtime_r(&wall, &tm);
#endif
    strftime(r->start_wall, sizeof(r->start_wall), "%H:%M:%S", &tm);
    r->start_ms = mono_ms();

    marvin_usbtest_unit_t u;
    memset(&u, 0, sizeof(u));
    memset(&h->ls, 0, sizeof(h->ls));       /* a step that fails early must not show the last one's */
    h->reader_st = MARVIN_HW_OK;
    int result = MARVIN_USBTEST_RUN_OK;
    static window_t w;
    memset(&w, 0, sizeof(w));
    uint64_t made_from = 0;
    double made_slack = 0;
    if (step_start(h, p, r, &u) != 0) {
        result = MARVIN_USBTEST_RUN_DEVICE;
    } else if (!stopped(h)) {
        uint64_t before = mono_ms();
        if (reg_wr(h, MARVIN_FPKT_REG_CTRL, CTRL_ON) != 0) {
            marvin_usbtest_usb_error(r, "the generator could not be started");
            result = MARVIN_USBTEST_RUN_DEVICE;
        }
        made_from = before + (mono_ms() - before) / 2;
        made_slack = (double)(mono_ms() - before) / 2;
        uint64_t t0 = mono_ms(), next = t0 + 1000, last = t0, last_bytes = 0;
        r->start_ms = t0;
        unsigned failures = 0;
        uint64_t now = t0;
        while (result == MARVIN_USBTEST_RUN_OK && !stopped(h) && now - t0 < p->duration_ms) {
            if (h->reader_done) {
                result = MARVIN_USBTEST_RUN_DEVICE;
                break;
            }
            if (o->i2c_load) {
                uint8_t id[4];
                if (marvin_hw_bringup_reg_read(&h->bu, 0x00, id, 4) != 0) {
                    marvin_usbtest_usb_error(r, "a register read failed");
                    if (++failures >= 3)
                        result = MARVIN_USBTEST_RUN_DEVICE;
                }
            } else {
                sleep_ms_(p->duration_ms - (now - t0) < 50 ? (unsigned)(p->duration_ms - (now - t0)) : 50);
            }
            now = mono_ms();
            if (now >= next) {
                next += 1000;
                if (next <= now)
                    next = now + 1000;
                if (poll_unit(h, &u) != 0) {
                    marvin_usbtest_usb_error(r, "a poll of the unit failed");
                    if (++failures >= 3)
                        result = MARVIN_USBTEST_RUN_DEVICE;
                } else {
                    failures = 0;
                }
                uint64_t b = video_bytes(h);
                marvin_usbtest_live_t l;
                memset(&l, 0, sizeof(l));
                l.elapsed_ms = (unsigned)(now - t0);
                l.duration_ms = p->duration_ms;
                l.last_mbs = now > last ? (double)(b - last_bytes) / (double)(now - last) / 1000.0 : 0;
                last = now;
                last_bytes = b;
                show(h, &u, &l);
            }
            if (o->stop_on_error && any_fault(h)) {
                result = MARVIN_USBTEST_RUN_ENDED;
                break;
            }
        }
        r->duration_ms = (unsigned)(mono_ms() - t0);
        /* a full window, Ctrl-C and --stop-on-error all end the same way */
        if (result != MARVIN_USBTEST_RUN_DEVICE && (h->reader_done || step_window(h, r, &u, &w) != 0))
            result = MARVIN_USBTEST_RUN_DEVICE;
        if (!h->reader_done)
            step_generator_off(h, r, &u);
    }
    step_stop(h, r, &u);

    if (h->ls.no_device || (h->reader_st != MARVIN_HW_OK)) {
        marvin_usbtest_usb_error(r, h->ls.no_device ? "the unit is gone (unplugged or powered off)"
                                                 : "a USB read failed");
        result = MARVIN_USBTEST_RUN_DEVICE;
    }
    r->incomplete = !w.judged || result == MARVIN_USBTEST_RUN_DEVICE;
    if (h->f && h->ring) {
        if (!w.judged) {    /* what arrived, as it is */
            w.fs = *marvin_fpkt_stats(h->f);
            marvin_usbring_stats(h->ring, &w.rs);
        }
        marvin_usbtest_account(r, &h->v->stats, &w.fs, &u);
        if (w.judged) {
            marvin_usbtest_gen_cfg_t gen = p->gen;
            gen.audio = h->audio;
            marvin_usbtest_made_t m = { &gen, (double)(w.mark_ms - made_from), made_slack + w.slack_ms, u.cut,
                                     u.records, u.samples, w.cut_max, &h->v->stats, h->v->past_mark };
            marvin_usbtest_made(&m, r->not_made, sizeof(r->not_made));
        }
        r->avg_mbs = marvin_usbtest_meter_avg(&h->meter);
        r->peak_1s_mbs = marvin_usbtest_meter_peak_1s(&h->meter);
        r->peak_100ms_mbs = marvin_usbtest_meter_peak_100ms(&h->meter);
        r->host_ring_pct = (int)(w.rs.max_used * 100u / h->ring_bytes);
        r->host_dropped = w.rs.overflows;
    }
    const marvin_hw_fpkt_loop_stats_t *s = &h->ls;
    r->read_gap_ms = s->max_gap_ms[0] > s->max_gap_ms[1] ? s->max_gap_ms[0] : s->max_gap_ms[1];
    for (unsigned e = 0; e < MARVIN_HW_FPKT_EPS; e++)
        if (s->max_queue_empty_ms[e] > r->queue_empty_ms)
            r->queue_empty_ms = s->max_queue_empty_ms[e];
    r->event_gap_ms = s->max_events_gap_ms;
    r->ep_bytes[0] = s->bytes[0];
    r->ep_bytes[1] = s->bytes[1];
    if (s->boost[0]) {
        snprintf(h->boost, sizeof(h->boost), "%s", s->boost);
        h->info.thread_boost = h->boost;
    }
    char th[700];
    marvin_logf(MARVIN_LOG_DEBUG, "usbtest: %s\n", marvin_hw_fpkt_loop_summary(s, th, sizeof(th)));
    marvin_fpkt_free(h->f);
    h->f = NULL;
    marvin_usbring_free(h->ring);
    h->ring = NULL;
    return result;
}

int marvin_usbtest_run_save_check(marvin_usbtest_run_t *h)
{
    if (h->bad && (fflush(h->bad) != 0 || ferror(h->bad)))
        h->bad_error = 1;
    return h->bad_error ? -1 : 0;
}

void marvin_usbtest_run_close(marvin_usbtest_run_t *h)
{
    if (!h)
        return;
    if (h->dev_open) {
        if (h->bu.open) {
            if (h->image_loaded && h->dev.handle) {
                set_alt(h, MARVIN_HW_ALT_SETTING_IDLE);
                reg_wr(h, MARVIN_FPKT_REG_CTRL, 0);  /* may fail with PA3 high: it is off then anyway */
            }
            marvin_hw_bringup_quiesce(&h->bu);
        }
        marvin_hw_close(&h->dev);
    }
    if (h->lock)
        marvin_hw_lock_release(h->lock);
    if (h->bad)
        fclose(h->bad);
    pthread_mutex_destroy(&h->mu);
    free(h->v);
    free(h);
}
