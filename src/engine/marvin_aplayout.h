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
 * marvin_playout_* (marvin_api.h). One thread per playout:
 *
 *   unit    the unit's lock, our firmware (marvin_hw_bringup_open), the aplay image
 *           (marvin_session_load_image: manifest, platform and model rules)
 *   set-up  alt 2 (EP 0x02 / 0x06 OUT), PA3 low; streams and RUN / PIXOE / AC-link off; SAA7113 out
 *           of reset and set up (LLC runs: the raster clock) with its VPO off (0x11 = 04, read back:
 *           the PIXOE interlock, marvin_aplay_guard_*); ADV7179 reset and set up for S-Video and
 *           composite at once (MR0-MR4, TR0 = 08: subordinate mode 0, the subcarrier); the codec out of
 *           reset while the AC-link is off; the OUT parser reset, chunk size, host source; RUN + PIXOE
 *           + AC-link (+ NTSC); AC'97 VRA off, PCM out unmuted, master 0 dB (or the volume); the TR0 toggle; streams on
 *           (docs/reference/fpga-aplay.md#registers, #device-set-up-sequence, scripts/hw/round13-lib.sh r13_playout_config in the git history: the sequence
 *           the hardware round ran by hand)
 *   play    the source's frames and PCM into marvin_anaplay; its line records out as 16 KiB chunks
 *           on EP 0x02 / 0x06 (the USB back-pressure paces it); underruns allowed only when the
 *           transfer queue runs low; the status block every 200 ms (marvin_anaplay_status)
 *   end     the last chunk padded, the queue drained, RUN / PIXOE / AC-link off, streams off.
 *
 * Sources: a file, or stdin ("-": a stream, e.g. ffmpeg ... -f nut -), decoded with FFmpeg (DV,
 * MPEG-2, FFV1, or uncompressed yuyv422 / uyvy422 / yuv422p / yuv420p / yuv411p, which our FFmpeg
 * has no decoder for: the packets are the pictures) whose picture is 720 x 576 at 25 fps (625 lines)
 * or 720 x 480 at 29.97 fps (525 lines): the files the analog and DV captures write (other sizes and
 * rates are refused with the reason; no scaling). Audio is resampled to 48 kHz stereo. A file can
 * loop; after its end the last frame can be held. Or the image's own colour bars (register 21 =
 * 0x31: no host stream). The encoder settings (standard, outputs, filters, WSS / CGMS, ...) are
 * marvin_playout_opts_t's: marvin_aplayout_adv_regs_for. */

#ifndef MARVIN_APLAYOUT_H
#define MARVIN_APLAYOUT_H

#include "../api/marvin_api.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* control lines (the firmware's FX2FW_LINE_*) */
enum {
    MARVIN_APLAYOUT_LINE_SAA_CE = 0,
    MARVIN_APLAYOUT_LINE_ENC_RST = 1,
    MARVIN_APLAYOUT_LINE_CODEC_RST = 3,
};

typedef struct marvin_aplayout_hw {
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
     * (unplugged / powered off: MARVIN_ERR_UNPLUGGED), 0 for another USB failure (MARVIN_ERR_USB). */
    int (*out_failure)(void *user, char *why, size_t cap);
} marvin_aplayout_hw_t;

/* Tests: a hardware of the caller's instead of a unit (make() gets the options; 0 and *hw filled,
 * or -1). NULL: units. */
void marvin_aplayout_set_hw_factory(int (*make)(const marvin_playout_opts_t *o, marvin_aplayout_hw_t *hw));

/* marvin_api.h's marvin_playout_* */
int marvin_aplayout_available(const char *device_id, char *why, size_t cap);
marvin_status_t marvin_aplayout_start(const char *device_id, const marvin_playout_opts_t *o, marvin_playout_t **out);
marvin_status_t marvin_aplayout_status(marvin_playout_t *p, marvin_playout_status_t *out);
void marvin_aplayout_stop(marvin_playout_t *p);

/* The ADV7179 set-up for a standard (registers 00.. as (reg, value) pairs, both outputs on: MR1 =
 * 0x10, MR3 = 0x08 Y / CVBS / C; TR0 = 0x08; the subcarrier). Returns the count (<= cap). */
size_t marvin_aplayout_adv_regs(int ntsc, uint8_t (*out)[2], size_t cap);
/* The same for the options' encoder settings (o NULL: the defaults) and a standard (PAL, PAL-N, NTSC,
 * NTSC-J, PAL-60, NTSC 4.43; AUTO = PAL): MR0-MR4, TR0, TR1, FSC0-3, then the subcarrier phase (0x0d)
 * and CGMS / WSS (0x17, 0x18, 0x16) only when set. Up to 15 pairs. */
size_t marvin_aplayout_adv_regs_for(const marvin_playout_opts_t *o, marvin_std_t std, uint8_t (*out)[2], size_t cap);
/* TR0 for the options (0x08 + the luma delay): the timing reset toggles bit 7 on it */
uint8_t marvin_aplayout_adv_tr0(const marvin_playout_opts_t *o);
/* 1 for the 525-line standards (NTSC, NTSC-J, PAL-60, NTSC 4.43, PAL-M) */
int marvin_aplayout_std_525(marvin_std_t std);
const char *marvin_aplayout_std_name(marvin_std_t std);
/* Options the playout can take (marvin_playout_start refuses the others with MARVIN_ERR_ARG): 0, or -1 with
 * why. marvin_aplayout_std_check: the settings that hang on the standard (pedestal: 525 lines; WSS: 625;
 * CGMS-A: 525), for a standard given or found from the file. */
int marvin_aplayout_opts_check(const marvin_playout_opts_t *o, char *why, size_t cap);
int marvin_aplayout_std_check(const marvin_playout_opts_t *o, marvin_std_t std, char *why, size_t cap);

/* MarvinPlayoutAnalog's command line, help and exit code (marvin_playout_parse_args / _help / _exit_code;
 * marvin_aplayout_cli.c) */
marvin_status_t marvin_aplayout_cmdline_parse(int argc, const char *const *argv, marvin_playout_cmdline_t *out, char *err,
                                              size_t err_cap);
const char *marvin_aplayout_help_text(void);
int marvin_aplayout_exit_code_of(const marvin_playout_status_t *st, int cancelled);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_APLAYOUT_H */
