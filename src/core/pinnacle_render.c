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
 * Analog playout. The sequence and register values are the vendor driver's
 * (MarvinAVS64.sys render pins; docs/handoff/analog-playout-re.md has the
 * function map), the encoder options beyond the vendor's from the ADV7174/7179
 * datasheet (docs/handoff/adv717x-reference.md).
 */

#include "pinnacle_render.h"
#include "pinnacle_winusb.h"
#include "pinnacle_cfg.h"
#include "pin_log.h"
#include "pin_thread_boost.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#endif

#define BLOCK_ADDR 0xf0

/* FPGA block registers (I2C 0xf0), render design */
#define BLK_FORMAT   0x00
#define BLK_CONTROL  0x01
#define BLK_AC97_REG 0x02
#define BLK_AC97_LO  0x03
#define BLK_AC97_HI  0x04
#define BLK_AC97_CMD 0x05   /* bit0 write, bit1 busy, bit2 codec ready, bit7 audio on */

#define CTL_RUN        0x01
#define CTL_VIDEO      0x02
#define CTL_AUDIO      0x04
#define CTL_TIME_RESET 0x08 /* pulse at run: the device time restarts */
#define CTL_FMT_RESET  0x10 /* pulse before reg 0 is written */
#define CTL_AC97_LINK  0x20
#define CTL_BUSY       0x80

/* ADV717x registers */
#define MR0 0x00
#define MR1 0x01
#define MR2 0x02
#define MR3 0x03
#define MR4 0x04
#define TR0 0x07
#define TR1 0x08
#define FSC0 0x09
#define SCPH 0x0d
#define CW0 0x16
#define CW1 0x17
#define CW2 0x18

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static double now_ms(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
#endif
}

int pinnacle_render_supported(uint16_t pid)
{
    /* FUN_0001c738: render pins for every PID but 0213/0223; 0211 and 020b have other
     * encoders and packings we do not implement. The model table says which units that is. */
    return pinnacle_model_can_output(pid, PINNACLE_OUT_ANALOG);
}

/* --- configuration (pure) ------------------------------------------------- */

void pinnacle_render_config_defaults(pinnacle_render_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->standard = PINNACLE_STD_PAL;
    c->width = 720;
    c->height = 576;
    c->output = PINNACLE_RENDER_OUT_BOTH;
    c->pedestal = -1;
    c->luma_filter = -1;
    c->wss = -1;
    c->cgms = -1;
    c->audio_rate = 48000;
}

static int std_525(pinnacle_std_t s)
{
    return pinnacle_std_is_60hz(s);
}

const char *pinnacle_render_config_check(const pinnacle_render_config_t *c)
{
    if (c->standard == PINNACLE_STD_SECAM)
        return "the encoder cannot make SECAM";
    if ((unsigned)c->standard > PINNACLE_STD_SECAM)
        return "unknown video standard";
    switch (c->width) {
    case 720: case 704: case 480: case 360: case 352: break;
    default: return "the frame width must be 720, 704, 480, 360 or 352";
    }
    if (c->half_width && c->width != 720 && c->width != 704)
        return "--half-width needs a 720 or 704 wide picture";
    unsigned full = std_525(c->standard) ? 480 : 576;
    if (c->height != full && c->height != full / 2)
        return std_525(c->standard) ? "a 525-line standard takes frames 480 (or 240) lines high"
                                    : "a 625-line standard takes frames 576 (or 288) lines high";
    if (c->audio_rate != 32000 && c->audio_rate != 44100 && c->audio_rate != 48000)
        return "the audio rate must be 32000, 44100 or 48000 Hz";
    if (c->luma_filter < -1 || c->luma_filter > 6)
        return "luma filter out of range";
    if (c->chroma_filter < 0 || c->chroma_filter > 6 || c->chroma_filter == 4)
        return "chroma filter out of range";
    if (c->luma_delay < 0 || c->luma_delay > 3)
        return "luma delay out of range (0..3)";
    if (c->sch_phase < 0 || c->sch_phase > 255)
        return "subcarrier phase out of range (0..255)";
    if (c->wss >= 0 && (c->wss > 0x3fff || std_525(c->standard)))
        return "WSS is 14 bits and only for 625-line standards";
    if (c->cgms >= 0 && (c->cgms > 0x3fff || !std_525(c->standard)))
        return "CGMS-A is 14 bits and only for 525-line standards";
    if (c->audio_volume < -1 || c->audio_volume > 31)
        return "audio volume out of range (0..31 steps of 1.5 dB attenuation, -1 mute)";
    return NULL;
}

/* The vendor's subcarrier table (FUN_00027d2c), FSC0 first. NTSC uses the datasheet's
 * 0x21F07C1E (the vendor writes ...16, the chip's reset value: 0.4 Hz off). */
static uint32_t std_fsc(pinnacle_std_t s)
{
    switch (s) {
    case PINNACLE_STD_NTSC:
    case PINNACLE_STD_NTSC_J: return 0x21F07C1Eu;
    case PINNACLE_STD_NTSC_443: return 0x2A098AC6u;
    case PINNACLE_STD_PAL_M: return 0x21E6EFA3u;
    case PINNACLE_STD_PAL_N: return 0x21F69446u;
    default: return 0x2A098ACBu;   /* PAL B/D/G/H/I, PAL-60 */
    }
}

void pinnacle_adv717x_regs(const pinnacle_render_config_t *c, uint8_t r[PINNACLE_ADV717X_REGS])
{
    memset(r, 0, PINNACLE_ADV717X_REGS);
    pinnacle_std_t s = c->standard;
    int is525 = std_525(s);

    /* MR0: standard bits (vendor: NTSC 0, PAL 1, PAL-M 2; PAL-60 and NTSC-4.43 are 525-line
     * timing with a 4.43 subcarrier, standard bits 0 as the datasheet's PAL-60 table) */
    uint8_t stdbits = s == PINNACLE_STD_PAL_M ? 2 : is525 ? 0 : 1;
    int lf = c->luma_filter >= 0 ? c->luma_filter : (stdbits == 1 || s == PINNACLE_STD_PAL_60) ? 1 : 0;
    r[MR0] = (uint8_t)(stdbits | (lf << 2) | (c->chroma_filter << 5));

    /* MR1: MR14 must be 1. DACs: A = Y (or CVBS / G), B = CVBS (or B / Pb), C = C (or R / Pr) */
    uint8_t mr1 = 0x10;
    if (c->progressive)
        mr1 |= 0x01;
    if (c->mute) {
        mr1 |= 0x08 | 0x20 | 0x40;
    } else if (c->output == PINNACLE_RENDER_OUT_COMPOSITE) {
        mr1 |= 0x08 | 0x40;       /* C and A (Y) off */
    } else if (c->output == PINNACLE_RENDER_OUT_SVIDEO) {
        mr1 |= 0x20;              /* B (CVBS) off */
    }
    if (c->colour_bars)
        mr1 |= 0x80;
    r[MR1] = mr1;

    r[MR2] = (uint8_t)((c->active_line_702 ? 0x08 : 0) | (c->colour_kill ? 0x10 : 0) |
                       (c->burst_kill ? 0x20 : 0) | (c->low_power ? 0x40 : 0));

    /* MR3: DAC A = Y (MR33) for composite + S-video and YPbPr; G for RGB */
    r[MR3] = (uint8_t)(0x08 | (c->black_for_zero ? 0x80 : 0));

    int ped = c->pedestal >= 0 ? c->pedestal
                               : (s == PINNACLE_STD_NTSC || s == PINNACLE_STD_PAL_N);
    uint8_t mr4 = (uint8_t)((ped ? 0x10 : 0) | (c->active_video_filter ? 0x20 : 0) |
                            (c->sleep ? 0x40 : 0));
    if (c->output == PINNACLE_RENDER_OUT_RGB)
        mr4 |= 0x01 | 0x04;       /* RGB, sync on all three */
    else if (c->output == PINNACLE_RENDER_OUT_YPBPR)
        mr4 |= 0x03;
    r[MR4] = mr4;

    /* TR0: subordinate mode 0 (656 codes from the FPGA), BLANK input enabled (the vendor
     * clears TR03 at render start), luma delay */
    r[TR0] = (uint8_t)(0x08 | c->luma_delay << 4); /* the vendor's prepare leaves TR03 set */
    /* Colour bars: the vendor only sets MR17 and stays in subordinate mode (the datasheet says
     * the part switches to main timing itself while the bars are on). */
    r[TR1] = 0;

    uint32_t fsc = std_fsc(s);
    r[FSC0] = (uint8_t)fsc;
    r[FSC0 + 1] = (uint8_t)(fsc >> 8);
    r[FSC0 + 2] = (uint8_t)(fsc >> 16);
    r[FSC0 + 3] = (uint8_t)(fsc >> 24);
    r[SCPH] = (uint8_t)c->sch_phase;

    if (c->wss >= 0 && !is525) {
        r[CW0] = 0x80;
        r[CW1] = (uint8_t)((c->wss >> 8) & 0x3f);   /* W8..W13 */
        r[CW2] = (uint8_t)c->wss;                   /* W0..W7 */
    } else if (c->cgms >= 0 && is525) {
        r[CW0] = 0x10 | 0x20 | 0x40;                /* CRC by the encoder, both fields */
        r[CW1] = (uint8_t)((c->cgms >> 8) & 0x3f);  /* C8..C13 */
        r[CW2] = (uint8_t)c->cgms;                  /* C0..C7 */
    }
}

/* The width of the lines on the USB: the picture's, or half of it. */
static unsigned wire_width(const pinnacle_render_config_t *c)
{
    return c->half_width ? c->width / 2 : c->width;
}

uint8_t pinnacle_render_format_reg(const pinnacle_render_config_t *c)
{
    uint8_t v;
    switch (wire_width(c)) {
    case 704: v = 0x80; break;
    case 480: v = 0x04; break;
    case 360: v = 0x02; break;
    case 352: v = 0x82; break;
    default: v = 0x00; break;
    }
    unsigned full = std_525(c->standard) ? 480 : 576;
    if (c->height <= full / 2)
        v |= 0x08;
    /* FUN_0001aec4: 0x20 when Field1First is clear, i.e. the odd lines go first */
    if (c->bottom_field_first)
        v |= 0x20;
    if (std_525(c->standard))
        v |= 0x40;
    return v;
}

size_t pinnacle_render_frame_bytes(const pinnacle_render_config_t *c)
{
    unsigned full = std_525(c->standard) ? 480 : 576;
    unsigned lines = c->height <= full / 2 ? 2 * c->height : c->height;
    return (size_t)wire_width(c) * lines * 2 + PINNACLE_RENDER_FRAME_OVERHEAD;
}

void pinnacle_render_halve_line(uint8_t *dst, const uint8_t *src, size_t pairs)
{
    for (size_t i = 0; i < pairs; i++, src += 8, dst += 4) {
        uint8_t y0 = src[0], u = src[1], y2 = src[4], v = src[3];
        dst[0] = y0; dst[1] = u; dst[2] = y2; dst[3] = v;
    }
}

/* One line of the picture onto the wire, whole or with every second pixel dropped. */
static uint8_t *put_line(const pinnacle_render_config_t *c, uint8_t *p, const uint8_t *line,
                         size_t stride)
{
    if (c->half_width) {
        pinnacle_render_halve_line(p, line, stride / 8);
        return p + stride / 2;
    }
    memcpy(p, line, stride);
    return p + stride;
}

void pinnacle_render_pack_frame(const pinnacle_render_config_t *c, const uint8_t *yuyv,
                                uint16_t counter, uint8_t *out)
{
    size_t stride = (size_t)c->width * 2;
    unsigned full = std_525(c->standard) ? 480 : 576;
    uint8_t *p = out;
    *p++ = 0xff;
    *p++ = 0x00;
    *p++ = (uint8_t)counter;
    *p++ = (uint8_t)(counter >> 8);
    if (c->height <= full / 2) {
        for (unsigned f = 0; f < 2; f++)
            for (unsigned y = 0; y < c->height; y++)
                p = put_line(c, p, yuyv + y * stride, stride);
    } else {
        unsigned first = c->bottom_field_first ? 1 : 0;
        for (unsigned f = 0; f < 2; f++)
            for (unsigned y = (first + f) & 1; y < c->height; y += 2)
                p = put_line(c, p, yuyv + y * stride, stride);
    }
    *p++ = 0xaa;
    *p++ = 0x55;
    *p++ = 0xaa;
    *p++ = 0x55;
}

unsigned pinnacle_render_audio_samples(const pinnacle_render_config_t *c, uint64_t n)
{
    uint64_t num = std_525(c->standard) ? 30000 : 25, den = std_525(c->standard) ? 1001 : 1;
    uint64_t r = c->audio_rate;
    return (unsigned)((n + 1) * r * den / num - n * r * den / num);
}

/* --- audio clock tracking --------------------------------------------------- */

void pinnacle_render_sync_init(pinnacle_render_sync_t *s)
{
    memset(s, 0, sizeof(*s));
}

void pinnacle_render_sync_observe(pinnacle_render_sync_t *s, double t, long long v_queued,
                                  long long a_queued)
{
    double d = (double)(v_queued - a_queued + s->net);
    if (!s->have) {
        s->have = 1;
        s->t_first = s->t_last = t;
        s->d_last = d;
        return;
    }
    double dt = t - s->t_last;
    if (dt < 0)
        dt = 0;
    double age = t - s->t_first;
    if (s->phase == 0 && age >= PINNACLE_RENDER_SYNC_SETTLE_S) {
        s->phase = 1;
        dt = 0;   /* the reference starts now */
    }
    if (s->phase == 1) {
        s->ref_sum += s->d_last * dt;
        s->ref_time += dt;
        if (age >= PINNACLE_RENDER_SYNC_SETTLE_S + PINNACLE_RENDER_SYNC_REF_S && s->ref_time > 0) {
            s->d0 = s->ref_sum / s->ref_time;
            s->avg = s->d0;
            s->phase = 2;
        }
    } else if (s->phase == 2 && dt > 0) {
        s->avg += dt / (PINNACLE_RENDER_SYNC_TAU_S + dt) * (s->d_last - s->avg);
    }
    s->t_last = t;
    s->d_last = d;
}

int pinnacle_render_sync_step(pinnacle_render_sync_t *s, unsigned max_step)
{
    if (s->phase != 2)
        return 0;
    double want = s->avg - s->d0;
    long long target = (long long)(want < 0 ? want - 0.5 : want + 0.5);
    long long diff = target - s->net;
    if (diff > (long long)max_step)
        diff = max_step;
    if (diff < -(long long)max_step)
        diff = -(long long)max_step;
    s->net += diff;   /* the audio queue grows by diff as well: D stays as it is */
    return (int)diff;
}

double pinnacle_render_sync_ppm(const pinnacle_render_sync_t *s, double t, unsigned rate)
{
    /* the reference is D at the middle of its window; the average lags by its time constant */
    double span = t - PINNACLE_RENDER_SYNC_TAU_S -
                  (s->t_first + PINNACLE_RENDER_SYNC_SETTLE_S + PINNACLE_RENDER_SYNC_REF_S / 2);
    if (s->phase != 2 || span < 60 || !rate)
        return 0;
    return (s->avg - s->d0) / (span * rate) * 1e6;
}

unsigned pinnacle_render_adjust_audio(int16_t *dst, const int16_t *src, unsigned n, int delta)
{
    if (n < 2 || delta == 0) {
        memmove(dst, src, (size_t)n * 4);
        return n;
    }
    unsigned m = n / 2;   /* the change goes between frames m-1 and m */
    if (delta > 0) {
        memmove(dst, src, (size_t)m * 4);
        for (int ch = 0; ch < 2; ch++)
            dst[2 * m + ch] = (int16_t)(((int)src[2 * (m - 1) + ch] + src[2 * m + ch]) / 2);
        memmove(dst + 2 * (m + 1), src + 2 * m, (size_t)(n - m) * 4);
        return n + 1;
    }
    memmove(dst, src, (size_t)(m - 1) * 4);
    for (int ch = 0; ch < 2; ch++)
        dst[2 * (m - 1) + ch] = (int16_t)(((int)src[2 * (m - 1) + ch] + src[2 * m + ch]) / 2);
    memmove(dst + 2 * m, src + 2 * (m + 1), (size_t)(n - m - 1) * 4);
    return n - 1;
}

/* --- device access --------------------------------------------------------- */

static pinnacle_status_t blk_write(pinnacle_render_t *r, uint8_t reg, uint8_t val)
{
    pinnacle_status_t st = pinnacle_i2c_write(r->dev, BLOCK_ADDR, reg, val);
    if (st == PINNACLE_OK)
        r->fpga[reg & 15] = val;
    return st;
}

static pinnacle_status_t blk_update(pinnacle_render_t *r, uint8_t reg, uint8_t mask, uint8_t val)
{
    return blk_write(r, reg, (uint8_t)((r->fpga[reg & 15] & ~mask) | val));
}

/* Writes then drops a bit in the shadow only (FUN_0001c188 / FUN_0001c0e0): the next
 * write of the register clears it. */
static pinnacle_status_t blk_pulse(pinnacle_render_t *r, uint8_t reg, uint8_t bit)
{
    pinnacle_status_t st = blk_write(r, reg, (uint8_t)(r->fpga[reg & 15] | bit));
    r->fpga[reg & 15] &= (uint8_t)~bit;
    return st;
}

static pinnacle_status_t ac97_write(pinnacle_render_t *r, uint8_t reg, uint16_t val)
{
    pinnacle_status_t st = blk_write(r, BLK_AC97_REG, reg);
    if (st == PINNACLE_OK)
        st = blk_write(r, BLK_AC97_LO, (uint8_t)val);
    if (st == PINNACLE_OK)
        st = blk_write(r, BLK_AC97_HI, (uint8_t)(val >> 8));
    if (st == PINNACLE_OK)
        st = blk_update(r, BLK_AC97_CMD, 0, 0x03);
    for (int i = 0; st == PINNACLE_OK && i < 10; i++) {
        uint8_t v = 0;
        st = pinnacle_i2c_read(r->dev, BLOCK_ADDR, BLK_AC97_CMD, &v);
        if (st == PINNACLE_OK && !(v & 0x02))
            return PINNACLE_OK;
    }
    return st == PINNACLE_OK ? PINNACLE_ERR_NOT_READY : st;
}

/* Several bytes from sub on (the config channel's "01 a n sub data..", n = 1 + count). */
static pinnacle_status_t i2c_write_n(pinnacle_device_t *dev, uint8_t addr, uint8_t sub,
                                     const uint8_t *data, int count)
{
    uint8_t req[40], reply[64];
    int n = 0;
    if (count < 1 || count > 32)
        return PINNACLE_ERR_USB_TRANSFER;
    req[0] = 0x01;
    req[1] = addr;
    req[2] = (uint8_t)(count + 1);
    req[3] = sub;
    memcpy(req + 4, data, (size_t)count);
    pinnacle_status_t st = pinnacle_cfg_xfer(dev, req, 4 + count, reply, sizeof(reply), &n);
    if (st != PINNACLE_OK)
        return st;
    if (n < 2 || reply[1] != 0x01) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: I2C write %02x.%02x (%d bytes) not acknowledged\n",
                 addr, sub, count);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    return PINNACLE_OK;
}

static pinnacle_status_t enc_write(pinnacle_render_t *r, uint8_t reg, uint8_t val)
{
    pinnacle_status_t st = pinnacle_i2c_write(r->dev, PINNACLE_ENCODER_ADDR, reg, val);
    if (st == PINNACLE_OK)
        r->enc[reg] = val;
    return st;
}

/* The whole register image, in the datasheet's order: MR0..MR4, TR1, the subcarrier as one
 * burst, phase, VBI data, then TR0 with the timing reset toggled (TR07 0 -> 1 -> 0). Only
 * registers that changed are written unless force. */
static pinnacle_status_t enc_program(pinnacle_render_t *r, const uint8_t *img, int force)
{
    pinnacle_status_t st = PINNACLE_OK;
    int timing = force || img[TR0] != r->enc[TR0] || img[MR0] != r->enc[MR0] ||
                 (img[MR1] & 0x01) != (r->enc[MR1] & 0x01);
    for (uint8_t reg = MR0; reg <= MR4 && st == PINNACLE_OK; reg++)
        if (force || img[reg] != r->enc[reg])
            st = enc_write(r, reg, img[reg]);
    if (st == PINNACLE_OK && (force || img[TR1] != r->enc[TR1]))
        st = enc_write(r, TR1, img[TR1]);
    if (st == PINNACLE_OK && (force || memcmp(img + FSC0, r->enc + FSC0, 4))) {
        st = i2c_write_n(r->dev, PINNACLE_ENCODER_ADDR, FSC0, img + FSC0, 4);
        if (st == PINNACLE_OK)
            memcpy(r->enc + FSC0, img + FSC0, 4);
    }
    for (uint8_t reg = SCPH; reg <= CW2 && st == PINNACLE_OK; reg++)
        if (force || img[reg] != r->enc[reg])
            st = enc_write(r, reg, img[reg]);
    if (st == PINNACLE_OK && (force || timing))
        st = enc_write(r, TR0, img[TR0]);   /* the vendor never toggles TR07 */
    return st;
}

/* The power-up the vendor sends before a cold device's first bitstream (the start of
 * pinnacle_analog.c's power_up(), without the decoder init: the decoder is not used here). */
static pinnacle_status_t power_up(pinnacle_device_t *dev)
{
    uint8_t v = 0;
    pinnacle_status_t st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM, 0) != 0)
        return PINNACLE_ERR_USB_TRANSFER;
    if ((st = pinnacle_cfg_op(dev, 0x07, 0x00, &v)) != PINNACLE_OK)
        return st;
    if (!dev->model || dev->model->cr_config) {
        if ((st = pinnacle_cfg_op(dev, 0x0c, 0x01, &v)) != PINNACLE_OK)
            return st;
        sleep_ms(1250);
    }
    if ((st = pinnacle_cfg_chip_reset(dev, 0x00)) != PINNACLE_OK)
        return st;
    return pinnacle_cfg_chip_reset(dev, BLOCK_ADDR);
}

static uint16_t ac97_master(int vol)
{
    if (vol < 0)
        return 0x8000;
    return (uint16_t)((vol << 8) | vol);
}

/* FUN_0002e5dc + mode 2 (FUN_0002e964): the vendor's codec set-up, then playback mode
 * (line in muted, reg 0x20 = 0x8000), the rate, PCM out at 0 dB and the master volume.
 * GUESS: the vendor leaves PCM out (0x18) muted from the init and no writer of it was found;
 * we unmute it. */
static pinnacle_status_t ac97_setup(pinnacle_render_t *r)
{
    pinnacle_status_t st = blk_update(r, BLK_CONTROL, CTL_AC97_LINK, CTL_AC97_LINK);
    if (st != PINNACLE_OK)
        return st;
    sleep_ms(10);
    int ready = 0;
    for (int i = 0; i < 50 && !ready; i++) {
        uint8_t v = 0;
        /* reg 5 bit 2 clears once the codec is ready (the vendor's init gives up while it is set) */
        if (pinnacle_i2c_read(r->dev, BLOCK_ADDR, BLK_AC97_CMD, &v) == PINNACLE_OK && !(v & 0x04))
            ready = 1;
        else
            sleep_ms(2);
    }
    if (!ready)
        pin_logf(PIN_LOG_WARN, "pinnacle: render: the AC'97 codec does not report ready\n");
    const struct { uint8_t reg; uint16_t val; } t[] = {
        { 0x04, 0x8000 },   /* headphone / aux out: mute */
        { 0x06, 0x8000 },   /* mono out: mute */
        { 0x0a, 0x8000 },   /* PC beep: mute */
        { 0x1a, 0x0505 },   /* record select: stereo mix */
        { 0x1c, 0x0000 },
        { 0x2a, 0x0001 },   /* variable rate audio on */
        { 0x10, 0x8808 },   /* line in: mute (playback mode) */
        { 0x20, 0x8000 },
        { 0x2c, (uint16_t)r->cfg.audio_rate },
        { 0x32, (uint16_t)r->cfg.audio_rate },
        { 0x18, 0x0808 },   /* PCM out 0 dB */
        { 0x02, ac97_master(r->cfg.audio_volume) },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if ((st = ac97_write(r, t[i].reg, t[i].val)) != PINNACLE_OK) {
            pin_logf(PIN_LOG_ERROR, "pinnacle: render: AC'97 write %02x failed\n", t[i].reg);
            return st;
        }
    return PINNACLE_OK;
}

/* The device time ("09": echo, then u64 LE microseconds), or -1. */
static long long dev_time_us(pinnacle_render_t *r)
{
    uint8_t req[2] = { 0x09, 0x00 }, rep[16];
    int rn = 0;
    if (pinnacle_cfg_xfer(r->dev, req, 2, rep, sizeof(rep), &rn) != PINNACLE_OK || rn < 9)
        return -1;
    unsigned long long t = 0;
    for (int i = 8; i >= 1; i--)
        t = (t << 8) | rep[i];
    return (long long)t;
}

/* Debug: the FPGA block's registers 0..7 and the device time. */
static void dbg_state(pinnacle_render_t *r, const char *when)
{
    char line[160];
    int n = 0;
    for (uint8_t reg = 0; reg < 8; reg++) {
        uint8_t v = 0;
        if (pinnacle_i2c_read(r->dev, BLOCK_ADDR, reg, &v) == PINNACLE_OK)
            n += snprintf(line + n, sizeof(line) - n, " %02x", v);
        else
            n += snprintf(line + n, sizeof(line) - n, " --");
    }
    pin_logf(PIN_LOG_DEBUG, "pinnacle: render %s: block regs%s, device time %lld us\n", when, line,
             dev_time_us(r));
}

pinnacle_status_t pinnacle_render_open(pinnacle_render_t *r, pinnacle_device_t *dev,
                                       const char *render_bitstream_path,
                                       const pinnacle_render_config_t *cfg)
{
    memset(r, 0, sizeof(*r));
    r->dev = dev;
    if (cfg)
        r->cfg = *cfg;
    else
        pinnacle_render_config_defaults(&r->cfg);
    const char *bad = pinnacle_render_config_check(&r->cfg);
    if (bad) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: render: %s\n", bad);
        return PINNACLE_ERR_NOT_READY;
    }
    if (dev->model && !pinnacle_render_supported(dev->model->pid)) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: the %s has no analog output\n", dev->model->name);
        return PINNACLE_ERR_NOT_READY;
    }

    pinnacle_progress(dev, "Checking the device", -1);
    pinnacle_status_t st = pinnacle_ensure_fx2(dev, render_bitstream_path);
    if (st != PINNACLE_OK)
        return st;
    uint8_t up = 0;
    if ((st = pinnacle_cfg_op(dev, 0x06, 0x00, &up)) != PINNACLE_OK)
        return st;
    if (up != 0x01) {
        pinnacle_progress(dev, "Powering up the device", -1);
        if ((st = power_up(dev)) != PINNACLE_OK)
            return st;
    }
    if ((st = pinnacle_fpga_load(dev, render_bitstream_path, 0)) != PINNACLE_OK)
        return st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM,
                                         PINNACLE_ALT_SETTING_RENDER) != 0)
        return PINNACLE_ERR_USB_TRANSFER;
    pin_logf(PIN_LOG_DEBUG, "pinnacle: render alt setting selected\n");
    {
        struct libusb_config_descriptor *cd = NULL;
        if (libusb_get_active_config_descriptor(libusb_get_device(dev->handle), &cd) == 0) {
            const struct libusb_interface *itf = &cd->interface[PINNACLE_INTERFACE_NUM];
            for (int a = 0; a < itf->num_altsetting; a++) {
                const struct libusb_interface_descriptor *d = &itf->altsetting[a];
                if (d->bAlternateSetting != PINNACLE_ALT_SETTING_RENDER)
                    continue;
                for (int e = 0; e < d->bNumEndpoints; e++)
                    pin_logf(PIN_LOG_DEBUG, "pinnacle: alt %d EP 0x%02x type %d max packet %u\n",
                             a, d->endpoint[e].bEndpointAddress, d->endpoint[e].bmAttributes & 3,
                             d->endpoint[e].wMaxPacketSize);
            }
            libusb_free_config_descriptor(cd);
        }
    }

    /* The decoder: its clock runs the FPGA's video side and the encoder */
    pinnacle_progress(dev, "Initialising the video decoder", -1);
    if ((st = pinnacle_analog_decoder_freerun(dev, r->cfg.standard)) != PINNACLE_OK) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: render: the video decoder does not answer\n");
        return st;
    }

    /* The encoder: reset ("03 54" / "04 54", 50 ms), then the whole register image */
    pinnacle_progress(dev, "Initialising the video encoder", -1);
    if ((st = pinnacle_cfg_chip_reset(dev, PINNACLE_ENCODER_ADDR)) != PINNACLE_OK)
        return st;
    sleep_ms(50);
    uint8_t rev = 0;
    if (pinnacle_i2c_read(dev, PINNACLE_ENCODER_ADDR, MR3, &rev) == PINNACLE_OK)
        pin_logf(PIN_LOG_DEBUG, "pinnacle: video encoder at I2C 0x%02x answered, revision %u\n",
                 PINNACLE_ENCODER_ADDR, rev & 3);
    uint8_t img[PINNACLE_ADV717X_REGS];
    pinnacle_adv717x_regs(&r->cfg, img);
    if ((st = enc_program(r, img, 1)) != PINNACLE_OK) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: the video encoder does not answer\n");
        return st;
    }
    {
        char line[200];
        int n = 0;
        for (uint8_t reg = 0; reg < PINNACLE_ADV717X_REGS; reg++) {
            uint8_t v = 0;
            if (pinnacle_i2c_read(dev, PINNACLE_ENCODER_ADDR, reg, &v) != PINNACLE_OK)
                n += snprintf(line + n, sizeof(line) - n, " --");
            else
                n += snprintf(line + n, sizeof(line) - n, " %02x", v);
        }
        pin_logf(PIN_LOG_DEBUG, "pinnacle: encoder registers 00..18 read back:%s\n", line);
    }

    /* The decoder's outputs towards the FPGA off (RMW 0x11 bit 3 -> 0, the vendor's prepare):
     * they share the bus with the encoder input */
    {
        uint8_t v = 0;
        if ((st = pinnacle_i2c_read(dev, 0x4a, 0x11, &v)) != PINNACLE_OK ||
            (st = pinnacle_i2c_write(dev, 0x4a, 0x11, (uint8_t)(v & ~0x08))) != PINNACLE_OK)
            return st;
    }

    /* The FPGA block: reset after the chips are programmed, as the vendor does; the shadow
     * forgotten. Then the AC'97 codec: the vendor's init never runs in render (its reg 1 bit 5
     * stays 0, and the codec stays muted on its power-up defaults), but the line out needs the
     * link up, PCM out and master unmuted and the rate set; the video runs the same with it. */
    if ((st = pinnacle_cfg_chip_reset(dev, BLOCK_ADDR)) != PINNACLE_OK)
        return st;
    sleep_ms(50);
    memset(r->fpga, 0, sizeof(r->fpga));
    if ((st = ac97_setup(r)) != PINNACLE_OK)
        return st;

    /* Format: reg 1 bit 4 pulse, reg 0, audio on (reg 5 bit 7) */
    if ((st = blk_pulse(r, BLK_CONTROL, CTL_FMT_RESET)) != PINNACLE_OK ||
        (st = blk_write(r, BLK_FORMAT, pinnacle_render_format_reg(&r->cfg))) != PINNACLE_OK ||
        (st = blk_update(r, BLK_AC97_CMD, 0x80, 0x80)) != PINNACLE_OK)
        return st;
    dbg_state(r, "after open");
    pin_logf(PIN_LOG_INFO, "pinnacle: render ready: %s %ux%u, %s field first, %u Hz audio\n",
             pinnacle_std_name(r->cfg.standard), r->cfg.width, r->cfg.height,
             r->cfg.bottom_field_first ? "bottom" : "top", r->cfg.audio_rate);
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_render_apply(pinnacle_render_t *r, const pinnacle_render_config_t *cfg)
{
    const char *bad = pinnacle_render_config_check(cfg);
    if (bad) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: render: %s\n", bad);
        return PINNACLE_ERR_NOT_READY;
    }
    if (r->running && (cfg->standard != r->cfg.standard || cfg->width != r->cfg.width ||
                       cfg->height != r->cfg.height || cfg->half_width != r->cfg.half_width ||
                       cfg->bottom_field_first != r->cfg.bottom_field_first ||
                       cfg->audio_rate != r->cfg.audio_rate))
        return PINNACLE_ERR_BUSY;
    pinnacle_render_config_t old = r->cfg;
    r->cfg = *cfg;
    uint8_t img[PINNACLE_ADV717X_REGS];
    pinnacle_adv717x_regs(cfg, img);
    pinnacle_status_t st = enc_program(r, img, 0);
    if (st == PINNACLE_OK && cfg->audio_volume != old.audio_volume)
        st = ac97_write(r, 0x02, ac97_master(cfg->audio_volume));
    if (st == PINNACLE_OK && cfg->audio_rate != old.audio_rate) {
        st = ac97_write(r, 0x2c, (uint16_t)cfg->audio_rate);
        if (st == PINNACLE_OK)
            st = ac97_write(r, 0x32, (uint16_t)cfg->audio_rate);
    }
    if (st == PINNACLE_OK && pinnacle_render_format_reg(cfg) != pinnacle_render_format_reg(&old)) {
        st = blk_pulse(r, BLK_CONTROL, CTL_FMT_RESET);
        if (st == PINNACLE_OK)
            st = blk_write(r, BLK_FORMAT, pinnacle_render_format_reg(cfg));
    }
    return st;
}

/* --- streaming -------------------------------------------------------------- */

#define VQ_MAX 8
#define AQ_MAX 16
/* A frame takes 40 ms; a transfer the device has not taken in this time means it stopped
 * taking data. On Windows the WinUSB driver keeps the same timeout on the two OUT pipes
 * (pinnacle_winusb_pipe_timeout): libusb's own runs in the process, and a transfer left pending
 * by a killed process otherwise keeps the process from ending and the device in use until it
 * is unplugged. */
#define XFER_TIMEOUT_MS 3000

struct oslot {
    struct libusb_transfer *xfer;
    atomic_int busy;   /* submitted, not yet completed */
    int failed, status, actual;
    unsigned samples;  /* video: the audio samples that belong to the frame */
};

static void LIBUSB_CALL oslot_cb(struct libusb_transfer *x)
{
    struct oslot *s = x->user_data;
    if (x->status != LIBUSB_TRANSFER_COMPLETED || x->actual_length != x->length) {
        s->failed = 1;
        s->status = x->status;
        s->actual = x->actual_length;
    }
    atomic_store_explicit(&s->busy, 0, memory_order_release);
}

typedef struct {
    struct oslot slots[AQ_MAX];
    unsigned n, next;   /* slots, the one to use next (round robin = submission order) */
} oqueue_t;

static int oq_init(oqueue_t *q, pinnacle_device_t *dev, uint8_t ep, unsigned n, size_t bytes)
{
    memset(q, 0, sizeof(*q));
    for (unsigned i = 0; i < n; i++) {
        struct libusb_transfer *x = libusb_alloc_transfer(0);
        uint8_t *buf = x ? malloc(bytes) : NULL;
        if (!buf) {
            libusb_free_transfer(x);
            return -1;
        }
        libusb_fill_bulk_transfer(x, dev->handle, ep, buf, (int)bytes, oslot_cb, &q->slots[i],
                                  XFER_TIMEOUT_MS);
        q->slots[i].xfer = x;
        q->n = i + 1;
    }
    return 0;
}

static unsigned oq_busy(const oqueue_t *q)
{
    unsigned b = 0;
    for (unsigned i = 0; i < q->n; i++)
        b += atomic_load_explicit(&q->slots[i].busy, memory_order_acquire) ? 1 : 0;
    return b;
}

/* Audio samples still queued: those of the video frames (video) or the PCM itself. */
static long long oq_queued_samples(const oqueue_t *q, int video)
{
    long long n = 0;
    for (unsigned i = 0; i < q->n; i++)
        if (atomic_load_explicit(&q->slots[i].busy, memory_order_acquire))
            n += video ? q->slots[i].samples : (unsigned)q->slots[i].xfer->length / 4;
    return n;
}

static int oq_failed(const oqueue_t *q)
{
    for (unsigned i = 0; i < q->n; i++)
        if (q->slots[i].failed) {
            pin_logf(PIN_LOG_ERROR, "pinnacle: render: EP 0x%02x transfer failed (status %d, %d of %d "
                     "bytes taken)\n", q->slots[i].xfer->endpoint, q->slots[i].status,
                     q->slots[i].actual, q->slots[i].xfer->length);
            return 1;
        }
    return 0;
}

/* The next slot if it is free, else NULL. */
static struct oslot *oq_free_slot(oqueue_t *q)
{
    struct oslot *s = &q->slots[q->next];
    return atomic_load_explicit(&s->busy, memory_order_acquire) ? NULL : s;
}

static int oq_submit(oqueue_t *q, struct oslot *s, int len)
{
    s->xfer->length = len;
    atomic_store(&s->busy, 1);
    if (libusb_submit_transfer(s->xfer) != 0) {
        atomic_store(&s->busy, 0);
        pin_logf(PIN_LOG_ERROR, "pinnacle: render: EP 0x%02x transfer could not be submitted\n",
                 s->xfer->endpoint);
        return -1;
    }
    q->next = (q->next + 1) % q->n;
    return 0;
}

static int oq_free(oqueue_t *q, pinnacle_device_t *dev, int cancel)
{
    if (cancel)
        for (unsigned i = 0; i < q->n; i++)
            if (atomic_load(&q->slots[i].busy))
                libusb_cancel_transfer(q->slots[i].xfer);
    for (int spin = 0; spin < 200 && oq_busy(q); spin++) {
        struct timeval tv = { 0, 20000 };
        libusb_handle_events_timeout_completed(dev->usb_ctx, &tv, NULL);
    }
    if (oq_busy(q)) {
        pin_logf(PIN_LOG_WARN, "pinnacle: render: a USB transfer did not complete; leaking it\n");
        return -1;
    }
    for (unsigned i = 0; i < q->n; i++) {
        free(q->slots[i].xfer->buffer);
        libusb_free_transfer(q->slots[i].xfer);
    }
    memset(q, 0, sizeof(*q));
    return 0;
}

/* Prepare and the run pulse, before the first frame is queued (FUN_0001b854, FUN_0001c0e0):
 * the stream enables, then reg 1 bit 3 pulsed with RUN still 0, then the device time polled
 * until it restarted (< 40 ms; 15 ms per try, re-pulsed from the 5th, given up after 10). */
static pinnacle_status_t render_prepare(pinnacle_render_t *r)
{
    pinnacle_status_t st;
    if ((st = blk_update(r, BLK_CONTROL, CTL_VIDEO | CTL_AUDIO, CTL_VIDEO | CTL_AUDIO)) != PINNACLE_OK ||
        (st = blk_pulse(r, BLK_CONTROL, CTL_TIME_RESET)) != PINNACLE_OK)
        return st;
    for (int i = 0; i < 10; i++) {
        sleep_ms(15);
        long long t = dev_time_us(r);
        pin_logf(PIN_LOG_DEBUG, "pinnacle: render: device time %lld us after the run pulse\n", t);
        if (t >= 0 && t < 40001)
            break;
        if (i >= 4 && (st = blk_pulse(r, BLK_CONTROL, CTL_TIME_RESET)) != PINNACLE_OK)
            return st;
    }
    return PINNACLE_OK;
}

/* RUN, once the first frame is in flight (FUN_0001bf7c). */
static pinnacle_status_t render_start(pinnacle_render_t *r)
{
    pinnacle_status_t st;
    if ((st = blk_update(r, BLK_CONTROL, CTL_RUN, CTL_RUN)) != PINNACLE_OK)
        return st;
    r->running = 1;
    dbg_state(r, "after RUN");
    return PINNACLE_OK;
}

static pinnacle_status_t render_stop(pinnacle_render_t *r)
{
    pinnacle_status_t st = blk_update(r, BLK_CONTROL, CTL_VIDEO | CTL_AUDIO, 0);
    if (st == PINNACLE_OK)
        st = blk_update(r, BLK_CONTROL, CTL_RUN, 0);
    for (int i = 0; st == PINNACLE_OK && i < 100; i++) {
        uint8_t v = 0;
        st = pinnacle_i2c_read(r->dev, BLOCK_ADDR, BLK_CONTROL, &v);
        if (st != PINNACLE_OK || !(v & CTL_BUSY))
            break;
        sleep_ms(1);
    }
    r->running = 0;
    return st;
}

pinnacle_status_t pinnacle_render_run(pinnacle_render_t *r, const pinnacle_render_source_t *src,
                                      unsigned queue_depth, pinnacle_render_stats_t *stats_out,
                                      volatile int *stop_flag)
{
    pinnacle_device_t *dev = r->dev;
    const pinnacle_render_config_t *c = &r->cfg;
    size_t fbytes = pinnacle_render_frame_bytes(c);
    size_t pic = (size_t)c->width * c->height * 2;
    unsigned max_samples = pinnacle_render_audio_samples(c, 0) + 2;
    unsigned depth = queue_depth ? queue_depth : 2;
    if (depth > VQ_MAX)
        depth = VQ_MAX;
    pinnacle_render_stats_t local, *stats = stats_out ? stats_out : &local;
    memset(stats, 0, sizeof(*stats));
    stats->frame_ms_min = 1e9;

    oqueue_t *vq = calloc(1, sizeof(*vq)), *aq = calloc(1, sizeof(*aq));
    uint8_t *last = calloc(1, pic);   /* the last source frame, what an underrun repeats */
    pinnacle_status_t status = PINNACLE_OK;
    int have_last = 0;
    uint16_t counter = 0;
    uint64_t frame_no = 0;
    int ended = 0;
    if (!vq || !aq || !last || oq_init(vq, dev, PINNACLE_EP_RENDER_VIDEO, depth + 1, fbytes) ||
        oq_init(aq, dev, PINNACLE_EP_RENDER_AUDIO, AQ_MAX, ((size_t)max_samples + 1) * 4)) {
        status = PINNACLE_ERR_USB_TRANSFER;
        goto out;
    }
    {
        static const uint8_t eps[] = { PINNACLE_EP_RENDER_VIDEO, PINNACLE_EP_RENDER_AUDIO };
        pinnacle_winusb_pipe_timeout(dev, eps, 2, XFER_TIMEOUT_MS);
    }
    /* black until the first frame: Y 16, Cb/Cr 128 */
    for (size_t i = 0; i < pic; i += 2) {
        last[i] = 0x10;
        last[i + 1] = 0x80;
    }

    pin_thread_boost_t boost;
    pin_thread_boost(&boost);
    pin_logf(PIN_LOG_INFO, "pinnacle: render loop: %u video transfers of %zu B queued, thread priority %s\n",
             depth, fbytes, pin_thread_boost_desc(&boost));

    if ((status = render_prepare(r)) != PINNACLE_OK)
        goto stop;
    double last_done = 0, sum_ms = 0;
    unsigned long sum_n = 0;
    unsigned prev_busy = 0;
    double last_tick = now_ms(), last_sync_log = last_tick;
    int started = 0;
    pinnacle_render_sync_t sync;
    pinnacle_render_sync_init(&sync);
    while (!*stop_flag) {
        /* Fill the video queue up to depth (1 until the device runs: the vendor's smart start
         * has one in flight at first and starts with 2 frames queued). */
        unsigned want = started ? depth : 1;
        while (!ended && oq_busy(vq) < want) {
            struct oslot *vs = oq_free_slot(vq);
            if (!vs)
                break;
            const uint8_t *yuyv = NULL, *pcm = NULL;
            unsigned samples = 0;
            int got = src->next(src->user, &yuyv, &pcm, &samples);
            if (got < 0) {
                ended = 1;
                break;
            }
            int repeat = got == 0 || !yuyv;
            if (!repeat) {
                memcpy(last, yuyv, pic);
                have_last = 1;
            } else if (!started && !have_last) {
                /* nothing to show yet: wait for the source before starting */
                break;
            }
            pinnacle_render_pack_frame(c, last, counter++, vs->xfer->buffer);
            vs->samples = pinnacle_render_audio_samples(c, frame_no);
            if (oq_submit(vq, vs, (int)fbytes)) {
                status = PINNACLE_ERR_USB_TRANSFER;
                goto stop;
            }
            stats->frames++;
            if (repeat)
                stats->frames_repeated++;
            else
                stats->frames_source++;

            /* the frame's audio, or silence of its length for a repeat; a sample more or less
             * now and then keeps it on the video clock (pinnacle_render_sync_t) */
            unsigned want_s = pinnacle_render_audio_samples(c, frame_no++);
            if (repeat || !pcm)
                samples = 0;
            if (samples > max_samples)
                samples = max_samples;
            unsigned n = repeat ? want_s : samples;
            if (n) {
                struct oslot *as = oq_free_slot(aq);
                if (!as) {
                    pin_logf(PIN_LOG_WARN, "pinnacle: render: audio queue full, %u samples dropped\n", n);
                } else {
                    int adj = n >= 2 ? pinnacle_render_sync_step(&sync, 1) : 0;
                    if (repeat) {
                        n = (unsigned)((int)n + adj);
                        memset(as->xfer->buffer, 0, (size_t)n * 4);
                    } else {
                        n = pinnacle_render_adjust_audio((int16_t *)as->xfer->buffer,
                                                         (const int16_t *)pcm, n, adj);
                    }
                    if (oq_submit(aq, as, (int)n * 4)) {
                        status = PINNACLE_ERR_USB_TRANSFER;
                        goto stop;
                    }
                    stats->audio_samples += n;
                    if (repeat)
                        stats->audio_silence += n;
                }
            }
            if (!started && stats->frames >= 1) {
                if ((status = render_start(r)) != PINNACLE_OK)
                    goto stop;
                started = 1;
                want = depth;
            }
        }
        /* the queue levels right after a change: the tracking integrates them over time, so it
         * looks at them after every submit and every completion (below), not on a time grid */
        if (started)
            pinnacle_render_sync_observe(&sync, now_ms() / 1000.0, oq_queued_samples(vq, 1),
                                         oq_queued_samples(aq, 0));
        if (ended && oq_busy(vq) == 0 && oq_busy(aq) == 0)
            break;

        struct timeval tv = { 0, 5000 };
        int erc = libusb_handle_events_timeout_completed(dev->usb_ctx, &tv, NULL);
        if (erc != 0 && erc != LIBUSB_ERROR_INTERRUPTED) {
            pin_logf(PIN_LOG_ERROR, "pinnacle: render: USB event handling failed (%s)\n",
                     libusb_error_name(erc));
            status = PINNACLE_ERR_USB_TRANSFER;
            break;
        }
        if (oq_failed(vq) || oq_failed(aq)) {
            status = PINNACLE_ERR_USB_TRANSFER;
            break;
        }
        unsigned busy = oq_busy(vq);
        if (started && busy < prev_busy) {
            double t = now_ms();
            if (last_done > 0 && stats->frames > depth + 2) {
                double d = (t - last_done) / (prev_busy - busy);
                if (d < stats->frame_ms_min) stats->frame_ms_min = d;
                if (d > stats->frame_ms_max) stats->frame_ms_max = d;
                sum_ms += t - last_done;
                sum_n += prev_busy - busy;
                stats->frame_ms_avg = sum_ms / (double)sum_n;
            }
            last_done = t;
            if (stats->frames > depth + 2 && !ended &&
                (busy < stats->video_inflight_min || stats->video_inflight_min == 0))
                stats->video_inflight_min = busy ? busy : 0;
        }
        prev_busy = busy;
        double t = now_ms();
        if (started) {
            pinnacle_render_sync_observe(&sync, t / 1000.0, oq_queued_samples(vq, 1),
                                         oq_queued_samples(aq, 0));
            stats->audio_adjust = sync.net;
            stats->audio_clock_ppm = stats->audio_samples ? pinnacle_render_sync_ppm(&sync, t / 1000.0,
                                                                                      c->audio_rate) : 0;
            if (stats->audio_samples && t - last_sync_log >= 60000) {
                last_sync_log = t;
                pin_logf(PIN_LOG_DEBUG, "pinnacle: render: audio clock %+.2f ppm against the video, "
                         "%lld samples adjusted, queues %lld video / %lld audio samples\n",
                         stats->audio_clock_ppm, sync.net, oq_queued_samples(vq, 1),
                         oq_queued_samples(aq, 0));
            }
        }
        if (src->tick && t - last_tick >= 20) {
            last_tick = t;
            if (src->tick(src->user))
                break;
        }
    }
stop:
    pin_thread_unboost(&boost);
out:
    if (r->running)
        render_stop(r);
    {
        int cancel = status != PINNACLE_OK || *stop_flag;
        if (vq && oq_free(vq, dev, cancel) == 0)
            free(vq);
        if (aq && oq_free(aq, dev, cancel) == 0)
            free(aq);
    }
    free(last);
    if (stats->frame_ms_min > 1e8)
        stats->frame_ms_min = 0;
    return status;
}

void pinnacle_render_close(pinnacle_render_t *r)
{
    if (!r->dev)
        return;
    if (r->running)
        render_stop(r);
    /* DACs off, as the vendor's mute */
    enc_write(r, MR1, (uint8_t)(r->enc[MR1] | 0x68));
    r->dev = NULL;
}
