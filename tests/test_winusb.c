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

/* ctest for pinnacle_winusb.[ch]: the search for libusb's WinUSB handle pair in its handle
 * data (pinnacle_find_handle_pair) on a synthetic block, and the no-device path. */

#include "pinnacle_winusb.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

typedef struct {
    uintptr_t want_h, want_next;
    int calls;
} acc_t;

static int accept_pair(uintptr_t h, uintptr_t next, void *user)
{
    acc_t *a = user;
    a->calls++;
    return h == a->want_h && next == a->want_next;
}

int main(void)
{
    uintptr_t mem[64];
    memset(mem, 0, sizeof(mem));
    /* what libusb 1.0.30's handle looks like on x64 (see pinnacle_winusb.c) */
    mem[0] = (uintptr_t)-1;                /* critical section: debug info, lock count */
    mem[1] = 0xffffffffu;
    mem[4] = 0x20007d0;                    /* spin count: handle-like, but rejected below */
    mem[5] = 1;                            /* claimed interfaces: not a multiple of 4 */
    mem[6] = (uintptr_t)0x174a43db010ull;  /* list links, the device: pointers, too big */
    mem[8] = (uintptr_t)0x174a444e550ull;
    mem[10] = 0x40;                        /* an event handle, say, that the check refuses */
    mem[11] = (uintptr_t)0x174a43f2060ull;
    mem[13] = 0x138;                       /* interface 0: file handle, WinUSB handle */
    mem[14] = (uintptr_t)0x174a43f5490ull;

    acc_t a = { 0x138, (uintptr_t)0x174a43f5490ull, 0 };
    long off = pinnacle_find_handle_pair(mem, sizeof(mem), accept_pair, &a);
    CHECK(off == 13 * (long)sizeof(uintptr_t));
    /* only the handle-like values were offered: 0x40 at slot 10, then the pair */
    CHECK(a.calls == 2);

    /* not there at all */
    acc_t none = { 0x99c, 1, 0 };
    CHECK(pinnacle_find_handle_pair(mem, sizeof(mem), accept_pair, &none) == -1);

    /* the pair must fit: a handle in the last slot has no neighbour to offer */
    uintptr_t tail[4] = { 0, 0, 0, 0x138 };
    acc_t t = { 0x138, 0, 0 };
    CHECK(pinnacle_find_handle_pair(tail, sizeof(tail), accept_pair, &t) == -1);
    CHECK(t.calls == 0);

    /* no device: nothing to set */
    uint8_t ep = 0x02;
    CHECK(pinnacle_winusb_pipe_timeout(NULL, &ep, 1, 3000) <= 0);

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
