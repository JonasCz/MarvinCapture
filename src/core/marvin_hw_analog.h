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
 * The SAA7113 analog video decoder: inputs, colour standards, picture controls and the register
 * values they give (pure; no device access). Used by our analog images' set-up (acap / araw) and
 * by the session's controls. The vendor Capture image's capture path was removed (2026-12-19).
 */

#ifndef MARVIN_HW_ANALOG_H
#define MARVIN_HW_ANALOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MARVIN_HW_INPUT_COMPOSITE = 0,
    MARVIN_HW_INPUT_SVIDEO,
} marvin_hw_input_t;

/* Colour standards the SAA7113 tables in the vendor driver cover. */
typedef enum {
    MARVIN_HW_STD_PAL = 0,   /* B/G/D/H/I, 625/50 */
    MARVIN_HW_STD_NTSC,      /* M, 525/60 */
    MARVIN_HW_STD_PAL_M,
    MARVIN_HW_STD_PAL_N,
    MARVIN_HW_STD_PAL_60,
    MARVIN_HW_STD_NTSC_443,
    MARVIN_HW_STD_NTSC_J,
    MARVIN_HW_STD_SECAM,
} marvin_hw_std_t;

const char *marvin_hw_std_name(marvin_hw_std_t std);
int marvin_hw_std_is_60hz(marvin_hw_std_t std);

/* Picture controls, in SAA7113 register units. */
typedef struct {
    int brightness;   /* reg 0x0a, 0..255, 128 = neutral */
    int contrast;     /* reg 0x0b, 0..127, 64 = 1.0 */
    int saturation;   /* reg 0x0c, 0..127, 64 = 1.0 */
    int hue;          /* reg 0x0d, -128..127; NTSC only (the chip ignores it for PAL/SECAM) */
    int sharpness;    /* reg 0x09 aperture factor, 0..3 */
    int fast_lock;    /* reg 0x08 HTC: 0 = VTR timing (tapes, the default), 1 = fast locking (TV) */
    /* The decoder's further options (marvin_api.h's MARVIN_CTL_VIDEO_AGC ... MARVIN_CTL_PEAKING_CENTRE). */
    int video_agc;    /* reg 0x03 GAFIX: 1 = automatic gain (default), 0 = video_gain */
    int video_gain;   /* regs 0x03/0x04/0x05 GAI1, GAI2: fixed gain in dB * 10, -30..60 */
    int white_peak;   /* reg 0x03 WPOFF inverted: the AGC's white peak limiter; 0 = off (default) */
    int chroma_agc;   /* reg 0x0f ACGC inverted: 1 = automatic colour gain (default) */
    int chroma_gain;  /* reg 0x0f CGAIN, 0..127 (0.5 .. 7.5; 36 = nominal 1.125) */
    int force_colour; /* reg 0x11 COLO: 1 = colour killer off */
    int chroma_bw;    /* reg 0x0e CHBW: 0 narrow, 1 nominal (default), 2 medium, 3 wide */
    int colour_lock;  /* reg 0x0e FCTC: 0 = the standard's (default), 1 = nominal, 2 = fast */
    int comb_filter;  /* reg 0x0e DCCF inverted, NTSC only: 1 = chroma comb filter on; 0 (default) */
    int luma_delay;   /* reg 0x10 YDEL, -4..3 pixels */
    int prefilter;    /* reg 0x09 PREF: 1 = luma prefilter on; 0 (default) */
    int peaking_centre; /* reg 0x09 BPSS: 0 = 4.1 MHz (default), 1 = 3.8, 2 = 2.9, 3 = 2.6; composite only */
} marvin_hw_picture_t;

void marvin_hw_picture_defaults(marvin_hw_picture_t *p);

typedef struct {
    marvin_hw_input_t input;
    marvin_hw_std_t standard;
    int fixed_field_rate;   /* reg 0x08 AUFD off, FSEL from the standard: a chosen standard (not
                             * Auto) free-runs at its own field rate without a signal */
    marvin_hw_picture_t picture;
} marvin_hw_analog_config_t;

void marvin_hw_analog_config_defaults(marvin_hw_analog_config_t *cfg);

/* The value the SAA7113's register reg gets for cfg (input, standard, picture), for the
 * registers the driver sets from them: 0x02, 0x03-0x05, 0x08-0x11. 0 for any other. */
uint8_t marvin_hw_saa7113_reg(const marvin_hw_analog_config_t *cfg, uint8_t reg);

typedef struct {
    uint8_t raw;        /* SAA7113 status byte, reg 0x1f */
    int locked;         /* horizontal PLL locked: a signal is present */
    int is_60hz;        /* the decoder sees a 60 Hz field rate */
    int interlaced;
    int colour;         /* the chroma loop holds too, with the colour system set (RDCAP) */
    int sw_std;         /* the software decoder: the standard it decodes now (marvin_hw_std_t; its own
                         * detection with Auto), -1 = not known (no picture yet, the hardware decoder) */
} marvin_hw_analog_status_t;

/* The register writes of marvin_hw_analog_decoder_setup after its chip reset, in order, as
 * (register, value) pairs: for a host whose I2C goes another way (our FX2 firmware's I2C op,
 * MarvinFpgaTool fw-acap-capture). Writes at most cap pairs; returns the number of pairs
 * (<= MARVIN_HW_SAA7113_SETUP_MAX). */
#define MARVIN_HW_SAA7113_SETUP_MAX 80
size_t marvin_hw_analog_decoder_regs(const marvin_hw_analog_config_t *cfg, uint8_t (*out)[2], size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_ANALOG_H */
