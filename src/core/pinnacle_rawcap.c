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

#include "pinnacle_rawcap.h"

#include "pin_log.h"
#include "pinnacle_cfg.h"
#include "rawcap_stream.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DESIGN_ADDR  0xf0
#define CODEC_RESET  0xf2   /* "03 f2" / "04 f2": the EMP202's RESET# (FX2 PD3) */
#define DECODER_ADDR 0x4a

/* design registers (fpga/rawcap/README.md) */
#define R_ID      0x00
#define R_VERSION 0x01
#define R_CTRL    0x02
#define R_FMT     0x03
#define R_FIFO    0x04
#define R_STATUS  0x05
#define R_STATUS2 0x06
#define R_ACIDX   0x08
#define R_ACLO    0x09
#define R_ACHI    0x0a
#define R_ACCMD   0x0b
#define R_ACRDLO  0x0c
#define R_ACRDHI  0x0d
#define R_DROPS   0x10
#define R_SEQ     0x14
#define R_VUSED   0x18

#define CTRL_VIDEO 0x01
#define CTRL_AUDIO 0x02
#define CTRL_TEST  0x04

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static pinnacle_status_t dw(pinnacle_rawcap_t *r, uint8_t reg, uint8_t val)
{
    return pinnacle_i2c_write(r->dev, DESIGN_ADDR, reg, val);
}

static pinnacle_status_t drd(pinnacle_rawcap_t *r, uint8_t reg, uint8_t *val)
{
    return pinnacle_i2c_read(r->dev, DESIGN_ADDR, reg, val);
}

void pinnacle_rawcap_config_defaults(pinnacle_rawcap_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    pinnacle_analog_config_defaults(&cfg->analog);
    cfg->video = 1;
    cfg->audio = 1;
    cfg->bits = 8;
}

uint8_t pinnacle_rawcap_saa_reg08(const pinnacle_rawcap_config_t *cfg)
{
    uint8_t v = pinnacle_saa7113_reg(&cfg->analog, 0x08);
    return (uint8_t)(cfg->free_run ? (v | 0x04) : (v & ~0x04));
}

uint8_t pinnacle_rawcap_format_reg(const pinnacle_rawcap_config_t *cfg)
{
    uint8_t v = cfg->bits == 7 ? 1 : cfg->bits == 6 ? 2 : 0;
    if (cfg->round)
        v |= RAWCAP_FMT_ROUND;
    if (cfg->decimate)
        v |= RAWCAP_FMT_DECIMATE;
    if (cfg->decimate && cfg->keep_second)
        v |= RAWCAP_FMT_SECOND;
    return v;
}

/* the vendor's power-up before a cold device's first bitstream (as pinnacle_render.c) */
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
    return pinnacle_cfg_chip_reset(dev, DESIGN_ADDR);
}

pinnacle_status_t pinnacle_rawcap_ac97_write(pinnacle_rawcap_t *r, uint8_t reg, uint16_t val)
{
    pinnacle_status_t st;
    if ((st = dw(r, R_ACIDX, reg)) != PINNACLE_OK || (st = dw(r, R_ACLO, (uint8_t)val)) != PINNACLE_OK ||
        (st = dw(r, R_ACHI, (uint8_t)(val >> 8))) != PINNACLE_OK || (st = dw(r, R_ACCMD, 0x01)) != PINNACLE_OK)
        return st;
    for (int i = 0; i < 10; i++) {
        uint8_t s = 0;
        if ((st = drd(r, R_STATUS2, &s)) != PINNACLE_OK)
            return st;
        if (!(s & 0x02))
            return PINNACLE_OK;
    }
    return PINNACLE_ERR_NOT_READY;
}

pinnacle_status_t pinnacle_rawcap_ac97_read(pinnacle_rawcap_t *r, uint8_t reg, uint16_t *val)
{
    pinnacle_status_t st;
    if ((st = dw(r, R_ACIDX, reg)) != PINNACLE_OK || (st = dw(r, R_ACCMD, 0x02)) != PINNACLE_OK)
        return st;
    for (int i = 0; i < 10; i++) {
        uint8_t s = 0, lo = 0, hi = 0;
        if ((st = drd(r, R_STATUS2, &s)) != PINNACLE_OK)
            return st;
        if (!(s & 0x02)) {
            if ((st = drd(r, R_ACRDLO, &lo)) != PINNACLE_OK || (st = drd(r, R_ACRDHI, &hi)) != PINNACLE_OK)
                return st;
            *val = (uint16_t)(lo | hi << 8);
            return PINNACLE_OK;
        }
    }
    return PINNACLE_ERR_NOT_READY;
}

/* The codec set-up of the vendor driver (pinnacle_analog.c ac97_init), at the fixed 48 kHz: record
 * source stereo mix with line-in at 0 dB, every output muted but master. */
static pinnacle_status_t codec_setup(pinnacle_rawcap_t *r)
{
    static const struct { uint8_t reg; uint16_t val; } t[] = {
        { 0x04, 0x8000 }, { 0x06, 0x8000 }, { 0x0a, 0x8000 }, { 0x1a, 0x0505 }, { 0x1c, 0x0000 },
        { 0x18, 0x8000 }, { 0x10, 0x0808 }, { 0x02, 0x0000 },
    };
    pinnacle_status_t st = pinnacle_cfg_chip_reset(r->dev, CODEC_RESET);
    if (st != PINNACLE_OK)
        return st;
    uint8_t s = 0;
    for (int i = 0; i < 50; i++) {
        sleep_ms(10);
        if ((st = drd(r, R_STATUS2, &s)) != PINNACLE_OK)
            return st;
        if (s & 0x01)
            break;
    }
    if (!(s & 0x01)) {
        uint8_t s5 = 0;
        drd(r, R_STATUS, &s5);
        pin_logf(PIN_LOG_ERROR, "rawcap: the AC'97 codec is not ready (status %02x, BIT_CLK %s)\n", s5,
                 (s5 & 0x80) ? "running" : "missing");
        return PINNACLE_ERR_NOT_READY;
    }
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if ((st = pinnacle_rawcap_ac97_write(r, t[i].reg, t[i].val)) != PINNACLE_OK) {
            pin_logf(PIN_LOG_ERROR, "rawcap: AC'97 write %02x failed\n", t[i].reg);
            return st;
        }
    }
    uint16_t v = 0;
    if (pinnacle_rawcap_ac97_read(r, 0x7c, &v) == PINNACLE_OK) {
        uint16_t v2 = 0;
        pinnacle_rawcap_ac97_read(r, 0x7e, &v2);
        pin_logf(PIN_LOG_DEBUG, "rawcap: AC'97 codec vendor id %04x %04x, ready\n", v, v2);
    }
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_rawcap_open(pinnacle_rawcap_t *r, pinnacle_device_t *dev,
                                       const char *bitstream_path, const pinnacle_rawcap_config_t *cfg)
{
    pinnacle_status_t st;
    memset(r, 0, sizeof(*r));
    r->dev = dev;
    r->cfg = *cfg;

    uint8_t up = 0;
    pinnacle_progress(dev, "Checking the device", -1);
    if ((st = pinnacle_cfg_op(dev, 0x06, 0x00, &up)) != PINNACLE_OK)
        return st;
    if (up != 0x01) {
        pinnacle_progress(dev, "Powering up the device", -1);
        if ((st = power_up(dev)) != PINNACLE_OK)
            return st;
    }
    if ((st = pinnacle_fpga_load(dev, bitstream_path, 0)) != PINNACLE_OK)
        return st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM,
                                         PINNACLE_ALT_SETTING_CAPTURE) != 0)
        return PINNACLE_ERR_USB_TRANSFER;

    uint8_t id = 0, ver = 0;
    if ((st = drd(r, R_ID, &id)) != PINNACLE_OK || (st = drd(r, R_VERSION, &ver)) != PINNACLE_OK) {
        pin_logf(PIN_LOG_ERROR, "rawcap: the design does not answer at I2C 0x%02x\n", DESIGN_ADDR);
        return st;
    }
    if (id != PINNACLE_RAWCAP_DESIGN_ID) {
        pin_logf(PIN_LOG_ERROR, "rawcap: unexpected design id %02x at I2C 0x%02x\n", id, DESIGN_ADDR);
        return PINNACLE_ERR_NOT_READY;
    }
    pin_logf(PIN_LOG_INFO, "rawcap: design id %02x version %u\n", id, ver);
    if ((st = dw(r, R_CTRL, 0)) != PINNACLE_OK || (st = dw(r, R_FIFO, (uint8_t)cfg->fifo_reg)) != PINNACLE_OK)
        return st;

    pinnacle_progress(dev, "Initialising the video decoder", -1);
    if ((st = pinnacle_analog_decoder_setup(dev, &cfg->analog)) != PINNACLE_OK)
        return st;
    /* bypass: 0x11 bit 1 VIPB (with OEYC, bit 3, the VPO bus on); 0x13 bit 7 ADLSB */
    uint8_t r11 = (uint8_t)(pinnacle_saa7113_reg(&cfg->analog, 0x11) | 0x0a);
    if ((st = pinnacle_i2c_write(dev, DECODER_ADDR, 0x11, r11)) != PINNACLE_OK ||
        (st = pinnacle_i2c_write(dev, DECODER_ADDR, 0x13, cfg->adc_lsb ? 0x80 : 0x00)) != PINNACLE_OK)
        return st;
    /* 0x08 bit 2 HPLL: with the horizontal PLL open the line-locked clock no longer follows the
     * input, so LLC (and the sample rate) is the nominal one from the decoder's crystal */
    if (cfg->free_run &&
        (st = pinnacle_i2c_write(dev, DECODER_ADDR, 0x08, pinnacle_rawcap_saa_reg08(cfg))) != PINNACLE_OK)
        return st;
    for (int i = 0; i < cfg->saa_extra_n && i < 16; i++) {
        pin_logf(PIN_LOG_INFO, "rawcap: SAA7113 reg %02x = %02x\n", cfg->saa_extra[i][0], cfg->saa_extra[i][1]);
        if ((st = pinnacle_i2c_write(dev, DECODER_ADDR, cfg->saa_extra[i][0], cfg->saa_extra[i][1])) != PINNACLE_OK)
            return st;
    }

    if (cfg->audio) {
        pinnacle_progress(dev, "Initialising the audio codec", -1);
        if ((st = codec_setup(r)) != PINNACLE_OK)
            return st;
    }
    sleep_ms(20);
    uint8_t s5 = 0;
    if (drd(r, R_STATUS, &s5) == PINNACLE_OK)
        pin_logf(PIN_LOG_DEBUG, "rawcap: status %02x: LLC %s, BIT_CLK %s, flags A%d B%d C%d D%d\n", s5,
                 (s5 & 0x40) ? "running" : "missing", (s5 & 0x80) ? "running" : "missing",
                 s5 & 1, (s5 >> 1) & 1, (s5 >> 2) & 1, (s5 >> 3) & 1);
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_rawcap_start(pinnacle_rawcap_t *r)
{
    pinnacle_status_t st;
    uint8_t ctrl = (uint8_t)((r->cfg.video ? CTRL_VIDEO : 0) | (r->cfg.audio ? CTRL_AUDIO : 0) |
                             (r->cfg.test_pattern ? CTRL_TEST : 0));
    if ((st = dw(r, R_CTRL, 0)) != PINNACLE_OK ||
        (st = dw(r, R_FMT, pinnacle_rawcap_format_reg(&r->cfg))) != PINNACLE_OK ||
        (st = pinnacle_cfg_op(r->dev, 0x08, 0x00, NULL)) != PINNACLE_OK ||
        (st = dw(r, R_CTRL, ctrl)) != PINNACLE_OK)
        return st;
    r->started = 1;
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_rawcap_stop(pinnacle_rawcap_t *r)
{
    r->started = 0;
    return dw(r, R_CTRL, 0);
}

pinnacle_status_t pinnacle_rawcap_get_status(pinnacle_rawcap_t *r, pinnacle_rawcap_status_t *s)
{
    uint8_t b[4], s2 = 0, hi = 0, lo = 0;
    pinnacle_status_t st;
    memset(s, 0, sizeof(*s));
    if ((st = drd(r, R_STATUS, &s->status)) != PINNACLE_OK || (st = drd(r, R_STATUS2, &s2)) != PINNACLE_OK)
        return st;
    s->llc_alive = !!(s->status & 0x40);
    s->bitclk_alive = !!(s->status & 0x80);
    s->codec_ready = s2 & 1;
    for (int i = 0; i < 4; i++)
        if ((st = drd(r, (uint8_t)(R_DROPS + i), &b[i])) != PINNACLE_OK)
            return st;
    s->dropped_pairs = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    for (int i = 0; i < 4; i++)
        if ((st = drd(r, (uint8_t)(R_SEQ + i), &b[i])) != PINNACLE_OK)
            return st;
    s->packets = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    if ((st = drd(r, R_VUSED, &hi)) != PINNACLE_OK || (st = drd(r, R_VUSED + 1, &lo)) != PINNACLE_OK)
        return st;
    s->fifo_words = (unsigned)(hi << 8 | lo);
    return pinnacle_i2c_read(r->dev, DECODER_ADDR, 0x1f, &s->decoder_status);
}

/* --- read loop ------------------------------------------------------------ */

typedef struct {
    pinnacle_rawcap_data_cb cb;
    void *user;
    volatile int *stop;
    int quit;
    int in_flight;
    int error;
} loop_t;

static void LIBUSB_CALL on_xfer(struct libusb_transfer *t)
{
    loop_t *l = t->user_data;
    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        size_t n = (size_t)t->actual_length / RAWCAP_PACKET * RAWCAP_PACKET;
        if (n && !l->quit && l->cb(l->user, t->buffer, n))
            l->quit = 1;
        if ((size_t)t->actual_length != n && !l->error)
            pin_logf(PIN_LOG_WARN, "rawcap: transfer of %d bytes is not whole packets\n", t->actual_length);
    } else if (t->status != LIBUSB_TRANSFER_CANCELLED && !l->error) {
        pin_logf(PIN_LOG_ERROR, "rawcap: EP 0x82 transfer failed (status %d)\n", (int)t->status);
        l->error = 1;
        l->quit = 1;
    }
    if (!l->quit && !(l->stop && *l->stop) && libusb_submit_transfer(t) == 0)
        return;
    l->in_flight--;
}

pinnacle_status_t pinnacle_rawcap_read_loop(pinnacle_rawcap_t *r, unsigned transfers,
                                            unsigned transfer_bytes, pinnacle_rawcap_data_cb cb,
                                            void *user, volatile int *stop)
{
    if (transfers < 2)
        transfers = 2;
    transfer_bytes = (transfer_bytes / RAWCAP_PACKET) * RAWCAP_PACKET;
    if (!transfer_bytes)
        transfer_bytes = 64 * RAWCAP_PACKET;
    loop_t l = { cb, user, stop, 0, 0, 0 };
    struct libusb_transfer **xf = calloc(transfers, sizeof(*xf));
    if (!xf)
        return PINNACLE_ERR_USB_TRANSFER;
    pinnacle_status_t st = PINNACLE_OK;
    for (unsigned i = 0; i < transfers; i++) {
        unsigned char *buf = malloc(transfer_bytes);
        xf[i] = libusb_alloc_transfer(0);
        if (!buf || !xf[i]) {
            free(buf);
            st = PINNACLE_ERR_USB_TRANSFER;
            break;
        }
        libusb_fill_bulk_transfer(xf[i], r->dev->handle, PINNACLE_EP_VIDEO_IN, buf, (int)transfer_bytes,
                                  on_xfer, &l, 0);
        xf[i]->flags = LIBUSB_TRANSFER_FREE_BUFFER;
        if (libusb_submit_transfer(xf[i]) != 0) {
            st = PINNACLE_ERR_USB_TRANSFER;
            break;
        }
        l.in_flight++;
    }
    while (l.in_flight > 0) {
        struct timeval tv = { 0, 100000 };
        if ((l.quit || (stop && *stop)) ) {
            for (unsigned i = 0; i < transfers; i++)
                if (xf[i])
                    libusb_cancel_transfer(xf[i]);
        }
        libusb_handle_events_timeout_completed(r->dev->usb_ctx, &tv, NULL);
        if (st != PINNACLE_OK)
            l.quit = 1;
    }
    for (unsigned i = 0; i < transfers; i++)
        if (xf[i])
            libusb_free_transfer(xf[i]);
    free(xf);
    if (st == PINNACLE_OK && l.error)
        st = PINNACLE_ERR_USB_TRANSFER;
    return st;
}

pinnacle_status_t pinnacle_rawcap_set_video_gain(pinnacle_rawcap_t *r, int agc, int db10)
{
    r->cfg.analog.picture.video_agc = agc != 0;
    r->cfg.analog.picture.video_gain = db10 < -30 ? -30 : db10 > 60 ? 60 : db10;
    static const uint8_t regs[] = { 0x03, 0x04, 0x05 };
    for (size_t i = 0; i < sizeof(regs); i++) {
        pinnacle_status_t st = pinnacle_i2c_write(r->dev, DECODER_ADDR, regs[i],
                                                  pinnacle_saa7113_reg(&r->cfg.analog, regs[i]));
        if (st != PINNACLE_OK)
            return st;
    }
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_rawcap_set_audio_gain(pinnacle_rawcap_t *r, int32_t db_tenths)
{
    if (db_tenths > 120) db_tenths = 120;
    if (db_tenths < -345) db_tenths = -345;
    int idx = (120 - db_tenths) / 15;
    idx = idx < 0 ? 0 : idx > 31 ? 31 : idx;
    return pinnacle_rawcap_ac97_write(r, 0x10, (uint16_t)(((unsigned)idx << 8) | (unsigned)idx));
}
