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

/* The session's analog source (marvin_asrc.h) on our acap / araw images: what MarvinFpgaTool
 * fw-acap-capture proved as a sequence (docs/reference/fpga-acap.md#host-capture-sequence), as the app's path.
 *
 *   open    alt 3, PA3 low, the image's identity (design 2 acap / 4 araw), streams and coder off,
 *           SAA7113 CE pulsed and set up (marvin_hw_analog_decoder_regs; araw: ADC bypass 0x11 | 0a,
 *           0x13 = 0, a fixed front-end gain), the image registers (marvin_acapout_image_regs), the
 *           codec (marvin_acapout_codec_next: no reset when it already runs; RESET# pulsed with the
 *           AC-link gate closed otherwise), the AC'97 set-up and the line-in gain. Units with a video
 *           encoder (hw.enc_write): loop-through (o->loop_through, acap only) resets the ADV717x and
 *           sets it up as aplay does (marvin_aplayout_adv_regs): it takes the decoder's BT.656 from the
 *           shared pixel bus on LLC, so the input appears on composite and S-video out; otherwise
 *           (araw: the bus carries raw samples) the encoder is held in reset and the outputs stay dark.
 *           close holds it in reset again.
 *   run     the audio route: the CPU route (audio packets through the FX2 to EP 0x81: hw.audio) where the
 *           unit has it, else, or forced (o->audio_direct), the direct one (register 05 b4: audio on EP
 *           0x86, video on EP 0x82 alone; the MovieBox Deluxe). Order at the start: AUDIO on, the reads
 *           queued on every endpoint, 04 b0; at the stop: AUDIO off, 04 b0 = 0, the reads cancelled.
 *           marvin_anacap per run (the standard's geometry and slot grid), a USB reader thread into a
 *           byte ring, the run thread drains it into marvin_anacap; each slot goes to the session as
 *           a YUYV frame + its PCM; every ~20 ms marvin_anacap_poll, the araw coder register (2a),
 *           the software decoder's gain request, the counters, the session's tick. Streams off at
 *           the end, the slots still held delivered (marvin_anacap_finish).
 *
 * The hardware is behind marvin_asrc_hw_t: our firmware on the unit (marvin_asrc_hw_device), an analog
 * USB dump replayed in real time (marvin_asrc_hw_replay: the replay device, docs/cli.md), or a test
 * model. */

#ifndef MARVIN_ASRC_ANACAP_H
#define MARVIN_ASRC_ANACAP_H

#include "marvin_asrc.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* control lines (marvin_asrc_hw_t.line; the firmware's FX2FW_LINE_* numbers) */
enum {
    MARVIN_ASRC_LINE_SAA_CE = 0,    /* PD0, low = SAA7113 held */
    MARVIN_ASRC_LINE_ENC_RST = 1,   /* PD1, low = ADV717x video encoder held in reset (outputs dark) */
    MARVIN_ASRC_LINE_CODEC_RST = 3, /* PD3, low = codec held in reset */
};

typedef void (*marvin_asrc_data_fn)(void *cb, unsigned ep, const uint8_t *data, size_t len);

typedef struct marvin_asrc_hw {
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
    /* The CPU audio route: on 1 / 0, or 2 = only *max; *max (may be NULL) = the most packets the FX2's ring
     * held since the last call. 0 / -1. NULL: the unit has only the direct route (Deluxe, or a replay) */
    int (*audio)(void *user, int on, unsigned *max);
    /* completed bulk IN transfers (ep 0 = 0x82, 1 = 0x86, MARVIN_AJOIN_EP_AUDIO = audio packets of 0x81) to
     * data() on a thread of the hardware's own, until reader_stop. direct: the audio route. While it runs
     * the calls above must go on working (their replies share EP 0x81 with the audio) */
    int (*reader_start)(void *user, unsigned transfers, unsigned bytes, int direct, marvin_asrc_data_fn data, void *cb);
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
} marvin_asrc_hw_t;

/* The source's ops (marvin_session_set_analog_source). open uses marvin_asrc_hw_device() for a unit and
 * marvin_asrc_hw_replay() for a replay path. */
const marvin_asrc_ops_t *marvin_asrc_anacap_ops(void);

/* Tests: the same ops with a hardware of the caller's (make() is called by open; it returns 0 and
 * fills *hw, or -1). NULL restores the default. Not thread-safe against a running open. */
void marvin_asrc_anacap_set_hw_factory(int (*make)(const marvin_asrc_open_t *o, marvin_asrc_hw_t *hw, char *why,
                                                   size_t cap));

/* Our firmware on the unit (o->bu). 0, or -1 with why. */
int marvin_asrc_hw_device(marvin_hw_bringup_t *bu, marvin_asrc_hw_t *hw, char *why, size_t cap);
/* A dump of MarvinFpgaTool fw-acap-capture --raw (per transfer: u8 endpoint 0x82 / 0x86 / 0x81 (its audio
 * packets only), 3 zero bytes, u32 LE length, the data), looped at its end. 0, or -1 with why (also: a
 * dump of another format version). */
int marvin_asrc_hw_replay(const char *path, marvin_asrc_hw_t *hw, char *why, size_t cap);

/* Whether a file is such a dump: the design id of its first good packet (2 acap, 4 araw; of
 * any format version: marvin_asrc_hw_replay says why it refuses one), else 0. */
int marvin_asrc_dump_design(const char *path);

/* Which image an analog capture uses (pure): araw only when the user chose the software decoder,
 * the platform offers araw (marvin_hw_mode_image: never on phones), the decoder library loads and
 * the standard (marvin_hw_std_t) is one it decodes (marvin_asrc_raw_standard: PAL B/G/D/H/I and NTSC-M,
 * S-Video and composite, since decoder ABI 3; svideo is kept for the callers). Returns 1 = araw,
 * 0 = acap; why gets the reason when the choice was software but acap is used. */
int marvin_asrc_use_raw(int software_chosen, int araw_offered, int decoder_loaded, int svideo, int standard, char *why,
                        size_t cap);

/* 1 if the software decoder does this analog standard (marvin_hw_std_t): PAL, NTSC (M), NTSC 4.43 and
 * PAL-60. Not PAL-M, PAL-N, NTSC-J (no setup), SECAM. */
int marvin_asrc_raw_standard(int standard);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_ASRC_ANACAP_H */
