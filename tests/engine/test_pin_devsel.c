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

/* Which models can do which output (pinnacle_model_can_output), and how -d picks a unit
 * (pin_devsel_pick) and the device table prints (pin_devsel_table_text). No hardware. */

#include "pin_devsel.h"
#include "pinnacle_render.h"

#include <stdio.h>
#include <string.h>

static int g_failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: %s ", __LINE__, #c); printf(__VA_ARGS__); \
                                       printf("\n"); g_failures++; } } while (0)

static pin_device_info_t dev(const char *id, uint16_t pid, pin_dev_state_t st, const char *serial)
{
    pin_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.size = sizeof(d);
    snprintf(d.id, sizeof(d.id), "%s", id);
    const pinnacle_model_t *m = pinnacle_model_lookup(pid);
    snprintf(d.name, sizeof(d.name), "%s", m ? m->name : "?");
    d.vid = 0x2304;
    d.pid = pid;
    d.state = st;
    snprintf(d.serial, sizeof(d.serial), "%s", serial);
    return d;
}

int main(void)
{
    /* the capability rule */
    CHECK(pinnacle_model_can_output(0x0212, PINNACLE_OUT_ANALOG), "700-USB analog");
    CHECK(pinnacle_model_can_output(0x0224, PINNACLE_OUT_ANALOG), "710-USB analog");
    CHECK(pinnacle_model_can_output(0x0206, PINNACLE_OUT_ANALOG), "Deluxe analog");
    CHECK(!pinnacle_model_can_output(0x0213, PINNACLE_OUT_ANALOG), "500-USB analog");
    CHECK(!pinnacle_model_can_output(0x0223, PINNACLE_OUT_ANALOG), "510-USB analog");
    CHECK(!pinnacle_model_can_output(0x9999, PINNACLE_OUT_ANALOG), "unknown pid analog");
    for (int i = 0; i < pinnacle_model_table_count; i++) {
        uint16_t pid = pinnacle_model_table[i].pid;
        CHECK(pinnacle_model_can_output(pid, PINNACLE_OUT_DV), "DV out of %04x", pid);
        CHECK(pinnacle_render_supported(pid) == pinnacle_model_can_output(pid, PINNACLE_OUT_ANALOG),
              "render_supported agrees for %04x", pid);
    }
    CHECK(!pinnacle_model_can_output(0x9999, PINNACLE_OUT_DV), "unknown pid DV");

    pin_device_info_t d[4] = {
        dev("usb:2-1", 0x0223, PIN_DEV_READY, "00000000AAAAAAAA"),
        dev("usb:2-2", 0x0223, PIN_DEV_IN_USE, "00000000BBBBBBBB"),
        dev("usb:3-1", 0x0212, PIN_DEV_IN_USE, "00000000CCCCCCCC"),
        dev("usb:3-2", 0x0224, PIN_DEV_READY, ""),
    };
    d[2].owner_pid = 4242;
    char err[300];
    int idx = -1;

    /* no -d: the first free unit that can */
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_ANALOG, NULL, &idx, err, sizeof(err)) == 0 && idx == 3,
          "first analog: %d %s", idx, err);
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_DV, "first", &idx, err, sizeof(err)) == 0 && idx == 0,
          "first DV: %d", idx);
    CHECK(pin_devsel_pick(d, 3, PINNACLE_OUT_ANALOG, "", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "no free device"), "all capable busy: %s", err);
    CHECK(pin_devsel_pick(d, 2, PINNACLE_OUT_ANALOG, NULL, &idx, err, sizeof(err)) != 0 &&
          strstr(err, "no device"), "no capable: %s", err);
    CHECK(pin_devsel_pick(d, 0, PINNACLE_OUT_DV, NULL, &idx, err, sizeof(err)) != 0, "no units");

    /* an id */
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_ANALOG, "usb:3-2", &idx, err, sizeof(err)) == 0 && idx == 3,
          "id");
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_ANALOG, "usb:2-1", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "cannot do") && strstr(err, "usb:3-2"), "510 cannot analog, names the one that can: %s", err);
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_ANALOG, "usb:3-1", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "in use") && strstr(err, "4242"), "busy: %s", err);
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_DV, "usb:2-2", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "in use"), "busy DV");
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_DV, "usb:9-9", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "usb:9-9") && strstr(err, "--list-devices"), "unknown id: %s", err);

    /* a serial, any letter case */
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_DV, "00000000aaaaaaaa", &idx, err, sizeof(err)) == 0 && idx == 0,
          "serial lower case");
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_ANALOG, "00000000AAAAAAAA", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "cannot do"), "serial of an incapable unit");
    CHECK(pin_devsel_pick(d, 4, PINNACLE_OUT_DV, "0123456789ABCDEF", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "serial") && strstr(err, "did not tell"), "unknown serial, one unit unknown: %s", err);
    CHECK(pin_devsel_looks_like_serial("0123456789abcdef") && !pin_devsel_looks_like_serial("usb:2-1") &&
          !pin_devsel_looks_like_serial("0123456789abcde") && !pin_devsel_looks_like_serial("0123456789abcdeg"),
          "looks_like_serial");

    /* the table */
    char t[2048];
    int nd = 9, hub = 9;
    CHECK(pin_devsel_table_text(t, sizeof(t), d, 4, 4, PINNACLE_OUT_ANALOG, &nd, &hub) == 4 && !nd && !hub,
          "rows");
    CHECK(strstr(t, "analog out") && strstr(t, "usb:3-1") && strstr(t, "in use (pid 4242)"), "table: %s", t);
    char *l = strstr(t, "usb:2-1");
    CHECK(l && strstr(l, " no "), "510 analog: no");
    l = strstr(t, "usb:3-2");
    CHECK(l && strstr(l, " yes "), "710 analog: yes");
    CHECK(pin_devsel_table_text(t, sizeof(t), d, 4, 4, -1, NULL, NULL) == 4 && !strstr(t, "out ") &&
          strstr(t, "serial") && strstr(t, "usb:2-1"), "no column for the capture CLI");
    d[1].state = PIN_DEV_NO_DRIVER;
    d[0].hub_depth = 1;
    pin_devsel_table_text(t, sizeof(t), d, 4, 4, PINNACLE_OUT_DV, &nd, &hub);
    CHECK(nd == 1 && hub == 1 && strstr(t, "DV out") && strstr(t, "no driver") && strstr(t, "behind USB hub"),
          "no driver / hub flags");
    pin_devsel_table_text(t, sizeof(t), d, 0, 0, PINNACLE_OUT_DV, NULL, NULL);
    CHECK(!strcmp(t, "No devices found.\n"), "empty");
    pin_devsel_table_text(t, 40, d, 4, 4, PINNACLE_OUT_DV, NULL, NULL);
    CHECK(strlen(t) < 40, "text is cut to the buffer");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_devsel: ok\n");
    return 0;
}
