/*
 * Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* Unwrap a free-running 32-bit hardware counter into 64 bits. The FPGA's uptime counter (register
 * 14-17) counts IFCLK cycles: at 48 MHz it wraps after 89.5 s, at 30 MHz after 143 s. The host
 * reads it periodically; every step between two reads must be less than one wrap (so read at
 * least every ~40 s at 48 MHz; the CLI does it each second). Header-only. */
#ifndef MARVIN_U32_UNWRAP_H
#define MARVIN_U32_UNWRAP_H

#include <stdint.h>

typedef struct {
    uint32_t last;  /* the previous raw reading */
    uint64_t total; /* cycles since the first reading (wraps accumulated) */
    int      valid; /* a first reading was taken */
} marvin_u32_unwrap_t;

static inline void marvin_u32_unwrap_feed(marvin_u32_unwrap_t *u, uint32_t raw)
{
    if (u->valid)
        u->total += (uint32_t)(raw - u->last); /* modulo 2^32: correct across one wrap */
    u->valid = 1;
    u->last = raw;
}

#endif
