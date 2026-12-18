/*
 * MarvinCapture FX2 firmware - host model test: the LED ISR vs the IOA shadow.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * s51 reads the latch for bit ops (8051 semantics), so it cannot show the FX2
 * hazard: IOx reads return the PINS (TRM 13.2) and a bit op on PA1 re-latches
 * the whole port from them. This models port A that way (pin = OE ? latch :
 * outside level) and runs every interleaving of one or two ISR passes with
 * the main-loop steps of pa3_hold (usb.c) -> ports_write (ports.c):
 *   ports_write(IOA, sh | PA3):  sh_ioa = v; IOA = v;
 *   ports_write(OEA, OEA | PA3): IOA = sh_ioa; OEA = v;
 * PA3 starts floated (OE = 0) with its outside level low. The ISR as built
 * (led.c: IOA = sh_ioa with bit 1 replaced) must leave PA3 latched and driven
 * high in every interleaving; the old `mov PA1,c` must fail in at least one
 * (shows the model sees the hazard). Second scenario, LINE fpga-blk high with
 * the driver already on (one ports_write(IOA)): the pin must be high when
 * ports_write returns; a ports_write that wrote the port before the shadow
 * (the order static_check.py forbids) lets an ISR between the two put the
 * stale shadow back until its next pass.
 */
#include <stdio.h>
#include <stdint.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

enum isr_kind { ISR_SHADOW, ISR_BIT_RMW };

struct port {
    uint8_t latch, oe, outside, sh;
    uint8_t pwm; /* the ISR's carry, alternates */
};

static uint8_t pins(const struct port *p)
{
    return (uint8_t)((p->latch & p->oe) | (p->outside & (uint8_t)~p->oe));
}

static void isr(struct port *p, enum isr_kind k)
{
    uint8_t c = (uint8_t)((p->pwm ^= 1) << 1);
    if (k == ISR_SHADOW)
        p->latch = (uint8_t)((p->sh & (uint8_t)~0x02) | c);   /* mov a,_sh_ioa; mov acc.1,c; mov _IOA,a */
    else
        p->latch = (uint8_t)((pins(p) & (uint8_t)~0x02) | c); /* mov _PA1,c on the FX2: RMW of the pins */
}

/* pa3_hold (oe_path) or a lone ports_write(IOA) as micro-steps; the ISR runs
 * before step i for every i in mask */
static void pa3_hold(struct port *p, enum isr_kind k, unsigned mask, int shadow_first, int oe_path)
{
    uint8_t v = (uint8_t)(p->sh | 0x08), step = 0;
#define STEP(stmt) do { if (mask & (1u << step)) isr(p, k); step++; stmt; } while (0)
    if (shadow_first) {
        STEP(p->sh = v);
        STEP(p->latch = v);
    } else {
        STEP(p->latch = v);
        STEP(p->sh = v);
    }
    if (oe_path) {
        STEP(p->latch = p->sh);                 /* OE path: latch from the shadow first */
        STEP(p->oe = (uint8_t)(p->oe | 0x08));  /* then the driver */
    }
    if (mask & (1u << step))
        isr(p, k);
#undef STEP
}

static int ok(const struct port *p)
{
    return (p->latch & 0x08) && (pins(p) & 0x08) && ((p->latch & (uint8_t)~0x02) == (p->sh & (uint8_t)~0x02));
}

/* 1 if PA3 is latched and driven high, the other non-PA1 bits = shadow, when
 * the main-loop sequence ends and after further ISR passes */
static int run(enum isr_kind k, unsigned mask, int shadow_first, uint8_t outside, int oe_path)
{
    struct port p = { .latch = 0x02, .oe = oe_path ? 0x02 : 0x0A, .outside = outside, .sh = 0x02, .pwm = 0 };
    int r;
    pa3_hold(&p, k, mask, shadow_first, oe_path);
    r = ok(&p);
    isr(&p, k); /* and the ISR keeps running afterwards */
    isr(&p, k);
    return r && ok(&p);
}

int main(void)
{
    unsigned mask;
    int o, bad_rmw = 0, bad_order = 0;
    for (o = 0; o < 256; o++) {
        uint8_t outside = (uint8_t)(o & ~0x08); /* PA3's floating pin reads low */
        for (mask = 0; mask < 32; mask++) {
            CHECK(run(ISR_SHADOW, mask, 1, outside, 1));
            bad_rmw += !run(ISR_BIT_RMW, mask, 1, outside, 1);
        }
        for (mask = 0; mask < 8; mask++) {
            CHECK(run(ISR_SHADOW, mask, 1, outside, 0));
            bad_order += !run(ISR_SHADOW, mask, 0, outside, 0);
        }
    }
    CHECK(bad_rmw > 0);   /* the old bit op latches the floating PA3 low (ISR between IOA and OEA) */
    CHECK(bad_order > 0); /* port before shadow: an ISR between them restores the stale shadow */
    /* the exact window the review names: ISR between the OE path's IOA and OEA writes */
    CHECK(!run(ISR_BIT_RMW, 1u << 3, 1, 0x00, 1));
    CHECK(run(ISR_SHADOW, 1u << 3, 1, 0x00, 1));
    if (fails)
        printf("test_ports_isr: %d failures\n", fails);
    else
        printf("test_ports_isr: OK (shadow ISR safe in all %d interleavings; bit-op ISR fails %d, "
               "port-before-shadow fails %d)\n", 256 * 40, bad_rmw, bad_order);
    return fails != 0;
}
