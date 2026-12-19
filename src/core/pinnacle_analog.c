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
 * The SAA7113 video decoder's register values (input, standard, picture controls), pure: no device
 * access. The values come from the vendor driver MarvinAVS64.sys (docs/analog.md); our analog
 * images (acap / araw) program the decoder with them over our FX2 firmware's I2C
 * (MarvinFpgaTool fw-acap-capture; the app's analog modes later). The vendor Capture image's
 * capture path that used to live here was removed with the vendor images (2026-12-19).
 */

#include "pinnacle_analog.h"

#include <string.h>

/* --- standards and defaults --------------------------------------------- */

static const char *const std_names[] = {
    "PAL", "NTSC", "PAL-M", "PAL-N", "PAL-60", "NTSC-4.43", "NTSC-J", "SECAM",
};

const char *pinnacle_std_name(pinnacle_std_t std)
{
    return (unsigned)std < sizeof(std_names) / sizeof(std_names[0]) ? std_names[std] : "?";
}

int pinnacle_std_is_60hz(pinnacle_std_t std)
{
    return std == PINNACLE_STD_NTSC || std == PINNACLE_STD_PAL_M || std == PINNACLE_STD_PAL_60 ||
           std == PINNACLE_STD_NTSC_443 || std == PINNACLE_STD_NTSC_J;
}

void pinnacle_picture_defaults(pinnacle_picture_t *p)
{
    /* Neutral picture. The vendor's SAA7113 init table starts at contrast 0x47 and sharpness 1;
     * these are applied over it. */
    p->brightness = 0x80;
    p->contrast = 0x40;
    p->saturation = 0x40;
    p->hue = 0;
    p->sharpness = 2;
    p->fast_lock = 0;   /* VTR timing */
    /* The further options default to what the vendor's tables write. */
    p->video_agc = 1;
    p->video_gain = 0;
    p->white_peak = 0;
    p->chroma_agc = 1;
    p->chroma_gain = 36;
    p->force_colour = 0;
    p->chroma_bw = 1;
    p->colour_lock = 0;
    p->comb_filter = 0;
    p->luma_delay = 0;
    p->prefilter = 0;
    p->peaking_centre = 0;
}

void pinnacle_analog_config_defaults(pinnacle_analog_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->input = PINNACLE_INPUT_COMPOSITE;
    cfg->standard = PINNACLE_STD_PAL;
    pinnacle_picture_defaults(&cfg->picture);
}

/* --- SAA7113 ------------------------------------------------------------ */

typedef struct { uint8_t reg, val; } regval_t;

/* The vendor's init table (FUN_00025bc4), identical to the writes in the
 * trace. Register 0x10 is left to the standard tables. The VBI slicer
 * registers 0x41..0x57 are copied as-is. */
static const regval_t saa7113_init[] = {
    { 0x01, 0x08 }, { 0x02, 0xc0 }, { 0x03, 0x33 }, { 0x04, 0x00 }, { 0x05, 0x00 },
    { 0x06, 0xe9 }, { 0x07, 0x0d }, { 0x08, 0xb8 }, { 0x09, 0x01 }, { 0x0a, 0x80 },
    { 0x0b, 0x47 }, { 0x0c, 0x40 }, { 0x0d, 0x00 }, { 0x0e, 0x01 }, { 0x0f, 0x2a },
    { 0x11, 0x04 }, { 0x12, 0x02 }, { 0x13, 0x00 }, { 0x15, 0x00 }, { 0x16, 0x00 },
    { 0x17, 0x00 }, { 0x40, 0x02 }, { 0x41, 0x00 }, { 0x42, 0x00 }, { 0x43, 0x00 },
    { 0x44, 0x00 }, { 0x45, 0x00 }, { 0x46, 0x00 }, { 0x47, 0x00 }, { 0x48, 0x00 },
    { 0x49, 0x00 }, { 0x4a, 0x00 }, { 0x4b, 0x00 }, { 0x4c, 0x00 }, { 0x4d, 0x00 },
    { 0x4e, 0x00 }, { 0x4f, 0x00 }, { 0x50, 0x00 }, { 0x51, 0x00 }, { 0x52, 0x00 },
    { 0x53, 0x00 }, { 0x54, 0x00 }, { 0x55, 0xff }, { 0x56, 0xff }, { 0x57, 0xff },
    { 0x58, 0x00 }, { 0x59, 0x54 }, { 0x5a, 0x07 }, { 0x5b, 0x83 }, { 0x5e, 0x00 },
};

static uint8_t clamp_u8(int v, int lo, int hi)
{
    return (uint8_t)(v < lo ? lo : v > hi ? hi : v);
}

static int std_is_ntsc(pinnacle_std_t std)
{
    return std == PINNACLE_STD_NTSC || std == PINNACLE_STD_NTSC_443 || std == PINNACLE_STD_NTSC_J;
}

/* GAI1 / GAI2 (9 bits) for a fixed gain in dB * 10. The gain is linear in amplitude from
 * -3 dB (0) to +6 dB (511), 0 dB at 117 (Tables 31 and 32); one point per 0.5 dB, linear
 * in between. */
static unsigned video_gain_code(int db10)
{
    static const uint16_t code[19] = {
        0, 17, 34, 53, 73, 94, 117, 139, 164, 191, 219, 248, 280, 313, 348, 385, 425, 467, 511,
    };
    if (db10 <= -30) return code[0];
    if (db10 >= 60) return code[18];
    int i = (db10 + 30) / 5, rest = (db10 + 30) % 5;
    return code[i] + (unsigned)((code[i + 1] - code[i]) * rest + 2) / 5;
}

/* Reg 0x0e per standard, from the vendor's tables (FUN_00025fe8): bit 7 CDTO, bits 6:4 CSTD,
 * bit 3 DCCF, bit 2 FCTC, bits 1:0 CHBW. NTSC-J: the vendor wrote CSTD 100, which the
 * datasheet reserves ("do not use"); NTSC-Japan is CSTD 000 (NTSC M) with a level adjustment,
 * see reg 0x0a / 0x0b. */
static uint8_t saa_std_reg0e(pinnacle_std_t std)
{
    switch (std) {
    case PINNACLE_STD_NTSC:     return 0x89;
    case PINNACLE_STD_PAL_N:    return 0xad;
    case PINNACLE_STD_NTSC_443: return 0xad;
    case PINNACLE_STD_PAL_M:    return 0xbd;
    case PINNACLE_STD_PAL_60:   return 0x95;
    case PINNACLE_STD_NTSC_J:   return 0x8d;
    case PINNACLE_STD_SECAM:    return 0x50;
    default:                    return 0x81;   /* PAL */
    }
}

uint8_t pinnacle_saa7113_reg(const pinnacle_analog_config_t *cfg, uint8_t reg)
{
    const pinnacle_picture_t *p = &cfg->picture;
    pinnacle_std_t std = cfg->standard;
    int is60 = pinnacle_std_is_60hz(std), svideo = cfg->input == PINNACLE_INPUT_SVIDEO;
    switch (reg) {
    case 0x02:
        /* FUN_00039fd0: FUSE = 11 (amplifier and anti-alias on). Composite is AI11 (mode 0).
         * S-video is mode 9, Y on AI12 and C on AI22. The driver also knows modes 4 and 8 for
         * inputs that only other Marvin models wire up. */
        return svideo ? 0xc9 : 0xc0;
    case 0x03: {
        /* bit 6 HLNRS 0, bit 5 VBSL 1 (long vertical blanking), bit 4 WPOFF, bit 3 HOLDG 0,
         * bit 2 GAFIX, bits 1:0 GAI28 / GAI18 (the gains' 9th bit). With the AGC on this is
         * the vendor's 0x33 (white peak off). */
        uint8_t v = (uint8_t)(0x20 | (p->white_peak ? 0 : 0x10));
        if (p->video_agc)
            return v | 0x03;
        unsigned g = video_gain_code(p->video_gain);
        return (uint8_t)(v | 0x04 | ((g >> 8) ? 0x03 : 0));
    }
    case 0x04:
    case 0x05:
        return p->video_agc ? 0x00 : (uint8_t)(video_gain_code(p->video_gain) & 0xff);
    case 0x08: {
        /* bit7 AUFD (automatic field detection) on for Auto, off when a standard was chosen
         * (fixed_field_rate: without a signal the decoder then free-runs at that standard's field
         * rate; with AUFD on it falls back to 50 Hz); bit6 FSEL (60 Hz when AUFD is
         * off); bit5 FOET, forced odd/even toggle; bits 4:3 HTC, 01 = VTR timing (tape
         * sources; the vendor default) or, with fast_lock, 11 = fast locking (the vendor's VCR
         * mode off; for stable sources: on a worn tape it lost no fewer frames and gave more
         * line-to-line jitter, docs/analog.md "Worn tapes"). FOET is on, as in the vendor's
         * init table (0xb8, whose HTC bits its VCR-mode setter then changes, giving 0xa8): the
         * field ID toggles every field even when the decoder thinks the source is not
         * interlaced. Without it a worn tape whose sync makes the decoder drop INTL for a
         * moment loses a whole frame (presumably the FPGA waits for the field ID it expects);
         * with it, those frames come through (docs/analog.md, "Worn tapes"). */
        uint8_t v = (uint8_t)((cfg->fixed_field_rate ? 0 : 0x80) | 0x20 | (p->fast_lock ? 0x18 : 0x08));
        return is60 ? (uint8_t)(v | 0x40) : v;
    }
    case 0x09: {
        /* bit 7 BYPS: S-video bypasses the chroma trap so the luma keeps its full bandwidth;
         * bit 6 PREF; bits 5:4 BPSS, only with the trap active (the datasheet's note 1);
         * bits 1:0 APER. peaking_centre counts 4.1, 3.8, 2.9, 2.6 MHz; BPSS is 00 4.1,
         * 01 3.8, 10 2.6, 11 2.9. */
        static const uint8_t bpss[4] = { 0, 1, 3, 2 };
        return (uint8_t)((svideo ? 0x80 : 0) | (p->prefilter ? 0x40 : 0) |
                         (svideo ? 0 : bpss[p->peaking_centre & 3] << 4) | (p->sharpness & 3));
    }
    case 0x0a:
        /* NTSC-J (no 7.5 IRE setup): the datasheet's level adjustment, brightness 0x95 and
         * contrast 0x48 for 0x80 and 0x44, as offsets on the user's values */
        return clamp_u8(p->brightness + (std == PINNACLE_STD_NTSC_J ? 0x15 : 0), 0, 255);
    case 0x0b:
        return clamp_u8(p->contrast + (std == PINNACLE_STD_NTSC_J ? 4 : 0), 0, 127);
    case 0x0c:
        return clamp_u8(p->saturation, 0, 127);
    case 0x0d:
        return (uint8_t)(int8_t)(p->hue < -128 ? -128 : p->hue > 127 ? 127 : p->hue);
    case 0x0e: {
        uint8_t base = saa_std_reg0e(std);
        if (std == PINNACLE_STD_SECAM)
            return base;     /* SECAM keeps the vendor's chroma settings */
        uint8_t v = base & 0xf0;
        v |= p->colour_lock == 0 ? (base & 0x04) : p->colour_lock == 2 ? 0x04 : 0;
        v |= std_is_ntsc(std) ? (p->comb_filter ? 0 : 0x08) : (base & 0x08);
        v |= (uint8_t)(p->chroma_bw & 3);
        return v;
    }
    case 0x0f:
        /* bit 7 ACGC (1 = fixed gain CGAIN), bits 6:0 CGAIN. SECAM: the vendor's fixed 0x80. */
        if (std == PINNACLE_STD_SECAM)
            return 0x80;
        if (p->chroma_agc)
            return 0x2a;     /* the vendor's; CGAIN only counts with ACGC set */
        return (uint8_t)(0x80 | clamp_u8(p->chroma_gain, 0, 127));
    case 0x10:
        /* bits 7:6 OFTS: 00 (ITU 656 V flag, 288 lines) for 50 Hz, 01 (V from VREF, 240 lines)
         * for 60 Hz, as the vendor sets them; bits 2:0 YDEL, the luma delay */
        return (uint8_t)((is60 ? 0x40 : 0x00) | ((p->luma_delay < -4 ? -4 : p->luma_delay > 3 ? 3 : p->luma_delay) & 7));
    case 0x11:
        /* bit 3 OEYC, the pixel bus towards the FPGA (the vendor turns it on, FUN_0003a178);
         * bit 2 OERT; bit 0 COLO, colour forced on (no colour killer) */
        return (uint8_t)(0x0c | (p->force_colour ? 1 : 0));
    default:
        return 0;
    }
}

void pinnacle_analog_expand_line(uint8_t *dst, const uint8_t *src, size_t macropixels)
{
    /* Y0 U Y1 V -> Y0 U Y0 V  Y1 U Y1 V: each pixel twice, with its chroma. */
    for (size_t i = 0; i < macropixels; i++, src += 4, dst += 8) {
        uint8_t y0 = src[0], u = src[1], y1 = src[2], v = src[3];
        dst[0] = y0; dst[1] = u; dst[2] = y0; dst[3] = v;
        dst[4] = y1; dst[5] = u; dst[6] = y1; dst[7] = v;
    }
}

size_t pinnacle_analog_decoder_regs(const pinnacle_analog_config_t *cfg, uint8_t (*out)[2], size_t cap)
{
    /* the order of the analog bring-up: init table, standard (saa_apply_standard), input
     * (saa_apply_input), picture (saa_apply_picture) */
    static const uint8_t std_regs[] = { 0x0e, 0x0f, 0x10, 0x08 };
    static const uint8_t in_regs[] = { 0x02, 0x09 };
    static const uint8_t pic_regs[] = { 0x09, 0x08, 0x0a, 0x0b, 0x0c, 0x0d, 0x03, 0x04, 0x05,
                                        0x0e, 0x0f, 0x10, 0x11 };
    int is60 = pinnacle_std_is_60hz(cfg->standard);
    size_t n = 0;
#define PUT(r, v) do { if (n < cap) { out[n][0] = (uint8_t)(r); out[n][1] = (uint8_t)(v); } n++; } while (0)
    for (size_t i = 0; i < sizeof(saa7113_init) / sizeof(saa7113_init[0]); i++)
        PUT(saa7113_init[i].reg, saa7113_init[i].val);
    for (size_t i = 0; i < sizeof(std_regs); i++)
        PUT(std_regs[i], pinnacle_saa7113_reg(cfg, std_regs[i]));
    PUT(0x40, is60 ? 0x82 : 0x02);
    PUT(0x5a, is60 ? 0x0a : 0x07);
    for (size_t i = 0; i < sizeof(in_regs); i++)
        PUT(in_regs[i], pinnacle_saa7113_reg(cfg, in_regs[i]));
    for (size_t i = 0; i < sizeof(pic_regs); i++)
        PUT(pic_regs[i], pinnacle_saa7113_reg(cfg, pic_regs[i]));
#undef PUT
    return n;
}
