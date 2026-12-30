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
 * The normal open path: our own FX2 firmware and our own FPGA images, no vendor fallback (owner,
 * 2026-12-19; docs/reference/core-runtime.md). What MarvinFpgaTool proved on hardware
 * (fw-load, fw-power, fw-fpga-load) as one core module the session engine and the CLI use:
 *
 *   marvin_hw_bringup_open   our firmware answers on EP1: if it already runs, nothing is loaded;
 *                            else it is loaded into the FX2's RAM (the boot EEPROM is never
 *                            written): 500/510/700/710 without re-enumeration (the handle stays
 *                            valid, the GUID read with the vendor firmware first and stashed in
 *                            the image), the Deluxe (boots blank) by RAM load + re-enumeration,
 *                            followed on its port path. Every open raises PA3 (the FPGA's I2C
 *                            block held, our images' outputs cleared: marvin_hw_fx2fw_open).
 *                            A firmware of ours that already runs is kept only when its INFO
 *                            block carries this build's image id (marvin_hw_fx2fw_image_id),
 *                            else ours is loaded over it. Then the I2C bus speed of the model
 *                            (marvin_hw_bringup_i2c_khz) is set and read back before any I2C
 *                            transfer, then the GUID is read.
 *   marvin_hw_bringup_load   the mode's image (marvin_hw_mode.h) from the image directories,
 *                            checked against the hash manifest (refused otherwise), loaded with
 *                            its own IFCLK / PRST# policy (marvin_hw_fx2fw_load_image: power on
 *                            first, PRST# held, IFCLK switched while nCONFIG is low, PRST#
 *                            released only for dv at 30 MHz), then the image's identity
 *                            registers read back (magic 4D, design id). After a FireWire
 *                            image (dv, dvout: marvin_hw_mode_row_t.fw1394) the GUID check
 *                            (marvin_hw_bringup_guid_verify): no power cycle in the normal open,
 *                            only on a GUID mismatch (owner 2026-12-19).
 *
 * The firmware is chosen by the model (marvin_hw_model_t.fx2_board), the full build of it.
 */

#ifndef MARVIN_HW_BRINGUP_H
#define MARVIN_HW_BRINGUP_H

#include "marvin_hw_device.h"
#include "marvin_hw_fx2fw.h"
#include "marvin_hw_lock.h"
#include "marvin_hw_mode.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    marvin_hw_device_t *dev;
    marvin_hw_lock_t *lock;         /* the caller's lock of the unit (the RAM load needs it) */
    marvin_hw_fx2fw_t fw;           /* the EP1 client of our firmware, attached to dev */
    marvin_hw_fx2fw_probe_t probe;  /* our firmware's PROBE after the open */
    int open;                       /* our firmware answers */
    int loaded_fw;                  /* this open loaded it (0: it already ran) */
    int vendor_before;              /* the vendor firmware ran before (500/510/700/710) */
    int reenumerated;               /* the Deluxe: the unit was followed to its new handle */
    unsigned i2c_khz;               /* the I2C bus speed set at the open (marvin_hw_bringup_i2c_khz) */
    /* the FPGA */
    marvin_hw_mode_t mode;          /* whose image runs now (NONE: none loaded by us) */
    const marvin_image_entry_t *image; /* its manifest entry */
    uint8_t ident[4];               /* registers 00-03 of the image after the load */
    /* options (marvin_hw_bringup_init sets the defaults) */
    int guid_check;                 /* 1 (default): after a FireWire image is loaded, our GUID into the
                                     * FW3226 / FW323's PCI config 70/74 and read back (write-once per
                                     * power-up); a mismatch: POWER cycle + reload (500/510/700/710) or
                                     * refused with "replug" (Deluxe: no POWER op) */
    /* the last GUID check (guid_check): its result and what the chip held */
    int guid_result;                /* marvin_hw_guid_result_t, -1 = not checked */
    uint32_t guid_want_hi, guid_want_lo, guid_held_hi, guid_held_lo;
    unsigned guid_power_cycles;     /* POWER cycles the check did in this open */
    unsigned deluxe_i2c_khz;        /* 0 (default): the policy (marvin_hw_bringup_i2c_khz, 400 kHz); 100 or
                                     * 400: the MovieBox Deluxe's bus at that speed instead (the fallback
                                     * setting [USB] deluxe_i2c_khz=100 if a box misbehaves at 400 kHz;
                                     * the engine sets it: marvin_session_bringup_init). Other models ignore it */
    int use_ep2;                    /* 1: the bitstream over EP 0x02 (alt 0) instead of EP1 (default 0,
                                     * the path every hardware run used) */
    char msg[320];                  /* why the last call failed, for the user ("" on success) */
} marvin_hw_bringup_t;

void marvin_hw_bringup_init(marvin_hw_bringup_t *b, marvin_hw_device_t *dev, marvin_hw_lock_t *lock);

/* The I2C bus speed (kHz) the open sets for the model, right after our firmware answers and before
 * any I2C transfer: 400 on every model (the Deluxe too since fw 0.7: its ID EEPROM is an ST M24C01-W,
 * a 400 kHz part, on a 3.3 V bus with 2.7 kOhm pull-ups, owner's measurement 2026-12-19;
 * docs/reference/fx2-firmware.md#i2c-speed). */
unsigned marvin_hw_bringup_i2c_khz(const marvin_hw_model_t *m);

/* The speed with the Deluxe override applied: deluxe_khz 100 or 400 on a Deluxe replaces the policy,
 * 0 (or any other value) keeps it; other models always get the policy. */
unsigned marvin_hw_bringup_i2c_khz_opt(const marvin_hw_model_t *m, unsigned deluxe_khz);

/* Our firmware on the unit (see above). MARVIN_HW_OK, or: ERR_NO_FX2_FIRMWARE (the build has no
 * image for this board, or the load / probe failed: b->msg), ERR_FD_REENUMERATE (a Deluxe opened
 * from a file descriptor: it cannot be followed), ERR_NOT_FOUND (the Deluxe did not come back),
 * ERR_NOT_READY (no GUID: the Deluxe's ID EEPROM could not be read, b->msg; no fallback, owner
 * 2026-12-19), ERR_CANCELLED (dev->cancel). Reads the GUID (marvin_hw_read_guid) into dev. */
marvin_hw_status_t marvin_hw_bringup_open(marvin_hw_bringup_t *b);

/* The image of mode (dirs: the image directories, in order; source_dir: the source tree of a
 * development build, may be NULL). MARVIN_HW_OK when the image runs and answers with its design id
 * (and, for dv / dvout, the FW3226 / FW323 holds our GUID); ERR_BITSTREAM_READ (no image for the mode
 * on this model or platform, not found, or not the listed bytes: b->msg), ERR_USB_TRANSFER (the load,
 * the identity read or the GUID check failed: b->msg), ERR_NOT_READY (another GUID is held: replug
 * the Deluxe, or still held after a POWER cycle: b->msg), ERR_CANCELLED. */
marvin_hw_status_t marvin_hw_bringup_load(marvin_hw_bringup_t *b, marvin_hw_mode_t mode, const char *const *dirs,
                                          unsigned ndirs, const char *source_dir);

/* The mode's image, checked against what RUNS (owner 2026-12-19: the tooling must notice another image
 * and load the right one). When this bringup loaded the mode's image before (b->mode == mode), registers
 * 00-03 are read again: magic 4D, the image's design id and the format / HDL revision read after that
 * load (b->ident) must still match, else something else was loaded since (another process, a POWER
 * cycle) and the mode's image is loaded again, with a log line naming what was found and what is loaded.
 * A fresh bringup (none loaded by it: a new session or process) keeps an image an earlier one loaded
 * (owner 2026-12-20) when our firmware's FPGA_STAMP holds the first 16 bytes of the mode image's
 * manifest SHA-256 (set after every verified load; the firmware clears it on any FPGA_BEGIN or POWER
 * change), registers 00-03 answer with its design, IFCLK is the image's and, for dv / dvout, our GUID is
 * held: the image is soft-reset (register 09 = A5: its power-on reset again, the bitstream kept; proven
 * by its uptime counter starting again), PRST# pulsed as a load does, and nothing is sent
 * (marvin_hw_bringup_adopt). Anything else loads it (marvin_hw_bringup_load). Same results as
 * marvin_hw_bringup_load. */
marvin_hw_status_t marvin_hw_bringup_ensure(marvin_hw_bringup_t *b, marvin_hw_mode_t mode, const char *const *dirs,
                                            unsigned ndirs, const char *source_dir);

/* The decision of marvin_hw_bringup_ensure, without the device: loaded = the entry this bringup loaded for
 * the mode (NULL: none), loaded_ident = its registers 00-03 after that load, read_ok / now = registers
 * 00-03 read now. 1: keep it (it runs); 0: load the mode's image, why (may be NULL) gets the reason. */
int marvin_hw_bringup_keep_running(const marvin_image_entry_t *loaded, const uint8_t *loaded_ident, int read_ok,
                                   const uint8_t *now, char *why, size_t cap);

/* The decision of a fresh bringup to keep an image it did not load (marvin_hw_bringup_ensure), without the
 * device: want = the mode's manifest entry; stamp_valid / stamp = FPGA_STAMP's reply; read_ok / now =
 * registers 00-03; ifclk_ok = IFCONFIG is the image's IFCLK. 1: keep it (then soft-reset it); 0: load,
 * why (may be NULL) gets the reason. */
int marvin_hw_bringup_keep_stamped(const marvin_image_entry_t *want, int stamp_valid, const uint8_t *stamp,
                                   int read_ok, const uint8_t *now, int ifclk_ok, char *why, size_t cap);

/* 1 when the image's uptime counter (registers 14-17, IFCLK cycles) shows the soft reset took: up_after
 * (read after it) is below 100 ms of IFCLK and up_before (read before it) was at or above that, so the
 * counter cannot simply have kept counting. ifclk_mhz 0 = 30. */
int marvin_hw_bringup_reset_seen(uint32_t up_before, uint32_t up_after, unsigned ifclk_mhz);

/* Register 09's soft-reset value (regs_common.v) */
#define MARVIN_HW_FPGA_SOFT_RESET 0xA5

/* The GUID check after a FireWire image is loaded (owner 2026-12-19). The 500/510/700/710 publish
 * the GUID of their boot EEPROM (0x1FE8) and the MovieBox Deluxe that of its ID EEPROM; PRST# resets
 * the rest of the FW3226 / FW323 and the image load resets the FPGA, so the normal open needs no
 * power cycle. Only PCI config 70/74 survive (write-once until power loss): a driver that ran since
 * the box was powered may have written another value there (the vendor driver writes the IEEE
 * halves swapped, docs/reference/host-1394.md#guid). The decision, with the hardware steps as ops:
 *   check               0: our GUID is held (written now, or already), 1: another value is held
 *                       (*held_*), -1: the check itself failed;
 *   power_cycle_reload  POWER down / up, the same image loaded again; 0 or -1.
 * has_power = the board has the POWER op (not the Deluxe). msg gets the reason for the user on
 * anything but OURS / OURS_AFTER_CYCLE. */
typedef enum {
    MARVIN_HW_GUID_OURS = 0,         /* held at the first check */
    MARVIN_HW_GUID_OURS_AFTER_CYCLE, /* held after one POWER cycle + reload */
    MARVIN_HW_GUID_REPLUG,           /* another value held, no POWER op (Deluxe): unplug and replug */
    MARVIN_HW_GUID_STILL_DIFFERS,    /* another value still held after the POWER cycle */
    MARVIN_HW_GUID_CHECK_FAILED,     /* a check failed (I2C / PCI cycle) */
    MARVIN_HW_GUID_RELOAD_FAILED     /* the POWER cycle or the reload failed */
} marvin_hw_guid_result_t;

typedef struct {
    int (*check)(void *user, uint32_t *held_hi, uint32_t *held_lo);
    int (*power_cycle_reload)(void *user);
    void *user;
} marvin_hw_bringup_guid_ops_t;

marvin_hw_guid_result_t marvin_hw_bringup_guid_verify(const marvin_hw_bringup_guid_ops_t *ops, int has_power,
                                                      uint32_t want_hi, uint32_t want_lo, const char *model_name,
                                                      uint32_t *held_hi, uint32_t *held_lo, char *msg, size_t cap);
const char *marvin_hw_guid_result_name(marvin_hw_guid_result_t r);

/* Image register access at I2C 0xf0 through our firmware (n <= 60). 0 or -1. */
int marvin_hw_bringup_reg_read(marvin_hw_bringup_t *b, uint8_t reg, uint8_t *buf, unsigned n);
int marvin_hw_bringup_reg_write(marvin_hw_bringup_t *b, uint8_t reg, const uint8_t *buf, unsigned n);

/* Leaving a mode: PA3 high (outputs off; the image stays loaded). 0 or -1. */
int marvin_hw_bringup_quiesce(marvin_hw_bringup_t *b);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_BRINGUP_H */
