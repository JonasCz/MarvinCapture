/*
 * MarvinCapture FX2 firmware - USB: INT2 ISR, EP0 standard requests, alt settings.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The USB face is the vendor's, byte for byte: the descriptors live at the
 * vendor's RAM addresses (startup.asm, generated from ee700.bin) and are
 * served with SUDPTR in auto mode. Behind it only the standard requests are
 * answered; every vendor/class request STALLs (0xA0 never reaches the 8051:
 * the core answers it, TRM Table 2-2).
 * Register values per alt: docs/reference/fx2-firmware.md#register-values-per-alt.
 */
#include "fw.h"

#define EV_SUDAV 0x01
#define EV_URES  0x02
#define EV_HS    0x04
#define EV_SUSP  0x08

/* Vendor RAM addresses (docs/reference/fx2-firmware.md#vendor-descriptors). */
#define D_DEV  0x0060
#define D_QUAL 0x0072
#define D_HS   0x007C
#define D_FS   0x0120
#define D_STR  0x0140
#define XB(a) (*(__xdata volatile uint8_t *)(a))

__data uint8_t usb_config;
__data uint8_t usb_alt;
static __data uint8_t remote_wakeup;
volatile __data uint8_t usb_ev; /* global only so the simulator test can inject events */

/* INT2: record the events, clear the requests; the main loop does the work. */
void usb_isr(void) __interrupt(8)
{
    uint8_t irq = USBIRQ;
    EXIF &= (uint8_t)~bmEXIF_USBINT;
    USBIRQ = irq; /* write-1-to-clear */
    if (irq & bmSUDAV)
        usb_ev |= EV_SUDAV;
    if (irq & bmURES)
        usb_ev |= EV_URES;
    if (irq & bmHSGRANT)
        usb_ev |= EV_HS;
    if (irq & bmSUSP)
        usb_ev |= EV_SUSP;
}

uint8_t usb_high_speed(void)
{
    return (USBCS & bmHSM) ? 1 : 0;
}

/* Type bytes of the two config descriptors, as the vendor's reset ISRs set
 * them: the current-speed one is 02, the other 07. Patched in RAM, so an
 * 0xA0 read of 0x0078-0x007F (the Deluxe "GUID") sees the vendor's bytes. */
static void desc_speed(uint8_t hs)
{
    XB(D_HS + 1) = hs ? 0x02 : 0x07;
    XB(D_FS + 1) = hs ? 0x07 : 0x02;
}

static void toggle_reset(uint8_t ep)
{
    uint8_t v = (uint8_t)((ep & 0x0F) | ((ep & 0x80) ? bmTOG_IO : 0));
    TOGCTL = v;
    TOGCTL = (uint8_t)(v | bmTOG_R);
}

/* As the vendor (0x1134): EP1 OUT/IN, EP2/4/6/8 both directions. */
static void toggle_reset_all(void)
{
    static __code const uint8_t eps[] = { 0x01, 0x81, 0x02, 0x82, 0x04, 0x84, 0x06, 0x86, 0x08, 0x88 };
    uint8_t i;
    for (i = 0; i < sizeof(eps); i++)
        toggle_reset(eps[i]);
}

/* FIFORESET with NAKALL (TRM 15.5.3; vendor 0x0BD2), then arm the OUT
 * buffers of the current layout (REVCTL.DYN_OUT = 1: firmware arms them). */
void usb_fifo_reset(void)
{
    uint8_t i, n6 = 0, n2;
    FIFORESET = bmNAKALL; SYNCDELAY;
    FIFORESET = 0x02; SYNCDELAY;
    FIFORESET = 0x04; SYNCDELAY;
    FIFORESET = 0x06; SYNCDELAY;
    FIFORESET = 0x08; SYNCDELAY;
    FIFORESET = 0x00; SYNCDELAY;
    switch (usb_alt) {
    case 0: n2 = 2; break;              /* EP2 OUT double, CPU-drained (FPGA loader) */
    case 1: n2 = 2; n6 = 2; break;
    case 2: n2 = 4; n6 = 4; break;
    default: n2 = 0; break;             /* alt 3: IN only */
    }
    for (i = 0; i < n2; i++) {
        OUTPKTEND = bmSKIP | 0x02; SYNCDELAY;
    }
    for (i = 0; i < n6; i++) {
        OUTPKTEND = bmSKIP | 0x06; SYNCDELAY;
    }
}

#if VARIANT_FULL
/* The only IFCONFIG write outside the Deluxe cold init (static_check.py).
 * Never called at start-up or on alt changes (IFCONFIG is inherited: IFCLK is
 * the FW3226's PCI clock and the running FPGA image's clock). Callers: the
 * IFCLK op (FPGA unconfigured) and fpga_begin (nCONFIG low), so nothing
 * clocked by IFCLK is running. The TRM gives no glitch-free procedure for the
 * internal 30/48 MHz mux (15.5.2), hence: NAKALL, write, FIFORESET sequence
 * (releases NAKALL, re-arms OUT). Skipped when nothing changes. */
void usb_ifconfig_write(uint8_t ifc)
{
    if (IFCONFIG == ifc)
        return;
    FIFORESET = bmNAKALL; SYNCDELAY;
    IFCONFIG = ifc; SYNCDELAY;
    usb_fifo_reset();
}

/* EP1 IFCLK op: only while the FPGA is unconfigured (CONF_DONE low, no load
 * active); any change only with PRST# held (policy.c). */
uint8_t usb_set_ifclk(uint8_t sel)
{
    uint8_t ifc = 0, st;
    st = pol_ifclk_check(sel, (uint8_t)(FPGA_CONF_DONE() || fpga_state == FX2FW_FPGA_ACTIVE),
                         IFCONFIG, sh_iod, OED, sh_known_d, &ifc);
    if (st == FX2FW_ST_OK)
        usb_ifconfig_write(ifc);
    return st;
}
#endif

#if VARIANT_FULL
/* Owner 2026-12-18: PA3 (FPGA I2C-block reset, high = held) goes HIGH on a USB
 * bus reset and on SET_CONFIGURATION, i.e. when a host session starts or the
 * host went away: our FPGA images clear their outputs (aplay PIXOE + AC-link,
 * the dv layer) while PA3 is high, so a crashed / re-opened host never leaves
 * an image driving. Never on SET_INTERFACE (alts never move pins) and not at
 * the takeover itself (usb_start: the running image may be mid-operation; the
 * host's SET_CONFIGURATION right after the load raises it). Latch first, then
 * the driver (ports.c: the OE enable latches IOA from the shadow). The host
 * lowers it with LINE fpga-blk low to stream. The IOA byte write latches the
 * whole shadow; its PA1 (power enable) bit is kept by ports_write (the
 * inherited level, or the last POWER op). While the power is not on only the
 * latch is set: PA3 is not driven into the unpowered FPGA (the vendor's boot
 * state: PA3 latch 1, OEA 0x02); POWER_UP drives it. */
static void pa3_hold(void)
{
    ports_write(PORT_IOA, (uint8_t)(sh_ioa | LINE_FPGA_BLK_BIT));
#if BOARD_HAS_PWR_EN
    if (pwr_state != FX2FW_PWR_ON)
        return;
#endif
    ports_write(PORT_OEA, (uint8_t)(OEA | LINE_FPGA_BLK_BIT));
}
#endif

static void fifocfg_manual(void)
{
    EP2FIFOCFG = 0; SYNCDELAY;
    EP4FIFOCFG = 0; SYNCDELAY;
    EP6FIFOCFG = 0; SYNCDELAY;
    EP8FIFOCFG = 0; SYNCDELAY;
}

#if BOARD == BOARD_DELUXE && DELUXE_ALT_LINES
static void deluxe_alt_lines(uint8_t alt)
{
#if VARIANT_FULL
    /* through the IOD shadow, so a later host IOD write keeps the pattern */
    uint8_t v = (uint8_t)(sh_iod & 0x8F);
    if (alt <= 1)
        v |= 0x20;
    if (alt != 1)
        v |= 0x40;
    ports_write(PORT_IOD, v);
#else
    /* minimal: nothing else writes IOD after the cold init, so the latch is
     * BOARD_IOD_INIT with these three bits: a whole-byte write from that
     * constant, no bit op (a bit op re-latches the port from its pins) */
    uint8_t v = (uint8_t)(BOARD_IOD_INIT & 0x8F);
    if (alt <= 1)
        v |= 0x20;
    if (alt != 1)
        v |= 0x40;
    IOD = v;
#endif
}
#endif

/* Endpoint/FIFO set-up per alt, the vendor's values (section 6 of our doc).
 * Unlike the vendor it never touches the port pins (PRST#, PA3, PD3 are the
 * host's, via EP1 LINE) - except the Deluxe's unknown mode lines (board.h). */
static void apply_alt(uint8_t alt)
{
    usb_alt = alt;
#if BOARD_HAS_AUDIO
    audio_stop();
#endif
    fifocfg_manual(); /* IFCONFIG: never written here (inherited) */
    /* Every alt, alt 0 included (the vendor left alt 0 untouched: reset value
     * 0x00 after a cold start, all active-low): SLOE active-high first, so the
     * FX2 never drives FD while an FPGA image holds SLOE low (our images do).
     * Written with the FIFOs in manual mode, before the FIFORESET of the alt;
     * the TRM (9.3, 15.15) attaches no condition beyond the SYNCDELAY. Alt 1
     * then sets the vendor's 0x3D (EF active-low; SLOE stays active-high). */
    FIFOPINPOLAR = FIFOPINPOLAR_IDLE; SYNCDELAY;
    switch (alt) {
    case 1:
        EP2CFG = 0xA2; SYNCDELAY; EP4CFG = 0xE0; SYNCDELAY;
        EP6CFG = 0xA2; SYNCDELAY; EP8CFG = 0xE0; SYNCDELAY;
        PINFLAGSAB = 0xD8; SYNCDELAY; PINFLAGSCD = 0xFA; SYNCDELAY;
        FIFOPINPOLAR = 0x3D; SYNCDELAY;
        usb_fifo_reset();
        EP2FIFOCFG = 0x30; SYNCDELAY; EP6FIFOCFG = 0x30; SYNCDELAY;
        EP4FIFOCFG = 0x48; SYNCDELAY; EP8FIFOCFG = 0x48; SYNCDELAY;
        EP4AUTOINLENH = 0x02; SYNCDELAY; EP4AUTOINLENL = 0x00; SYNCDELAY;
        EP8AUTOINLENH = 0x02; SYNCDELAY; EP8AUTOINLENL = 0x00; SYNCDELAY;
        break;
    case 2:
        EP2CFG = 0xA0; SYNCDELAY; EP4CFG = 0x00; SYNCDELAY;
        EP6CFG = 0xA0; SYNCDELAY; EP8CFG = 0x00; SYNCDELAY;
        PINFLAGSAB = 0x00; SYNCDELAY; PINFLAGSCD = 0x80; SYNCDELAY;
        FIFOPINPOLAR = 0x3F; SYNCDELAY;
        usb_fifo_reset();
        EP2FIFOCFG = 0x30; SYNCDELAY; EP6FIFOCFG = 0x30; SYNCDELAY;
        break;
    case 3:
        PINFLAGSAB = 0x00; SYNCDELAY; PINFLAGSCD = 0x00; SYNCDELAY;
        FIFOPINPOLAR = 0x3F; SYNCDELAY;
        EP2CFG = 0xE0; SYNCDELAY; EP4CFG = 0x00; SYNCDELAY;
        EP6CFG = 0xE0; SYNCDELAY; EP8CFG = 0x00; SYNCDELAY;
        usb_fifo_reset();
        /* INFM1 | AUTOIN | ZEROLENIN (fw 0.6): PKTEND on an empty buffer sends a ZLP
         * (TRM 9.2.5 / 15.6.4), the dv image's end-of-read marker after idle */
        EP2FIFOCFG = 0x4C; SYNCDELAY; EP6FIFOCFG = 0x4C; SYNCDELAY;
        EP2AUTOINLENH = 0x02; SYNCDELAY; EP2AUTOINLENL = 0x00; SYNCDELAY;
        EP6AUTOINLENH = 0x02; SYNCDELAY; EP6AUTOINLENL = 0x00; SYNCDELAY;
        break;
    default: /* 0: idle; EP2 OUT double, manual (CPU drains it into the FPGA loader) */
        usb_alt = 0;
        EP2CFG = 0xA2; SYNCDELAY; EP4CFG = 0x00; SYNCDELAY;
        EP6CFG = 0x00; SYNCDELAY; EP8CFG = 0x00; SYNCDELAY;
        usb_fifo_reset();
        break;
    }
#if BOARD == BOARD_DELUXE && DELUXE_ALT_LINES
    deluxe_alt_lines(usb_alt);
#endif
}

/* ---- EP0 ---- */

static __xdata volatile uint8_t *ep_cs(uint8_t ep)
{
    switch (ep) {
    case 0x00: case 0x80: return &EP0CS;
    case 0x01: return &EP1OUTCS;
    case 0x81: return &EP1INCS;
    case 0x02: case 0x82: return &EP2CS;
    case 0x04: case 0x84: return &EP4CS;
    case 0x06: case 0x86: return &EP6CS;
    case 0x08: case 0x88: return &EP8CS;
    default: return 0;
    }
}

static uint8_t reply0(uint8_t n)
{
    uint8_t wl = SETUPDAT[6];
    if (SETUPDAT[7] == 0 && wl < n)
        n = wl;
    EP0BCH = 0;
    EP0BCL = n;
    return 1;
}

static uint8_t get_descriptor(void)
{
    uint8_t hs = usb_high_speed();
    uint16_t a;
    desc_speed(hs);
    switch (SETUPDAT[3]) {
    case 0x01: a = D_DEV; break;
    case 0x02: a = hs ? D_HS : D_FS; break;
    case 0x06: a = D_QUAL; break;
    case 0x07: a = hs ? D_FS : D_HS; break;
    case 0x03: {
        uint8_t i = SETUPDAT[2];
        a = D_STR;
        while (XB(a) != 0 && XB(a + 1) == 0x03) {
            if (i == 0)
                break;
            a += XB(a);
            i--;
        }
        if (XB(a) == 0 || XB(a + 1) != 0x03)
            return 0;
        break;
    }
    default:
        return 0;
    }
    SUDPTRCTL = 0x01; /* SDPAUTO: length from the descriptor, clipped to wLength (TRM 8.7) */
    EP0CS |= bmHSNAK; /* ACK the status stage when the data is through */
    SUDPTRH = (uint8_t)(a >> 8);
    SUDPTRL = (uint8_t)a;
    return 2; /* HSNAK already cleared */
}

/* Returns 0 = STALL, 1 = OK (clear HSNAK), 2 = OK, HSNAK already cleared. */
static uint8_t std_request(void)
{
    uint8_t rt = SETUPDAT[0];
    uint8_t rq = SETUPDAT[1];
    uint8_t rcpt = (uint8_t)(rt & 0x1F);
    __xdata volatile uint8_t *cs;

    if ((rt & 0x60) != 0x00)
        return 0; /* vendor / class: none */

    switch (rq) {
    case 0x00: /* GET_STATUS */
        if (!(rt & 0x80))
            return 0;
        EP0BUF[1] = 0;
        if (rcpt == 0) {
            uint8_t attr = XB((usb_high_speed() ? D_HS : D_FS) + 7);
            EP0BUF[0] = (uint8_t)(((attr & 0x40) ? 0x01 : 0) | (remote_wakeup ? 0x02 : 0));
        } else if (rcpt == 1) {
            EP0BUF[0] = 0;
        } else if (rcpt == 2) {
            cs = ep_cs(SETUPDAT[4]);
            if (!cs)
                return 0;
            EP0BUF[0] = (uint8_t)(*cs & bmEPSTALL);
        } else {
            return 0;
        }
        return reply0(2);

    case 0x01: /* CLEAR_FEATURE */
    case 0x03: /* SET_FEATURE */
        if (rcpt == 0 && SETUPDAT[2] == 1) { /* DEVICE_REMOTE_WAKEUP */
            remote_wakeup = (rq == 0x03);
            return 1;
        }
        if (rcpt == 2 && SETUPDAT[2] == 0) { /* ENDPOINT_HALT */
            uint8_t ep = SETUPDAT[4];
            cs = ep_cs(ep);
            if (!cs)
                return 0;
            if ((ep & 0x7F) == 0)
                return 1;
            if (rq == 0x03) {
                *cs |= bmEPSTALL;
            } else {
                *cs &= (uint8_t)~bmEPSTALL;
                toggle_reset(ep);
            }
            return 1;
        }
        return 0; /* TEST_MODE and the rest: STALL */

    case 0x06: /* GET_DESCRIPTOR */
        if (!(rt & 0x80))
            return 0;
        return get_descriptor();

    case 0x08: /* GET_CONFIGURATION */
        if (!(rt & 0x80))
            return 0;
        EP0BUF[0] = usb_config;
        return reply0(1);

    case 0x09: /* SET_CONFIGURATION */
        if (rt & 0x80)
            return 0;
        if (SETUPDAT[2] > 1)
            return 0;
        usb_config = SETUPDAT[2];
        apply_alt(0);
        toggle_reset_all();
#if VARIANT_FULL
        pa3_hold();
#endif
        return 1;

    case 0x0A: /* GET_INTERFACE */
        if (!(rt & 0x80) || rcpt != 1 || SETUPDAT[4] != 0 || !usb_config)
            return 0;
        EP0BUF[0] = usb_alt;
        return reply0(1);

    case 0x0B: /* SET_INTERFACE */
        if ((rt & 0x80) || rcpt != 1 || SETUPDAT[4] != 0 || !usb_config)
            return 0;
        if (!pol_alt_allowed(SETUPDAT[2], usb_high_speed(), ALT_MASK))
            return 0;
        /* always re-applied, also for the current alt (USB: toggles reset on
         * every SET_INTERFACE; the vendor skipped it for the same alt) */
        apply_alt(SETUPDAT[2]);
        toggle_reset_all();
        return 1;

    default: /* SET_ADDRESS is done by the core; SET_DESCRIPTOR, SYNCH_FRAME: no */
        return 0;
    }
}

static void handle_setup(void)
{
    uint8_t r = std_request();
    if (r == 0)
        EP0CS |= bmEPSTALL;
    if (r != 2)
        EP0CS |= bmHSNAK;
}

#if BOARD_RENUMERATE
static void renumerate(void)
{
    USBCS |= 0x0A;   /* DISCON | RENUM: we own EP0 from now on */
    delay_ms(RENUM_DISCON_MS);
    USBIRQ = 0xFF;
    EPIRQ = 0xFF;
    EXIF &= (uint8_t)~bmEXIF_USBINT;
    USBCS &= (uint8_t)~0x08;
}
#endif

/* Take over (or start) the USB side. Interrupts are off on entry. */
void usb_start(void)
{
    uint8_t irq;
    uint8_t alt = 0;

    INTSETUP = 0;           /* no autovectoring: our 0x0043 is a plain LJMP (the vendor set AV2EN) */
    usb_config = 0;
#if BOARD_TAKEOVER
    usb_config = 1;         /* loaded on an enumerated, configured device */
    if (fx2fw_info[FX2FW_INFO_OFF_FLAGS] & FX2FW_INFO_FLAG_STATE) {
        usb_config = fx2fw_info[FX2FW_INFO_OFF_CONFIG] ? 1 : 0;
        alt = fx2fw_info[FX2FW_INFO_OFF_ALT];
        if (!pol_alt_allowed(alt, usb_high_speed(), ALT_MASK))
            alt = 0;
    }
#endif
    /* IFCONFIG is not written (inherited; see usb_ifconfig_write). */
    apply_alt(alt);         /* FIFORESET included; data toggles untouched */
    desc_speed(usb_high_speed());

    /* Pending requests survive the CPU reset (TRM 7.4). Clear them, but keep
     * a SETUP that arrived while the 8051 was held: it is still waiting. */
    EXIF &= (uint8_t)~bmEXIF_USBINT; /* first: a request landing after the read below re-raises INT2 */
    irq = USBIRQ;
    USBIRQ = irq;           /* clear what was read: a request arriving now stays pending (ISR) */
    EPIRQ = 0xFF;
    usb_ev = (irq & bmSUDAV) ? EV_SUDAV : 0;
    if (SETUPDAT[1] == 0xA0)
        usb_ev = 0;         /* the core's own loader request (the one that started us): not ours */
    EPIE = 0;
    USBIE = bmSUDAV | bmSUSP | bmURES | bmHSGRANT;
#if BOARD_RENUMERATE
    usb_ev = 0;
    renumerate();
#endif
    EUSB = 1;
}

void usb_poll(void)
{
    uint8_t ev;
    EA = 0;
    ev = usb_ev;
    usb_ev = 0;
    EA = 1;
    if (ev & EV_URES) {
        usb_config = 0;
        remote_wakeup = 0;
        apply_alt(0);
        desc_speed(usb_high_speed());
#if VARIANT_FULL
        fpga_abort();
        pa3_hold();
#endif
    }
    if (ev & EV_HS)
        desc_speed(usb_high_speed());
    /* EV_SUSP: ignored; the board is not put into low-power suspend. */
    if (ev & EV_SUDAV)
        handle_setup();
}
