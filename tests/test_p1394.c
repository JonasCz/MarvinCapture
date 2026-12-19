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

/* pinnacle_1394 without a device: AV/C response matching and pinnacle_cfg's reply matching.
 * (The vendor transport's EP 0x84 parsing and its AT queue tests were removed with that transport,
 * 2026-12-19; the link over our dv image's tunnel is tested in test_p1394_tunnel.c.) */

#include "pinnacle_1394.h"
#include "pinnacle_cfg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg)                                                          \
    do {                                                                          \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);         \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

static void test_matches(void)
{
    const uint8_t play_fwd[4] = { 0x00, 0x20, 0xc3, 0x75 };
    const uint8_t r_fwd[4] = { 0x09, 0x20, 0xc3, 0x75 };
    const uint8_t r_rev[4] = { 0x09, 0x20, 0xc3, 0x65 };
    const uint8_t r_other_sub[4] = { 0x09, 0x21, 0xc3, 0x75 };
    CHECK(p1394_avc_response_matches(play_fwd, 4, r_fwd, 4), "same opcode and operand");
    CHECK(!p1394_avc_response_matches(play_fwd, 4, r_rev, 4), "another operand is another command");
    CHECK(!p1394_avc_response_matches(play_fwd, 4, r_other_sub, 4), "another subunit");
    CHECK(!p1394_avc_response_matches(play_fwd, 4, r_fwd, 3), "a response too short for the operand");

    const uint8_t state[4] = { 0x01, 0x20, 0xd0, 0x7f };
    const uint8_t r_state[4] = { 0x0c, 0x20, 0xc3, 0x75 };
    CHECK(p1394_avc_response_matches(state, 4, r_state, 4), "TRANSPORT STATE answers with the mode");

    const uint8_t tc[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    const uint8_t r_tc[8] = { 0x0c, 0x20, 0x51, 0x71, 0x00, 0x12, 0x34, 0x05 };
    const uint8_t r_tc_other[8] = { 0x0c, 0x20, 0x51, 0x70, 0x00, 0x12, 0x34, 0x05 };
    CHECK(p1394_avc_response_matches(tc, 8, r_tc, 8), "timecode status");
    CHECK(!p1394_avc_response_matches(tc, 8, r_tc_other, 8), "timecode with another subfunction");

    const uint8_t open_op[4] = { 0x01, 0xff, 0x30, 0xff };
    const uint8_t r_open[4] = { 0x0c, 0xff, 0x30, 0x07 };
    CHECK(p1394_avc_response_matches(open_op, 4, r_open, 4), "an open (0xff) operand is filled in");
    printf("ok: AV/C response matching\n");
}

static void test_cfg(void)
{
    const uint8_t op05[2] = { 0x05, 0x00 };
    const uint8_t r05[2] = { 0x05, 0x01 };
    const uint8_t r06[2] = { 0x06, 0x01 };
    CHECK(pinnacle_cfg_reply_matches(op05, 2, r05, 2), "05 answers 05");
    CHECK(!pinnacle_cfg_reply_matches(op05, 2, r06, 2), "a late 06 reply does not answer 05");
    CHECK(!pinnacle_cfg_reply_matches(op05, 2, r05, 0), "an empty reply answers nothing");
    const uint8_t op08[2] = { 0x08, 0x00 };
    const uint8_t r08[1] = { 0x08 };
    CHECK(pinnacle_cfg_reply_matches(op08, 2, r08, 1), "08's one-byte reply");

    const uint8_t guid[10] = { 0x80, 0x03, 0x08 };
    uint8_t r[20] = { 0x80, 0x03, 0x08, 0x00 };
    CHECK(pinnacle_cfg_reply_matches(guid, 10, r, 20), "80 03 08 answered");
    /* what the 500-USB and 510-USB really send (2026-11-19): 80 03 01 00, then the GUID */
    const uint8_t real[20] = { 0x80, 0x03, 0x01, 0x00, 0x0e, 0x73, 0x35, 0x00, 0x12, 0x8d, 0x30, 0x00 };
    CHECK(pinnacle_cfg_reply_matches(guid, 10, real, 20), "the real GUID reply answers 80 03 08");
    CHECK(!pinnacle_cfg_reply_matches(guid, 10, r, 8), "too short for the 8 bytes");
    r[1] = 0x00;
    CHECK(!pinnacle_cfg_reply_matches(guid, 10, r, 20), "the reply for index 0 is not index 3's");
    printf("ok: config reply matching\n");
}

int main(void)
{
    test_matches();
    test_cfg();
    printf("all pinnacle_1394 tests passed\n");
    return 0;
}
