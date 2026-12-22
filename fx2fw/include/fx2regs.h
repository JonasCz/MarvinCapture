/*
 * MarvinCapture FX2 firmware - EZ-USB FX2/FX2LP register definitions (sdcc, mcs51).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Our own header (no fx2lib). Addresses and bit names from the EZ-USB Technical
 * Reference Manual 001-13670 Rev. *G (docs/datasheets), chapter 15 "Registers".
 * Only what this firmware uses is listed.
 */
#ifndef FX2REGS_H
#define FX2REGS_H

#define XREG(addr, name) __xdata __at(addr) volatile unsigned char name

/* ---- SFRs (TRM 15.2) ---- */
__sfr __at(0x80) IOA;
__sfr __at(0x81) SP;
__sfr __at(0x82) DPL;
__sfr __at(0x83) DPH;
__sfr __at(0x86) DPS;
__sfr __at(0x87) PCON;
__sfr __at(0x8E) CKCON;
__sfr __at(0x90) IOB;
__sfr __at(0x91) EXIF;
__sfr __at(0x92) MPAGE;
__sfr __at(0x9A) AUTOPTR1H;
__sfr __at(0x9B) AUTOPTR1L;
__sfr __at(0x9D) AUTOPTRH2;
__sfr __at(0x9E) AUTOPTRL2;
__sfr __at(0xA0) IOC;
__sfr __at(0xA8) IE;
__sfr __at(0xAF) AUTOPTRSETUP;
__sfr __at(0xB0) IOD;
__sfr __at(0xB1) IOE;
__sfr __at(0xB2) OEA;
__sfr __at(0xB3) OEB;
__sfr __at(0xB4) OEC;
__sfr __at(0xB5) OED;
__sfr __at(0xB6) OEE;
__sfr __at(0xC0) SCON1;
__sfr __at(0xC1) SBUF1;
__sfr __at(0xC8) T2CON;   /* Timer 2 (TRM 15.2): LED engine */
__sfr __at(0xCA) RCAP2L;
__sfr __at(0xCB) RCAP2H;
__sfr __at(0xCC) TL2;
__sfr __at(0xCD) TH2;
__sfr __at(0xD0) PSW;
__sfr __at(0xE0) ACC;
__sfr __at(0xE8) EIE;

/* bit-addressable port pins (IOA 0x80, IOD 0xB0) */
__sbit __at(0x80) PA0;
__sbit __at(0x81) PA1;
__sbit __at(0x82) PA2;
__sbit __at(0x83) PA3;
__sbit __at(0x87) PA7;
__sbit __at(0xB0) PD0;
__sbit __at(0xB1) PD1;
__sbit __at(0xB2) PD2;
__sbit __at(0xB3) PD3;
__sbit __at(0xB4) PD4;
__sbit __at(0xB5) PD5;
__sbit __at(0xB6) PD6;
__sbit __at(0xB7) PD7;
__sbit __at(0xAF) EA;
__sbit __at(0xAD) ET2;    /* IE.5: Timer 2 interrupt enable */
__sbit __at(0xCF) TF2;    /* T2CON.7: Timer 2 overflow (cleared by software) */
__sbit __at(0xC1) TI1;     /* SCON1.1 */
__sbit __at(0xE8) EUSB;   /* EIE.0: INT2 (USB) enable */
__sbit __at(0xE9) EI2C;   /* EIE.1: I2C interrupt enable (we poll; kept 0) */

#define bmEXIF_USBINT 0x10 /* EXIF.4: INT2 request flag */

/* ---- XDATA registers (TRM 15.4 ff.) ---- */
XREG(0xE600, CPUCS);
XREG(0xE601, IFCONFIG);
XREG(0xE602, PINFLAGSAB);
XREG(0xE603, PINFLAGSCD);
XREG(0xE604, FIFORESET);
XREG(0xE609, FIFOPINPOLAR);
XREG(0xE60A, REVID);
XREG(0xE60B, REVCTL);
XREG(0xE610, EP1OUTCFG);
XREG(0xE611, EP1INCFG);
XREG(0xE612, EP2CFG);
XREG(0xE613, EP4CFG);
XREG(0xE614, EP6CFG);
XREG(0xE615, EP8CFG);
XREG(0xE618, EP2FIFOCFG);
XREG(0xE619, EP4FIFOCFG);
XREG(0xE61A, EP6FIFOCFG);
XREG(0xE61B, EP8FIFOCFG);
XREG(0xE620, EP2AUTOINLENH);
XREG(0xE621, EP2AUTOINLENL);
XREG(0xE622, EP4AUTOINLENH);
XREG(0xE623, EP4AUTOINLENL);
XREG(0xE624, EP6AUTOINLENH);
XREG(0xE625, EP6AUTOINLENL);
XREG(0xE626, EP8AUTOINLENH);
XREG(0xE627, EP8AUTOINLENL);
XREG(0xE648, INPKTEND);
XREG(0xE649, OUTPKTEND);
XREG(0xE685, USBFRAMEL);  /* low byte of the last SOF frame number */
XREG(0xE65C, USBIE);
XREG(0xE65D, USBIRQ);
XREG(0xE65E, EPIE);
XREG(0xE65F, EPIRQ);
XREG(0xE662, USBERRIE);
XREG(0xE663, USBERRIRQ);
XREG(0xE668, INTSETUP);
XREG(0xE670, PORTACFG);
XREG(0xE671, PORTCCFG);
XREG(0xE672, PORTECFG);
XREG(0xE678, I2CS);
XREG(0xE679, I2DAT);
XREG(0xE67A, I2CTL);
XREG(0xE680, USBCS);
XREG(0xE683, TOGCTL);
XREG(0xE68A, EP0BCH);
XREG(0xE68B, EP0BCL);
XREG(0xE68D, EP1OUTBC);
XREG(0xE68F, EP1INBC);
XREG(0xE690, EP2BCH);
XREG(0xE691, EP2BCL);
XREG(0xE6A0, EP0CS);
XREG(0xE6A1, EP1OUTCS);
XREG(0xE6A2, EP1INCS);
XREG(0xE6A3, EP2CS);
XREG(0xE6A4, EP4CS);
XREG(0xE6A5, EP6CS);
XREG(0xE6A6, EP8CS);
XREG(0xE6B3, SUDPTRH);
XREG(0xE6B4, SUDPTRL);
XREG(0xE6B5, SUDPTRCTL);

XREG(0xE6F4, GPIFREADYSTAT); /* b0: the RDY0 / SLRD pin */

__xdata __at(0xE6B8) volatile unsigned char SETUPDAT[8];
__xdata __at(0xE740) volatile unsigned char EP0BUF[64];
__xdata __at(0xE780) volatile unsigned char EP1OUTBUF[64];
__xdata __at(0xE7C0) volatile unsigned char EP1INBUF[64];
__xdata __at(0xF000) volatile unsigned char EP2FIFOBUF[1024];

/* ---- bit masks ---- */
/* USBIE / USBIRQ (TRM 15.11) */
#define bmSUDAV   0x01
#define bmSOF     0x02
#define bmSUTOK   0x04
#define bmSUSP    0x08
#define bmURES    0x10
#define bmHSGRANT 0x20
#define bmEP0ACK  0x40
/* USBCS */
#define bmHSM     0x80
/* EP0CS / EPxCS */
#define bmHSNAK   0x80
#define bmEPSTALL 0x01
#define bmEPBUSY  0x02   /* EP1OUTCS/EP1INCS */
#define bmEPEMPTY 0x04   /* EP2CS..EP8CS */
#define bmEPFULL  0x08
/* TOGCTL */
#define bmTOG_IO  0x10
#define bmTOG_R   0x20
/* I2CS (TRM 15.8 / ch. 13) */
#define bmI2C_START  0x80
#define bmI2C_STOP   0x40
#define bmI2C_LASTRD 0x20
#define bmI2C_BERR   0x04
#define bmI2C_ACK    0x02
#define bmI2C_DONE   0x01
/* I2CTL */
#define bm400KHZ  0x01
/* CPUCS */
#define bmCLKSPD  0x18
#define bmCLKSPD48 0x10
/* FIFORESET */
#define bmNAKALL  0x80
/* OUTPKTEND */
#define bmSKIP    0x80

/* Synchronisation delay after writes to FIFO/IFCLK-domain registers
 * (TRM 15.14; 4 instruction cycles at IFCLK 30 MHz and a 48 MHz CPU). sdas takes
 * `;` as a comment, so this is ONE nop; the DPTR load (3) and the MOVX of the next
 * register access supply the rest. */
#define SYNCDELAY __asm nop; nop; nop; nop; __endasm

#endif
