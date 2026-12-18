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

/* The vendor transport after the transport split (2026-12-18) sends exactly what pinnacle_1394.c
 * sent before it. A scenario over the whole public API (link bring-up, quadlet read, camera
 * search, identity, plug connect / disconnect, blocking and async AV/C, bus reset, root, IR
 * start / stop, register reads) runs against a vendor-image emulator (p1394_vendor_emu.c); every
 * byte written to EP 0x02 and every API result is hashed. The expected values were taken from the
 * pre-split pinnacle_1394.c (commit 3e3183a) built against the same emulator.
 *
 * If you change the vendor path on purpose, or the emulator, update the expected values below
 * (the test prints the new ones) and say why in the commit. */

#include "pinnacle_1394.h"
#include "p1394_transport.h"
#include "p1394_vendor_emu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPECT_WRITES  90ul
#define EXPECT_BYTES   2340ul
#define EXPECT_HASH    0xeb02b15d9b0ed5a1ull   /* FNV-1a 64 of the EP 0x02 bytes */
#define EXPECT_RESULTS 0x9af72b757b2770edull   /* FNV-1a 64 of the API results */

#define CHECK(cond, msg)                                                          \
    do {                                                                          \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);         \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

static p1394_vendor_emu_t E;
static uint64_t g_rh = 0xcbf29ce484222325ull;

static void mix(long v)
{
    for (int i = 0; i < 8; i++) {
        g_rh ^= (uint8_t)(v >> (8 * i));
        g_rh *= 0x100000001b3ull;
    }
}

static int send_hook(void *user, const uint8_t *msg, int len)
{
    emu_write(user, msg, (size_t)len);
    return 0;
}

/* the vendor pump with the EP 0x84 read replaced by the emulator */
static int emu_pump(pinnacle_1394_t *l, unsigned timeout_ms)
{
    uint8_t buf[2048];
    (void)timeout_ms;
    int n = (int)emu_read(&E, buf, sizeof(buf));
    p1394_parse_ep84(l, buf, n);
    return n;
}

int main(void)
{
    static pinnacle_device_t dev;
    static pinnacle_1394_t link;
    pinnacle_1394_t *l = &link;
    memset(&dev, 0, sizeof(dev));
    dev.have_guid = 1;
    dev.guid_hi = 0x0e733500u;
    dev.guid_lo = 0x128d3000u;
    emu_init(&E);
    p1394_init(l, &dev);
    CHECK(l->tp == &p1394_vendor_ops, "p1394_init selects the vendor transport");
    p1394_transport_ops_t ops = p1394_vendor_ops;
    ops.pump = emu_pump;
    p1394_set_transport(l, &ops, NULL);
    l->send_hook = send_hook;
    l->send_hook_user = &E;

    uint32_t v = 0, w = 0;
    uint16_t node = 0;
    uint8_t r[64];
    mix(p1394_link_init(l));
    mix(l->local_node);
    mix(l->node_count);
    mix(p1394_read_quadlet(l, 0xffc0, 0xf0000400u, &v));
    mix(v);
    mix(p1394_find_camera(l, &node, &v));
    mix(node);
    mix(v);
    uint32_t vid = 0, mid = 0;
    char vn[32], mn[32];
    mix(p1394_read_identity(l, node, &vid, &mid, vn, sizeof vn, mn, sizeof mn));
    mix(vid);
    mix(mid);
    for (char *c = vn; *c; c++)
        mix(*c);
    CHECK(strcmp(vn, "Canon") == 0, "the camera's vendor name");
    mix(p1394_connect(l, node, &v));
    mix(v);
    mix(p1394_disconnect(l, node, &v));
    mix(v);
    const uint8_t st[4] = { 0x01, 0x20, 0xd0, 0x7f };
    const uint8_t tc[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    int n = p1394_avc(l, node, st, 4, r, sizeof r, 1000);
    mix(n);
    for (int i = 0; i < n; i++)
        mix(r[i]);
    n = p1394_avc(l, node, tc, 8, r, sizeof r, 1000);
    mix(n);
    for (int i = 0; i < n; i++)
        mix(r[i]);
    CHECK(n == 8, "a block AV/C command is answered");
    mix(p1394_bus_reset(l));
    mix(p1394_take_bus_reset(l));
    mix(p1394_take_bus_reset(l));
    mix(p1394_ensure_root(l));
    mix(p1394_ir_start(l, 63));
    mix(p1394_ir_stop(l));
    mix(p1394_reg_read(l, 0x400, &w));
    mix(w);
    mix(p1394_reg_write(l, 0x084, 0x20000u));

    const uint8_t play[4] = { 0x00, 0x20, 0xc3, 0x75 };
    mix(p1394_avc_begin(l, node, play, 4));
    int rl = 0;
    for (int i = 0; i < 200 && rl == 0; i++) {
        p1394_pump(l, 1);
        rl = p1394_avc_poll(l, r, sizeof r);
    }
    mix(rl);
    for (int i = 0; i < 20; i++) {
        p1394_pump(l, 1);
        p1394_async_service(l);
    }
    mix(l->n_owed);
    mix(p1394_reg_read_begin(l, 0x068));
    int got = 0;
    for (int i = 0; i < 20 && !got; i++) {
        p1394_pump(l, 1);
        got = p1394_reg_read_poll(l, 0x068, &w);
    }
    mix(got);
    mix(w);
    p1394_answer_owed(l);
    CHECK(l->bus_resets == 0, "the vendor transport reports no bus resets");

    printf("writes %lu bytes %lu hash %016llx results %016llx\n", E.writes, E.bytes,
           (unsigned long long)E.hash, (unsigned long long)g_rh);
    CHECK(E.writes == EXPECT_WRITES && E.bytes == EXPECT_BYTES, "the same number of EP 0x02 writes and bytes");
    CHECK(E.hash == EXPECT_HASH, "the same EP 0x02 bytes as before the transport split");
    CHECK(g_rh == EXPECT_RESULTS, "the same API results");
    printf("ok: vendor transport unchanged\n");
    return 0;
}
