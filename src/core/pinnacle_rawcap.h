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

/* Raw ADC capture with our own FPGA design (fpga/rawcap, firmware/fpga-rawcap.bin): the SAA7113
 * in bypass mode (VIPB = 1) puts its ADC samples on the VPO bus, the design packs them and the
 * AC'97 audio into 512-byte packets on EP 0x82 (rawcap_stream.h). 700-USB class boards only
 * (the pin map is measured there: docs/handoff/fpga-own-design.md). */

#ifndef PINNACLE_RAWCAP_H
#define PINNACLE_RAWCAP_H

#include "pinnacle_analog.h"
#include "pinnacle_device.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PINNACLE_RAWCAP_BITSTREAM "fpga-rawcap.bin"
#define PINNACLE_RAWCAP_DESIGN_ID 0x52

typedef struct {
    pinnacle_analog_config_t analog;  /* input (composite: one ADC; S-Video: Y and C), standard,
                                       * AGC / gain (the analog front end still applies them) */
    int video;          /* 1: stream the ADC samples */
    int audio;          /* 1: AC'97 line-in audio in the same stream */
    int bits;           /* 8, 7 or 6 bits per sample */
    int round;          /* reduce by rounding to nearest instead of truncating */
    int decimate;       /* keep one byte of each LLC/2 pair (composite: the ADC runs at LLC/2) */
    int keep_second;    /* with decimate: keep the pair's second byte */
    int test_pattern;   /* the design sends a counter (LLC rate) instead of VPO */
    int adc_lsb;        /* SAA7113 ADLSB: the ADCs' 8 low bits instead of the 8 high bits */
    int fifo_reg;       /* design register 04 (FX2 flag select / polarities), 0 = FLAGB active-high */
    int free_run;       /* SAA7113 0x08 HPLL = 1: horizontal PLL open, so LLC runs at its nominal
                         * rate from the decoder's crystal instead of following the input's lines */
    int saa_extra_n;    /* extra SAA7113 register writes after the setup, for experiments */
    uint8_t saa_extra[16][2];
} pinnacle_rawcap_config_t;

/* SAA7113 register 0x08 for cfg: the analog setting, with HPLL (bit 2) set for free_run. */
uint8_t pinnacle_rawcap_saa_reg08(const pinnacle_rawcap_config_t *cfg);

typedef struct {
    pinnacle_device_t *dev;
    pinnacle_rawcap_config_t cfg;
    int started;
} pinnacle_rawcap_t;

typedef struct {
    uint8_t status;        /* design register 05 */
    int llc_alive, bitclk_alive, codec_ready;
    uint32_t dropped_pairs, packets;
    unsigned fifo_words;   /* video fifo fill, 18-bit words */
    uint8_t decoder_status; /* SAA7113 0x1f */
} pinnacle_rawcap_status_t;

void pinnacle_rawcap_config_defaults(pinnacle_rawcap_config_t *cfg);

/* Design register 03 for cfg. */
uint8_t pinnacle_rawcap_format_reg(const pinnacle_rawcap_config_t *cfg);

/* Bring-up: power-up if cold, load the bitstream, alt 3, check the design's id, the decoder in
 * bypass mode, codec reset and set-up (when cfg->audio). Streaming does not start yet. */
pinnacle_status_t pinnacle_rawcap_open(pinnacle_rawcap_t *r, pinnacle_device_t *dev,
                                       const char *bitstream_path, const pinnacle_rawcap_config_t *cfg);

/* FX2 FIFO reset, format, then the stream enables. */
pinnacle_status_t pinnacle_rawcap_start(pinnacle_rawcap_t *r);
pinnacle_status_t pinnacle_rawcap_stop(pinnacle_rawcap_t *r);

pinnacle_status_t pinnacle_rawcap_get_status(pinnacle_rawcap_t *r, pinnacle_rawcap_status_t *st);

/* Live front-end changes while streaming: the SAA7113's video gain (regs 0x03-0x05; agc 0 = the
 * fixed db10, -30..60) and the codec's line-in gain (dB x 10, as pinnacle_analog_set_audio_gain). */
pinnacle_status_t pinnacle_rawcap_set_video_gain(pinnacle_rawcap_t *r, int agc, int db10);
pinnacle_status_t pinnacle_rawcap_set_audio_gain(pinnacle_rawcap_t *r, int32_t db_tenths);

pinnacle_status_t pinnacle_rawcap_ac97_write(pinnacle_rawcap_t *r, uint8_t reg, uint16_t val);
pinnacle_status_t pinnacle_rawcap_ac97_read(pinnacle_rawcap_t *r, uint8_t reg, uint16_t *val);

/* Called from the read loop's thread with whole 512-byte packets (len a multiple of 512).
 * Return nonzero to stop. Keep it short: the transfer is resubmitted after it returns. */
typedef int (*pinnacle_rawcap_data_cb)(void *user, const uint8_t *data, size_t len);

/* Reads EP 0x82 with transfers queued transfers of transfer_bytes (multiple of 512) until the
 * callback or *stop asks to stop or a transfer fails. */
pinnacle_status_t pinnacle_rawcap_read_loop(pinnacle_rawcap_t *r, unsigned transfers,
                                            unsigned transfer_bytes, pinnacle_rawcap_data_cb cb,
                                            void *user, volatile int *stop);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_RAWCAP_H */
