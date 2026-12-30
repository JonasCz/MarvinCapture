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

/*
 * Hardware modes and the one place that answers "which FPGA image does this mode take on this
 * model" (docs/reference/core-runtime.md). A data table: a new image (or a model that needs a
 * different one) is a row, nothing else. The image is named by its manifest name
 * (src/core/marvin_images_manifest.c); its clock / reset policy (IFCLK, PRST#) comes from the
 * manifest entry, not from here. The image file is looked for by its file name in the image
 * directories the caller gives (firmware/ next to the core library, marvin_set_firmware_dir()), and
 * in a development build in the source tree at the manifest path.
 */

#ifndef MARVIN_HW_MODE_H
#define MARVIN_HW_MODE_H

#include "marvin_images.h"
#include "marvin_hw_model.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MARVIN_HW_MODE_NONE = 0,
    MARVIN_HW_MODE_DV,      /* DV / HDV capture over FireWire (dv image) */
    MARVIN_HW_MODE_DVOUT,   /* DV / HDV playout + virtual deck (phase 3, dvout image; marvin_dvplay_*) */
    MARVIN_HW_MODE_ACAP,    /* analog capture, BT.656 + per-line audio (acap image) */
    MARVIN_HW_MODE_ARAW,    /* analog capture, raw samples + lossless coder (araw image) */
    MARVIN_HW_MODE_APLAY,   /* analog playout (aplay image): models with analog out only */
    MARVIN_HW_MODE_COUNT
} marvin_hw_mode_t;

/* The kind of host the core runs on: a platform rule may keep a mode off a kind of host. Fixed at
 * compile time (marvin_hw_platform_build). */
typedef enum {
    MARVIN_HW_PLATFORM_DESKTOP = 0, /* Windows, macOS, Linux */
    MARVIN_HW_PLATFORM_PHONE        /* Android (__ANDROID__) */
} marvin_hw_platform_t;

typedef struct {
    marvin_hw_mode_t mode;
    const char *name;       /* "dv", "dvout", ... (for messages and the CLI) */
    const char *image;      /* manifest name of the image */
    int needs_analog_out;   /* 1: only models with analog_out (the ADV717x encoder: 700, 710, Deluxe) */
    int reserved;           /* 1: the mode exists in the plan but the app does not drive it yet */
    int fw1394;             /* 1: the image runs the FW3226 / FW323 (PCI config 70/74 GUID check after the
                             * load, marvin_hw_bringup_guid_verify) */
    int phone;              /* 1: offered on phones (MARVIN_HW_PLATFORM_PHONE); 0: desktop only */
    int stream_alt;         /* the FX2 alt setting the mode streams in (3: IN on EP2 + EP6; 2: quad OUT).
                             * The fw1394 GUID check runs in it too: on the Deluxe the firmware drives
                             * the mode lines PD5 / PD6 per alt (fx2fw/src/board.h) */
} marvin_hw_mode_row_t;

/* The platform this build runs on: PHONE when built for Android (__ANDROID__, or MARVIN_FORCE_PHONE for
 * the tests), else DESKTOP. */
marvin_hw_platform_t marvin_hw_platform_build(void);

/* The table row of a mode, NULL for NONE / out of range. */
const marvin_hw_mode_row_t *marvin_hw_mode_row(marvin_hw_mode_t mode);
const char *marvin_hw_mode_name(marvin_hw_mode_t mode);

/* The manifest entry of the image the mode takes on that model, or NULL with the reason in why
 * (may be NULL): the model lacks the hardware, the mode is not offered on this platform
 * (marvin_hw_platform_build: araw is not offered on phones, owner 2026-12-19), the mode is reserved
 * (not built yet), or this build's manifest does not list the image. model may be NULL (no model
 * check). */
const marvin_image_entry_t *marvin_hw_mode_image(const marvin_hw_model_t *model, marvin_hw_mode_t mode, char *why,
                                                 size_t cap);
/* The same for a given platform (tests, tools). */
const marvin_image_entry_t *marvin_hw_mode_image_on(const marvin_hw_model_t *model, marvin_hw_mode_t mode,
                                                    marvin_hw_platform_t platform, char *why, size_t cap);

/* 1 if the mode can run on the model in this build (marvin_hw_mode_image would give an entry). */
int marvin_hw_mode_available(const marvin_hw_model_t *model, marvin_hw_mode_t mode);

/* --- USB stream queue policy per mode (owner 2026-12-19: deeper than 256 x 512 B; many SMALL transfers,
 * the depth sized by time). The images write whole 512-byte packets to EP2 and EP6 alternately (or to
 * whichever has room), so a host stall of T ms is covered when both endpoints together hold T ms of
 * the stream: per endpoint rate x T / 2 (ep2-only debugging modes halve it). A data table, overridable
 * (settings [USB] <mode>_transfer_bytes / <mode>_queued_ms; the tools keep their own flags). */
typedef struct {
    unsigned transfer_bytes;   /* per transfer (multiple of 512) */
    unsigned transfers;        /* queued per endpoint */
    unsigned endpoints;        /* 2 (EP2 + EP6) */
    unsigned queued_ms;        /* host stall the queue covers at rate_kBps (after any cap) */
    unsigned target_ms;        /* what was asked for (table or override) */
    unsigned rate_kBps;        /* stream rate the depth is sized for (1000 bytes per second) */
    unsigned audio_transfers;  /* acap / araw: 512-byte reads on EP 0x81 for the audio packets of the CPU
                                * route (one 64-byte packet each, 3200/s): 200 ms; 0 = none */
    int out;                   /* 1: an OUT stream (playout): the queue is the writer's lead */
    const char *capped;        /* NULL, or why the depth was cut (a platform limit) */
} marvin_hw_usbq_t;

/* Overrides: 0 = the table's value. transfer_bytes is rounded up to a multiple of 512 (512..65536),
 * queued_ms clamped to 10..5000. Platform limits: the total of both endpoints at most 8 MB on phones
 * (Android usbfs: usbfs_memory_mb, default 16 MB for all usbfs users of the system), 14 MB on desktop Linux (same usbfs budget), 64 MB elsewhere,
 * at most 8192 transfers per endpoint (guess: per-submit cost on macOS / WinUSB; untested above 256).
 * 0, or -1 for a mode without a stream (NONE). */
int marvin_hw_mode_usbq(marvin_hw_mode_t mode, marvin_hw_platform_t platform, unsigned transfer_bytes,
                        unsigned queued_ms, marvin_hw_usbq_t *out);

/* A tool's queue (MarvinFpgaTool fw-acap-capture): the mode's row on the platform with the tool's flags
 * as overrides: transfer_bytes as in marvin_hw_mode_usbq, transfers (0 = the table's) taken as given
 * (1..8192) and queued_ms recomputed from it. 0, or -1 for a mode without a stream. */
int marvin_hw_mode_usbq_pick(marvin_hw_mode_t mode, marvin_hw_platform_t platform, unsigned transfers,
                             unsigned transfer_bytes, marvin_hw_usbq_t *out);

/* The firmware rule for DV reads (review S2): the dv image ends a USB read with a zero-length packet
 * after idle, but the FX2 sends it only with ZEROLENIN (FX2FW_FEAT_ZEROLENIN, marvin_hw_fx2fw_has_zerolenin).
 * Without it a DV read larger than 512 B waits for the next packets and loses data at idle. For DV
 * and fw_zerolenin 0: *transfer_bytes > 512 becomes 512 and *transfers (may be NULL) grows to keep the
 * bytes queued per endpoint (at most 8192). 1 = clamped, 0 = unchanged (other modes, or allowed). */
int marvin_hw_mode_usbq_fw(marvin_hw_mode_t mode, int fw_zerolenin, unsigned *transfer_bytes, unsigned *transfers);

/* Finds the file of a manifest entry: dirs[i]/<file name of e->file> for each directory in order,
 * then (source_dir != NULL) source_dir/<e->file>. 0 and the path in out, -1 if none exists. */
int marvin_hw_mode_find_file(const marvin_image_entry_t *e, const char *const *dirs, unsigned ndirs,
                             const char *source_dir, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_MODE_H */
