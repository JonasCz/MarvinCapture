/*
 * MarvinCapture FX2 firmware - EP1 command channel (our own protocol, fx2fw_proto.h).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Polled from the main loop. One request per EP1 OUT packet, exactly one reply
 * per request on EP1 IN. A new request is not taken while the previous reply
 * still waits for the host.
 */
#include "fw.h"

static __xdata uint8_t req[FX2FW_MAX_PKT];
static __xdata uint8_t rep[FX2FW_MAX_PKT];
static __data uint8_t rep_len;
__data uint8_t rep_pending; /* a reply waits for EP1 IN: it goes before any audio packet */

void ep1_start(void)
{
    EP1OUTCFG = 0xA0; SYNCDELAY; /* bulk, valid (vendor value) */
    EP1INCFG = 0xA0; SYNCDELAY;
    /* Discard whatever the vendor firmware left in EP1 OUT and re-arm. A reply
     * it left armed in EP1 IN cannot be withdrawn: the host skips it by tag. */
    EP1OUTBC = 0; SYNCDELAY;
    rep_pending = 0;
}

#if VARIANT_FULL
static uint8_t port_get(uint8_t id)
{
    switch (id) {
    case PORT_IOA: return IOA;
    case PORT_IOD: return IOD;
    case PORT_OEA: return OEA;
    case PORT_OED: return OED;
#if BOARD == BOARD_DELUXE
    case PORT_IOE: return IOE;
    case PORT_OEE: return OEE;
    case PORT_IOC: return IOC;
#endif
    default: return 0;
    }
}

static void put_ports(void)
{
    uint8_t i;
    for (i = 0; i < PORT_COUNT; i++)
        rep[3 + i] = port_get(i);
    rep_len = 3 + PORT_COUNT;
}

/* Whole-byte writes go through the latch shadows (ports.c), never from a pin
 * read. Interlock: while IFCLK is driven out at 48 MHz the result must keep
 * PRST# held (and known: ports.c). */
static uint8_t op_port_write(uint8_t len)
{
    uint8_t n = req[2], i, st, iod, oed, known;
    /* bound n first: 3 + 3 * n wraps in 8 bits (n = 105 -> 62) */
    if (n == 0 || n > (FX2FW_MAX_PKT - 3) / 3 || len != (uint8_t)(3 + 3 * n))
        return FX2FW_ST_BAD_LEN;
    st = pol_port_write_check(&req[3], n);
    if (st != FX2FW_ST_OK)
        return st;
    /* dry run of IOD/OED for the PRST# interlock (all-or-nothing) */
    iod = sh_iod;
    oed = OED;
    known = sh_known_d;
    for (i = 0; i < n; i++) {
        uint8_t id = req[3 + 3 * i], m = req[4 + 3 * i];
        if (!m)
            continue; /* not written (below) */
        if (id == PORT_IOD) {
            iod = pol_iod_latch(pol_port_apply(iod, m, req[5 + 3 * i]));
            known = 0xFF; /* the whole shadow is latched */
        } else if (id == PORT_OED) {
            uint8_t v = pol_port_apply(oed, m, req[5 + 3 * i]);
            if (v & (uint8_t)~oed)
                known = 0xFF; /* ports_write latches IOD from the shadow first */
            oed = v;
        }
    }
    if (!pol_prst_ok(IFCONFIG, iod, oed, known))
        return FX2FW_ST_REFUSED;
    for (i = 0; i < n; i++) {
        uint8_t id = req[3 + 3 * i];
        if (req[4 + 3 * i]) /* mask 0 (also the ports no host may write): no write */
            ports_write(id, pol_port_apply(ports_latch(id), req[4 + 3 * i], req[5 + 3 * i]));
    }
    put_ports();
    return FX2FW_ST_OK;
}

static uint8_t op_line(void)
{
    uint8_t port, bit, oe, st, lat, oev, level = req[3];
    st = pol_line(req[2], &port, &bit);
    if (st != FX2FW_ST_OK)
        return st;
    if (level > FX2FW_LEVEL_FLOAT)
        return FX2FW_ST_BAD_ARG;
    oe = (port == PORT_IOA) ? PORT_OEA : PORT_OED;
    oev = ports_latch(oe);
    /* changing the OE bit needs the OE policy; driving an already-enabled output does not */
    if ((level == FX2FW_LEVEL_FLOAT || !(oev & bit)) && !(pol_port_writable(oe) & bit))
        return FX2FW_ST_REFUSED;
    lat = ports_latch(port);
    if (level == FX2FW_LEVEL_FLOAT) {
        oev &= (uint8_t)~bit;
    } else {
        lat = pol_port_apply(lat, bit, level ? bit : 0);
        oev |= bit;
    }
    /* after this op the IOD shadow is fully known (latch or OE write) */
    if (port == PORT_IOD && !pol_prst_ok(IFCONFIG, pol_iod_latch(lat), oev,
                                         (level != FX2FW_LEVEL_FLOAT) ? 0xFF : sh_known_d))
        return FX2FW_ST_REFUSED; /* would release PRST# at 48 MHz */
    /* latch first, then the driver: no glitch to the other level */
    if (level != FX2FW_LEVEL_FLOAT)
        ports_write(port, lat);
    ports_write(oe, oev);
    put_ports();
    return FX2FW_ST_OK;
}
#endif

/* FX2FW_USBF_*: speed, configured, VBUS sense (Deluxe PC6 = USB 5 V through
 * a divider, measured by the owner 2026-12-18; reported whatever
 * DELUXE_PWR_SENSE says about the disconnect). */
static uint8_t usb_flags(void)
{
    uint8_t f = usb_high_speed() ? FX2FW_USBF_HIGH_SPEED : 0;
    if (usb_config)
        f |= FX2FW_USBF_CONFIGURED;
#if BOARD_HAS_PWR_PIN
    f |= FX2FW_USBF_PWR_SENSE;
    if (PWR_SENSE())
        f |= FX2FW_USBF_VBUS;
#endif
    return f;
}

static void op_probe(void)
{
    __xdata uint8_t *d = &rep[3];
    d[0] = FX2FW_PROBE_MAGIC0;
    d[1] = FX2FW_PROBE_MAGIC1;
    d[2] = FX2FW_PROBE_MAGIC2;
    d[3] = FX2FW_PROBE_MAGIC3;
    d[4] = FX2FW_PROTO_MAJOR;
    d[5] = FX2FW_PROTO_MINOR;
    d[6] = FW_VERSION_MAJOR;
    d[7] = FW_VERSION_MINOR;
    d[8] = VARIANT_FULL ? FX2FW_VARIANT_FULL : FX2FW_VARIANT_MINIMAL;
    d[9] = BOARD_NAME_ID;
    d[10] = usb_flags();
    d[11] = usb_config;
    d[12] = usb_alt;
    d[13] = ALT_MASK;
#if VARIANT_FULL
    d[14] = FX2FW_FEAT_PORTS | FX2FW_FEAT_I2C | FX2FW_FEAT_FPGA | FX2FW_FEAT_IFCLK |
            FX2FW_FEAT_IFCLK_AT_LOAD | FX2FW_FEAT_ZEROLENIN;
#if BOARD_HAS_PWR_EN
    d[14] |= FX2FW_FEAT_POWER;
#endif
    d[15] = fpga_state;
#else
    d[14] = 0;
    d[15] = 0;
#endif
    d[16] = IFCONFIG;
    d[17] = I2CTL;
    d[18] = CPUCS;
    d[19] = REVID;
#if VARIANT_FULL
    d[20] = pol_pwr_state(OEA, sh_ioa);
#else
    d[20] = pol_pwr_state(OEA, IOA); /* minimal: no shadow; PA1 is a vendor output, pin = latch */
#endif
    rep_len = FX2FW_PROBE_LEN;
}

static uint8_t dispatch(uint8_t len)
{
    uint8_t op = req[0], i, st;

    st = pol_req_len(op, len);
    if (st != FX2FW_ST_OK)
        return st;
#if VARIANT_FULL && BOARD_HAS_PWR_EN
    /* nothing is driven into the unpowered FPGA / analog parts (POWER_UP first) */
    if (pol_needs_power(op) && pwr_state != FX2FW_PWR_ON)
        return FX2FW_ST_STATE;
#endif

    switch (op) {
    case FX2FW_OP_PROBE:
        op_probe();
        return FX2FW_ST_OK;
    case FX2FW_OP_ECHO:
        for (i = 2; i < len; i++)
            rep[i + 1] = req[i];
        rep_len = (uint8_t)(len + 1);
        return FX2FW_ST_OK;
    case FX2FW_OP_INFO:
        for (i = 0; i < FX2FW_INFO_LEN; i++)
            rep[3 + i] = fx2fw_info[i];
        rep_len = 3 + FX2FW_INFO_LEN; /* the block as the host wrote it; power state: PROBE */
        return FX2FW_ST_OK;
#if VARIANT_FULL
    case FX2FW_OP_PORT_READ:
        put_ports();
        return FX2FW_ST_OK;
    case FX2FW_OP_PORT_WRITE:
        return op_port_write(len);
    case FX2FW_OP_LINE:
        return op_line();
    case FX2FW_OP_IFCLK:
        st = usb_set_ifclk(req[2]);
        rep[3] = IFCONFIG;
        rep_len = 4;
        return st;
    case FX2FW_OP_FIFO_RESET:
        usb_fifo_reset();
        return FX2FW_ST_OK;
    case FX2FW_OP_I2C_WRITE: {
        uint8_t acked = 0;
        st = i2c_write(req[2], &req[3], (uint8_t)(len - 3), &acked);
        rep[3] = acked;
        rep_len = 4;
        goto i2c_done;
    }
    case FX2FW_OP_I2C_READ: {
        uint8_t nr = req[3];
        if (nr == 0 || nr > FX2FW_MAX_PKT - 3)
            return FX2FW_ST_BAD_ARG;
#if BOARD == BOARD_DELUXE && I2C_EE_100K
        {   /* i2c_read runs the ID EEPROM read at 100 kHz: put I2CTL back afterwards */
            uint8_t ctl = I2CTL;
            st = i2c_read(req[2], &req[4], (uint8_t)(len - 4), &rep[3], nr);
            I2CTL = ctl;
        }
#else
        st = i2c_read(req[2], &req[4], (uint8_t)(len - 4), &rep[3], nr);
#endif
        if (st == FX2FW_ST_OK)
            rep_len = (uint8_t)(3 + nr);
    i2c_done:
        return st;
    }
    case FX2FW_OP_I2C_SPEED:
        if (req[2] > 1)
            return FX2FW_ST_BAD_ARG;
        I2CTL = req[2] ? bm400KHZ : 0;
        rep[3] = I2CTL;
        rep_len = 4;
        return FX2FW_ST_OK;
    case FX2FW_OP_FPGA_BEGIN:
        return fpga_begin(&req[2], &rep[3]);
    case FX2FW_OP_FPGA_DATA:
        return fpga_data(&req[2], (uint8_t)(len - 2), &rep[3]);
    case FX2FW_OP_FPGA_END:
        return fpga_end(&req[2], &rep[3]);
    case FX2FW_OP_FPGA_STATUS:
        return fpga_status(&rep[3]);
    case FX2FW_OP_FPGA_ABORT:
        fpga_abort();
        return FX2FW_ST_OK;
#if FPGA_STAMP_BUILT
    case FX2FW_OP_FPGA_STAMP:
        rep_len = FX2FW_STAMP_REPLY_LEN;
        return fpga_stamp_op(&req[2], (uint8_t)(len - 2), &rep[3]);
#endif
#if BOARD_HAS_AUDIO
    case FX2FW_OP_AUDIO:
        rep_len = FX2FW_AUDIO_REPLY_LEN;
        st = audio_op(req[2], &rep[3]);
        if (st != FX2FW_ST_OK)
            rep_len = 3;
        return st;
#endif
#if BOARD_HAS_PWR_EN
    case FX2FW_OP_POWER:
        st = power_op(req[2], &rep[3]);
        rep_len = FX2FW_POWER_REPLY_LEN;
        return st;
#endif
#endif
    default:
        return FX2FW_ST_NOT_BUILT;
    }
}

static void send_reply(void)
{
    uint8_t i;
    for (i = 0; i < rep_len; i++)
        EP1INBUF[i] = rep[i];
    EP1INBC = rep_len; SYNCDELAY;
    rep_pending = 0;
}

void ep1_poll(void)
{
    uint8_t len, i;

    if (rep_pending) {
        if (EP1INCS & bmEPBUSY)
            return;
        send_reply();
    }
    if (EP1OUTCS & bmEPBUSY)
        return;

    len = EP1OUTBC;
    if (len > FX2FW_MAX_PKT)
        len = FX2FW_MAX_PKT;
    for (i = 0; i < len; i++)
        req[i] = EP1OUTBUF[i];
    EP1OUTBC = 0; SYNCDELAY; /* re-arm */

    rep[0] = len ? req[0] : 0;
    rep[1] = (len > 1) ? req[1] : 0;
    rep_len = 3;
#if VARIANT_FULL
    fpga_reply_len = 0; /* the FPGA ops report their data length here */
#endif
    rep[2] = (len < 2) ? FX2FW_ST_BAD_LEN : dispatch(len);
#if VARIANT_FULL
    if (len >= 2 && req[0] >= FX2FW_OP_FPGA_BEGIN && req[0] <= FX2FW_OP_FPGA_STATUS)
        rep_len = (uint8_t)(3 + fpga_reply_len);
#endif
    rep_pending = 1;
    if (!(EP1INCS & bmEPBUSY))
        send_reply();
}
