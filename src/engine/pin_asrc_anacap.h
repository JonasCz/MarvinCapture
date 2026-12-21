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

/* The session's analog source (pin_asrc.h) on our acap / araw images: what MarvinFpgaTool
 * fw-acap-capture proved as a sequence (docs/reference/fpga-acap.md#host-capture-sequence), as the app's path.
 *
 *   open    alt 3, PA3 low, the image's identity (design 2 acap / 4 araw), streams and coder off,
 *           SAA7113 CE pulsed and set up (pinnacle_analog_decoder_regs; araw: ADC bypass 0x11 | 0a,
 *           0x13 = 0, a fixed front-end gain), the image registers (pin_acapout_image_regs), the
 *           codec (pin_acapout_codec_next: no reset when it already runs; RESET# pulsed with the
 *           AC-link gate closed otherwise), the AC'97 set-up and the line-in gain. Units with a video
 *           encoder (hw.enc_write): loop-through (o->loop_through, acap only) resets the ADV717x and
 *           sets it up as aplay does (pin_aplayout_adv_regs): it takes the decoder's BT.656 from the
 *           shared pixel bus on LLC, so the input appears on composite and S-video out; otherwise
 *           (araw: the bus carries raw samples) the encoder is held in reset and the outputs stay dark.
 *           close holds it in reset again.
 *   run     pin_anacap per run (the standard's geometry and slot grid), a USB reader thread into a
 *           byte ring, the run thread drains it into pin_anacap; each slot goes to the session as
 *           a YUYV frame + its PCM; every ~20 ms pin_anacap_poll, the araw coder register (2a),
 *           the software decoder's gain request, the counters, the session's tick. Streams off at
 *           the end, the slots still held delivered (pin_anacap_finish).
 *
 * The hardware is behind pin_asrc_hw_t: our firmware on the unit (pin_asrc_hw_device), an analog
 * USB dump replayed in real time (pin_asrc_hw_replay: the replay device, docs/cli.md), or a test
 * model. */

#ifndef PIN_ASRC_ANACAP_H
#define PIN_ASRC_ANACAP_H

#include "pin_asrc.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* control lines (pin_asrc_hw_t.line; the firmware's FX2FW_LINE_* numbers) */
enum {
    PIN_ASRC_LINE_SAA_CE = 0,     /* PD0, low = SAA7113 held */
    PIN_ASRC_LINE_ENC_RST = 1,    /* PD1, low = ADV717x video encoder held in reset (outputs dark) */
    PIN_ASRC_LINE_CODEC_RST = 3,  /* PD3, low = codec held in reset */
};

typedef void (*pin_asrc_data_fn)(void *cb, unsigned ep, const uint8_t *data, size_t len);

typedef struct pin_asrc_hw {
    void *user;
    int (*stream_setup)(void *user);                                 /* alt 3, PA3 low; 0 / -1 */
    int (*reg_write)(void *user, uint8_t reg, uint8_t v);            /* image register (I2C 0xf0) */
    int (*reg_read)(void *user, uint8_t reg, uint8_t *v, unsigned n);
    int (*saa_write)(void *user, uint8_t reg, uint8_t v);            /* SAA7113 (I2C 0x4a) */
    int (*saa_read)(void *user, uint8_t reg, uint8_t *v);
    /* the ADV717x video encoder (I2C 0x54); NULL: the unit has none (500, 510) or a replay */
    int (*enc_write)(void *user, uint8_t reg, uint8_t v);
    int (*line)(void *user, unsigned line, int high);
    int (*fifo_reset)(void *user);
    /* completed bulk IN transfers (ep 0 = 0x82, 1 = 0x86) to data() on a thread of the hardware's
     * own, until reader_stop */
    int (*reader_start)(void *user, unsigned transfers, unsigned bytes, pin_asrc_data_fn data, void *cb);
    void (*reader_stop)(void *user);
    /* 0 running, 1 the stream ended (replay: end of the dump), -1 failed (the device gone) */
    int (*reader_state)(void *user);
    void (*sleep_ms)(void *user, unsigned ms);
    void (*free)(void *user);
    int replay;                   /* a dump: the run is paced to real time and the ring never drops */
    int no_status;                /* no SAA7113 status (replay): get_status follows the stream */
    /* Optional: the clock the stream is timed by, in ms (the ring's arrival stamps, the run's ticks,
     * the host buffer's lag and keep-up verdict); NULL = the monotonic clock. A test's model sets
     * its stream time here, so the verdicts do not depend on how the test machine schedules. */
    uint64_t (*now_ms)(void *user);
} pin_asrc_hw_t;

/* The source's ops (pin_session_set_analog_source). open uses pin_asrc_hw_device() for a unit and
 * pin_asrc_hw_replay() for a replay path. */
const pin_asrc_ops_t *pin_asrc_anacap_ops(void);

/* Tests: the same ops with a hardware of the caller's (make() is called by open; it returns 0 and
 * fills *hw, or -1). NULL restores the default. Not thread-safe against a running open. */
void pin_asrc_anacap_set_hw_factory(int (*make)(const pin_asrc_open_t *o, pin_asrc_hw_t *hw, char *why,
                                                size_t cap));

/* Our firmware on the unit (o->bu). 0, or -1 with why. */
int pin_asrc_hw_device(pinnacle_bringup_t *bu, pin_asrc_hw_t *hw, char *why, size_t cap);
/* A dump of MarvinFpgaTool fw-acap-capture --raw (per transfer: u8 endpoint 0x82 / 0x86, 3 zero
 * bytes, u32 LE length, the data), looped at its end. 0, or -1 with why. */
int pin_asrc_hw_replay(const char *path, pin_asrc_hw_t *hw, char *why, size_t cap);

/* Whether a file is such a dump: the design id of its first good packet (2 acap, 4 araw), else 0. */
int pin_asrc_dump_design(const char *path);

/* Which image an analog capture uses (pure): araw only when the user chose the software decoder,
 * the platform offers araw (pinnacle_mode_image: never on phones), the decoder library loads and
 * the standard (pinnacle_std_t) is one it decodes (pin_asrc_raw_standard: PAL B/G/D/H/I and NTSC-M,
 * S-Video and composite, since decoder ABI 3; svideo is kept for the callers). Returns 1 = araw,
 * 0 = acap; why gets the reason when the choice was software but acap is used. */
int pin_asrc_use_raw(int software_chosen, int araw_offered, int decoder_loaded, int svideo, int standard, char *why,
                     size_t cap);

/* 1 if the software decoder does this analog standard (pinnacle_std_t): PAL and NTSC (M). Not PAL-M,
 * PAL-N, PAL-60, NTSC 4.43, NTSC-J (no setup), SECAM. */
int pin_asrc_raw_standard(int standard);

#ifdef __cplusplus
}
#endif

#endif /* PIN_ASRC_ANACAP_H */
