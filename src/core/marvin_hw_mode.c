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

#include "marvin_hw_mode.h"
#include "marvin_fs.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Which image each mode takes. The same image on every model (one FPGA pinout on all boards:
 * docs/board-schematic.md#7-model-differences); a model that ever needs another
 * image gets a model column here. Direct LLC (acap / araw) until the VCR comparison decides
 * between them and the _pll builds (docs/reference/fpga-acap.md#llc-clock-direct-or-pll1). */
/* aplay needs the ADV717x encoder (analog_out: 700, 710 and the MovieBox Deluxe, which ran aplay on
 * hardware in round 9; the 500/510 have none): owner 2026-12-19. Phones (Android): analog capture is
 * acap only, araw (raw samples + the software Y/C decoder) is not offered (owner 2026-12-19: Android
 * has no UI to switch, and the decoder's speed on a phone is not measured). */
static const marvin_hw_mode_row_t rows[] = {
    /* mode                name     image    analog_out reserved fw1394 phone alt */
    { MARVIN_HW_MODE_DV,   "dv",    "dv",    0,         0,       1,     1,    3 },
    { MARVIN_HW_MODE_DVOUT, "dvout", "dvout", 0,        0,       1,     1,    2 },   /* phase 3: DV playout (marvin_dvplay_*) */
    { MARVIN_HW_MODE_ACAP, "acap",  "acap",  0,         0,       0,     1,    3 },
    { MARVIN_HW_MODE_ARAW, "araw",  "araw",  0,         0,       0,     0,    3 },
    { MARVIN_HW_MODE_APLAY, "aplay", "aplay", 1,        0,       0,     1,    2 },
};

marvin_hw_platform_t marvin_hw_platform_build(void)
{
#if defined(__ANDROID__) || defined(MARVIN_FORCE_PHONE)
    return MARVIN_HW_PLATFORM_PHONE;
#else
    return MARVIN_HW_PLATFORM_DESKTOP;
#endif
}

const marvin_hw_mode_row_t *marvin_hw_mode_row(marvin_hw_mode_t mode)
{
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
        if (rows[i].mode == mode)
            return &rows[i];
    return NULL;
}

const char *marvin_hw_mode_name(marvin_hw_mode_t mode)
{
    const marvin_hw_mode_row_t *r = marvin_hw_mode_row(mode);
    return r ? r->name : "none";
}

/* The USB queue per mode (docs/reference/core-runtime.md#usb-stream-queue-policy). Rates: DV 25 Mbit/s with framing ~3.7 MB/s
 * (HDV less); acap coded ~9 MB/s (VHS 2.45x; uncoded, or pure noise, 20-24 MB/s, so ~40 % of the time then); araw coded ~11 MB/s (docs/reference/analog-engine.md;
 * uncoded 28 MB/s, so a noisy picture gets ~40 % of the time); dvout OUT the DV rate, aplay OUT ~21 MB/s.
 * Sizes: DV 4 KiB: the dv image pads a packet after 1 ms (never a short data packet: fixed 512-byte
 * packets with a CRC) and, once the streams have been idle for 0.55-1.1 ms more, ends the host's transfer
 * with a zero-length packet on each endpoint that got data (docs/reference/fpga-dv.md#zero-length-packet-after-idle), so an AV/C event
 * record reaches the host within ~2.1 ms of its commit even while no DV flows (deck commands before PLAY;
 * FCP write responses are due within ~100 ms). 512 B (one read per packet) stays the fallback setting
 * ([USB] dv_transfer_bytes = 512; the round-13 A/B compares 512 / 4 KiB / 16 KiB).
 * The FX2 sends that zero-length packet only with EPxFIFOCFG.ZEROLENIN = 1 in alt 3; our firmware up to
 * 0.5 writes 0x48 (bit 2 clear), so PKTEND is ignored there, and a read larger than 512 B then LOSES
 * data at idle (marvin_fpkt gives up the unfinished packets after 1 s), not only latency (review S2). So
 * the 4 KiB here is only what the table asks for: marvin_hw_mode_usbq_fw clamps DV reads to 512 B
 * (same queued time) unless the running firmware advertises FX2FW_FEAT_ZEROLENIN in its PROBE reply
 * (docs/reference/fx2-firmware.md#i2c-speed PENDING 2; a runtime check, no compile-time switch).
 * acap 8 KiB (docs/reference/analog.md:
 * no losses at 8 / 4 KiB on the Intel xHCI host that lost data at 64 KiB). OUT: the images' chunk (32 x
 * 512 = 16 KiB, register 23 / IT 61 default), alternated between EP 0x02 and EP 0x06. */
typedef struct {
    marvin_hw_mode_t mode;
    unsigned transfer_bytes, queued_ms, rate_kBps;
    int out;
} usbq_row_t;

static const usbq_row_t usbq_rows[] = {
    { MARVIN_HW_MODE_DV,   4096,  500, 3700,  0 },   /* 512 B without ZEROLENIN: marvin_hw_mode_usbq_fw */
    { MARVIN_HW_MODE_DVOUT, 16384, 500, 3700, 1 },   /* as dv; marvin_dvout tells its deck about the delay */
    { MARVIN_HW_MODE_ACAP, 8192,  500, 9000,  0 },
    { MARVIN_HW_MODE_ARAW, 8192,  400, 11000, 0 },
    { MARVIN_HW_MODE_APLAY, 16384, 250, 21600, 1 },
};

int marvin_hw_mode_usbq(marvin_hw_mode_t mode, marvin_hw_platform_t platform, unsigned transfer_bytes,
                        unsigned queued_ms, marvin_hw_usbq_t *out)
{
    const usbq_row_t *r = NULL;
    for (size_t i = 0; i < sizeof(usbq_rows) / sizeof(usbq_rows[0]); i++)
        if (usbq_rows[i].mode == mode)
            r = &usbq_rows[i];
    if (!r || !out)
        return -1;
    memset(out, 0, sizeof(*out));
    unsigned bytes = transfer_bytes ? transfer_bytes : r->transfer_bytes;
    bytes = (bytes + 511u) / 512u * 512u;
    if (bytes > 65536u)
        bytes = 65536u;
    unsigned ms = queued_ms ? queued_ms : r->queued_ms;
    if (ms < 10)
        ms = 10;
    if (ms > 5000)
        ms = 5000;
    out->transfer_bytes = bytes;
    out->endpoints = 2;
    out->target_ms = ms;
    out->rate_kBps = r->rate_kBps;
    out->out = r->out;
    out->audio_transfers = mode == MARVIN_HW_MODE_ACAP || mode == MARVIN_HW_MODE_ARAW ? 640 : 0;
    /* per endpoint: rate (kB/s = bytes/ms) x ms / 2 */
    uint64_t per_ep = (uint64_t)r->rate_kBps * ms / out->endpoints;
    uint64_t n = (per_ep + bytes - 1) / bytes;
    if (n < 4)
        n = 4;
    uint64_t cap_total = platform == MARVIN_HW_PLATFORM_PHONE ? (8u << 20) : (64u << 20);
    const char *cap_why = platform == MARVIN_HW_PLATFORM_PHONE ? "8 MB in all on phones (Android usbfs memory limit)"
                                                              : "64 MB in all";
#if defined(__linux__)
    /* desktop Linux has the same usbfs budget as a phone: usbfs_memory_mb, 16 MB for all usbfs users
     * of the system by default; 14 MB leaves room for the
     * other endpoints and processes */
    if (platform == MARVIN_HW_PLATFORM_DESKTOP) {
        cap_total = 14u << 20;
        cap_why = "14 MB in all on Linux (usbfs_memory_mb, default 16 MB for the system)";
    }
#endif
    if (n > 8192) {
        n = 8192;
        out->capped = "at most 8192 transfers per endpoint";
    }
    if (n * bytes * out->endpoints > cap_total) {
        n = cap_total / ((uint64_t)bytes * out->endpoints);
        out->capped = cap_why;
    }
    out->transfers = (unsigned)n;
    out->queued_ms = (unsigned)(n * bytes * out->endpoints / r->rate_kBps);
    return 0;
}

int marvin_hw_mode_usbq_pick(marvin_hw_mode_t mode, marvin_hw_platform_t platform, unsigned transfers,
                             unsigned transfer_bytes, marvin_hw_usbq_t *out)
{
    if (marvin_hw_mode_usbq(mode, platform, transfer_bytes, 0, out) != 0)
        return -1;
    if (transfers) {
        out->transfers = transfers > 8192 ? 8192 : transfers;
        out->queued_ms = (unsigned)((uint64_t)out->transfers * out->transfer_bytes * out->endpoints / out->rate_kBps);
        out->capped = NULL;
    }
    return 0;
}

int marvin_hw_mode_usbq_fw(marvin_hw_mode_t mode, int fw_zerolenin, unsigned *transfer_bytes, unsigned *transfers)
{
    if (mode != MARVIN_HW_MODE_DV || fw_zerolenin || !transfer_bytes || *transfer_bytes <= 512)
        return 0;
    if (transfers) {
        /* the same bytes queued per endpoint (same queued time), within the per-endpoint cap */
        uint64_t n = ((uint64_t)*transfers * *transfer_bytes + 511u) / 512u;
        *transfers = (unsigned)(n > 8192 ? 8192 : n < 4 ? 4 : n);
    }
    *transfer_bytes = 512;
    return 1;
}

static void say(char *why, size_t cap, const char *fmt, const char *a, const char *b)
{
    if (why && cap)
        snprintf(why, cap, fmt, a, b);
}

const marvin_image_entry_t *marvin_hw_mode_image(const marvin_hw_model_t *model, marvin_hw_mode_t mode, char *why,
                                                 size_t cap)
{
    return marvin_hw_mode_image_on(model, mode, marvin_hw_platform_build(), why, cap);
}

const marvin_image_entry_t *marvin_hw_mode_image_on(const marvin_hw_model_t *model, marvin_hw_mode_t mode,
                                                    marvin_hw_platform_t platform, char *why, size_t cap)
{
    if (why && cap)
        why[0] = 0;
    const marvin_hw_mode_row_t *r = marvin_hw_mode_row(mode);
    if (!r) {
        say(why, cap, "no such mode%s%s", "", "");
        return NULL;
    }
    if (model && r->needs_analog_out && !model->analog_out) {
        say(why, cap, "the %s has no analog outputs (%s mode)", model->name, r->name);
        return NULL;
    }
    if (platform == MARVIN_HW_PLATFORM_PHONE && !r->phone) {
        say(why, cap, "the %s mode is not offered on phones (analog capture uses %s there)", r->name,
            marvin_hw_mode_row(MARVIN_HW_MODE_ACAP)->name);
        return NULL;
    }
    if (r->reserved) {
        say(why, cap, "the %s mode is not in this version of MarvinCapture yet (image %s)", r->name, r->image);
        return NULL;
    }
    const marvin_image_entry_t *e = marvin_image_find(MARVIN_IMAGE_FPGA, r->image);
    if (!e) {
        say(why, cap, "this build of MarvinCapture has no %s image (not in its image manifest; %s mode)", r->image,
            r->name);
        return NULL;
    }
    return e;
}

int marvin_hw_mode_available(const marvin_hw_model_t *model, marvin_hw_mode_t mode)
{
    return marvin_hw_mode_image(model, mode, NULL, 0) != NULL;
}

static int exists(const char *path)
{
    FILE *f = marvin_fs_fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

int marvin_hw_mode_find_file(const marvin_image_entry_t *e, const char *const *dirs, unsigned ndirs,
                             const char *source_dir, char *out, size_t cap)
{
    if (!e || !e->file || !out || cap < 2)
        return -1;
    const char *base = strrchr(e->file, '/');
    base = base ? base + 1 : e->file;
    for (unsigned i = 0; i < ndirs; i++) {
        if (!dirs[i] || !dirs[i][0])
            continue;
        size_t dl = strlen(dirs[i]);
        int sep = dirs[i][dl - 1] == '/' || dirs[i][dl - 1] == '\\';
        if ((size_t)snprintf(out, cap, "%s%s%s", dirs[i], sep ? "" : "/", base) < cap && exists(out))
            return 0;
    }
    if (source_dir && source_dir[0] && (size_t)snprintf(out, cap, "%s/%s", source_dir, e->file) < cap &&
        exists(out))
        return 0;
    out[0] = 0;
    return -1;
}
