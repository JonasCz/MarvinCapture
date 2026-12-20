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

/* Analog playout on the aplay image (MovieBox Deluxe, 700-USB, 710-USB): the engine behind
 * pin_playout_* (pin_api.h). One thread per playout:
 *
 *   unit    the unit's lock, our firmware (pinnacle_bringup_open), the aplay image
 *           (pin_session_load_image: manifest, platform and model rules)
 *   set-up  alt 2 (EP 0x02 / 0x06 OUT), PA3 low; streams and RUN / PIXOE / AC-link off; SAA7113 out
 *           of reset and set up (LLC runs: the raster clock) with its VPO off (0x11 = 04, read back:
 *           the PIXOE interlock, pin_aplay_guard_*); ADV7179 reset and set up for S-Video and
 *           composite at once (MR0-MR4, TR0 = 08: subordinate mode 0, the subcarrier); the codec out of
 *           reset while the AC-link is off; the OUT parser reset, chunk size, host source; RUN + PIXOE
 *           + AC-link (+ NTSC); AC'97 VRA off, PCM out unmuted, master 0 dB; the TR0 toggle; streams on
 *           (docs/reference/fpga-aplay.md#registers, #device-set-up-sequence, scripts/hw/round13-lib.sh r13_playout_config: the sequence
 *           the hardware round runs by hand)
 *   play    the source's frames and PCM into pin_anaplay; its line records out as 16 KiB chunks
 *           on EP 0x02 / 0x06 (the USB back-pressure paces it); underruns allowed only when the
 *           transfer queue runs low; the status block every 200 ms (pin_anaplay_status)
 *   end     the last chunk padded, the queue drained, RUN / PIXOE / AC-link off, streams off.
 *
 * Sources: the A/V sync clip (flash and beep, pin_avsync_*), or a file decoded with FFmpeg whose
 * picture is 720 x 576 at 25 fps (PAL) or 720 x 480 at 29.97 fps (NTSC): the files the analog and
 * DV captures write (other sizes and rates are refused with the reason; no scaling yet). Audio is
 * resampled to 48 kHz stereo. */

#ifndef PIN_APLAYOUT_H
#define PIN_APLAYOUT_H

#include "../api/pin_api.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* control lines (the firmware's FX2FW_LINE_*) */
enum {
    PIN_APLAYOUT_LINE_SAA_CE = 0,
    PIN_APLAYOUT_LINE_ENC_RST = 1,
    PIN_APLAYOUT_LINE_CODEC_RST = 3,
};

typedef struct pin_aplayout_hw {
    void *user;
    int (*setup)(void *user);                                            /* alt 2, PA3 low */
    int (*reg_write)(void *user, uint8_t reg, uint8_t v);                /* aplay register (I2C 0xf0) */
    int (*reg_read)(void *user, uint8_t reg, uint8_t *v, unsigned n);
    int (*i2c_write)(void *user, uint8_t addr8, const uint8_t *b, unsigned n);   /* SAA7113 4a, ADV717x 54 */
    int (*i2c_read)(void *user, uint8_t addr8, uint8_t reg, uint8_t *v);
    int (*line)(void *user, unsigned line, int high);
    /* bulk OUT: transfers in flight per endpoint of chunk bytes; out_queue copies one chunk (0
     * queued, 1 no transfer free on that endpoint now, -1 failed: the device gone) */
    int (*out_start)(void *user, unsigned transfers, size_t chunk);
    int (*out_queue)(void *user, int ep, const uint8_t *data, size_t len);
    unsigned (*out_inflight)(void *user);
    void (*out_stop)(void *user);
    void (*sleep_ms)(void *user, unsigned ms);
    void (*free)(void *user);
    /* After out_queue said -1 (may be NULL): why, in why (cap bytes); returns 1 when the unit is gone
     * (unplugged / powered off: PIN_ERR_UNPLUGGED), 0 for another USB failure (PIN_ERR_USB). */
    int (*out_failure)(void *user, char *why, size_t cap);
} pin_aplayout_hw_t;

/* Tests: a hardware of the caller's instead of a unit (make() gets the options; 0 and *hw filled,
 * or -1). NULL: units. */
void pin_aplayout_set_hw_factory(int (*make)(const pin_playout_opts_t *o, pin_aplayout_hw_t *hw));

/* pin_api.h's pin_playout_* */
int pin_aplayout_available(const char *device_id, char *why, size_t cap);
pin_status_t pin_aplayout_start(const char *device_id, const pin_playout_opts_t *o, pin_playout_t **out);
pin_status_t pin_aplayout_status(pin_playout_t *p, pin_playout_status_t *out);
void pin_aplayout_stop(pin_playout_t *p);

/* The ADV7179 set-up for a standard (registers 00.. as (reg, value) pairs, both outputs on: MR1 =
 * 0x10, MR3 = 0x08 Y / CVBS / C; TR0 = 0x08; the subcarrier). Returns the count (<= cap). */
size_t pin_aplayout_adv_regs(int ntsc, uint8_t (*out)[2], size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* PIN_APLAYOUT_H */
