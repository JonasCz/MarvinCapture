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

/* Which models can do which output (marvin_hw_model_can_output), and how -d picks a unit
 * (marvin_devsel_pick) and the device table prints (marvin_devsel_table_text). No hardware. */

#include "marvin_devsel.h"
#include "marvin_settings.h"
#include "../core/marvin_hw_lock.h"

#include <stdio.h>
#include <string.h>

static int g_failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: %s ", __LINE__, #c); printf(__VA_ARGS__); \
                                       printf("\n"); g_failures++; } } while (0)

static marvin_device_info_t dev(const char *id, uint16_t pid, marvin_dev_state_t st, const char *serial)
{
    marvin_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.size = sizeof(d);
    snprintf(d.id, sizeof(d.id), "%s", id);
    const marvin_hw_model_t *m = marvin_hw_model_lookup(pid);
    snprintf(d.name, sizeof(d.name), "%s", m ? m->name : "?");
    d.vid = 0x2304;
    d.pid = pid;
    d.state = st;
    snprintf(d.serial, sizeof(d.serial), "%s", serial);
    return d;
}

/* stands in for the short open that reads a free unit's GUID: counts who was asked */
static int g_probes, g_probes_other;
static int fake_prober(const char *id, uint32_t *hi, uint32_t *lo)
{
    g_probes++;
    if (strcmp(id, "usb:91-3") != 0)
        g_probes_other++;
    *hi = 0x00112233;
    *lo = 0x44556677;
    return 1;
}

static marvin_hw_enum_entry_t entry(const char *id, marvin_hw_enum_state_t st)
{
    marvin_hw_enum_entry_t e;
    memset(&e, 0, sizeof(e));
    snprintf(e.id, sizeof(e.id), "%s", id);
    snprintf(e.name, sizeof(e.name), "Pinnacle Studio 510-USB");
    e.vid = 0x2304;
    e.pid = 0x0223;
    e.state = st;
    e.usb_address = 7;
    return e;
}

/* The unit a session opened holds, for the CLI's "Device:" line: by usb: id no other unit is
 * probed (opened to read its serial); by serial or by default the free units are, as before. */
static void test_open_unit_info(void)
{
    CHECK(marvin_devsel_is_explicit_id("usb:2-3"), "usb id");
    CHECK(!marvin_devsel_is_explicit_id(NULL) && !marvin_devsel_is_explicit_id("") &&
          !marvin_devsel_is_explicit_id("first"), "default");
    CHECK(!marvin_devsel_is_explicit_id("0011223344556677") && !marvin_devsel_is_explicit_id("0011223344aabbCC"),
          "serial");
    CHECK(!marvin_devsel_is_explicit_id("replay:x.dv") && !marvin_devsel_is_explicit_id("fd:5"), "replay / fd");

    /* usb:91-3 is the unit this process holds (its lock, with the GUID published); 91-1 and
     * 91-2 are free */
    marvin_hw_lock_t *lock = NULL;
    if (marvin_hw_lock_acquire("usb:91-3", &lock) != MARVIN_HW_OK) {
        CHECK(0, "cannot take the test lock");
        return;
    }
    marvin_hw_lock_update(lock, MARVIN_HW_LOCK_READY, 0x0A0B0C0D, 0x01020304);
    marvin_hw_enum_entry_t e[3] = { entry("usb:91-1", MARVIN_HW_ENUM_READY),
                                   entry("usb:91-2", MARVIN_HW_ENUM_READY),
                                   entry("usb:91-3", MARVIN_HW_ENUM_IN_USE) };
    marvin_device_info_t d;

    marvin_devsel_set_prober(fake_prober);
    g_probes = g_probes_other = 0;
    CHECK(marvin_devsel_open_unit_info(e, 3, "usb:91-3", &d) == 1, "found by id");
    CHECK(!strcmp(d.id, "usb:91-3") && d.state == MARVIN_DEV_OPEN_HERE, "the open unit: %s %d", d.id, (int)d.state);
    CHECK(!strcmp(d.serial, "0A0B0C0D01020304"), "serial from the lock record: %s", d.serial);
    CHECK(g_probes == 0, "by usb: id nothing is probed (%d probes)", g_probes);

    marvin_devsel_set_prober(fake_prober);  /* clears the cache */
    g_probes = g_probes_other = 0;
    CHECK(marvin_devsel_open_unit_info(e, 3, "0A0B0C0D01020304", &d) == 1 && !strcmp(d.id, "usb:91-3"),
          "found by serial");
    CHECK(g_probes_other == 2, "by serial the free units are probed as before (%d)", g_probes_other);

    marvin_devsel_set_prober(fake_prober);
    g_probes = g_probes_other = 0;
    CHECK(marvin_devsel_open_unit_info(e, 3, NULL, &d) == 1 && !strcmp(d.id, "usb:91-3"), "found by default");
    CHECK(g_probes_other == 2, "by default the free units are probed as before (%d)", g_probes_other);

    marvin_devsel_set_prober(fake_prober);
    g_probes = 0;
    CHECK(marvin_devsel_open_unit_info(e, 3, "usb:91-1", &d) == 0, "a free unit named by id is not open here");
    CHECK(g_probes == 0, "and is not probed either (%d)", g_probes);

    marvin_hw_lock_release(lock);
    marvin_devsel_set_prober(NULL);
}

/* A lookup by serial (marvin_session.c resolve_serial) and the listing share one cache: a unit
 * read once is not opened again while it stays plugged in (same port, same USB address); a busy
 * unit is not cached and is asked again; a replug (new address) reads it again. */
static int g_busy;
static int busy_prober(const char *id, uint32_t *hi, uint32_t *lo)
{
    (void)id; (void)hi; (void)lo;
    g_busy++;
    return -1;
}

static void test_probe_serial_cache(void)
{
    marvin_hw_enum_entry_t e = entry("usb:92-1", MARVIN_HW_ENUM_READY);
    char serial[17];
    marvin_device_info_t d;

    marvin_devsel_set_prober(fake_prober);
    g_probes = 0;
    CHECK(marvin_devsel_probe_serial(&e, serial) == 0 && !strcmp(serial, "0011223344556677"), "read: %s", serial);
    CHECK(marvin_devsel_probe_serial(&e, serial) == 0 && !strcmp(serial, "0011223344556677"), "cached: %s", serial);
    marvin_devsel_fill_info(&e, &d);
    CHECK(!strcmp(d.serial, "0011223344556677"), "the listing has it: %s", d.serial);
    CHECK(g_probes == 1, "the unit was asked once (%d)", g_probes);

    e.usb_address = 8;   /* replugged */
    CHECK(marvin_devsel_probe_serial(&e, serial) == 0 && g_probes == 2, "a replug reads it again (%d)", g_probes);

    marvin_devsel_set_prober(busy_prober);
    g_busy = 0;
    CHECK(marvin_devsel_probe_serial(&e, serial) == 1 && !serial[0], "busy");
    CHECK(marvin_devsel_probe_serial(&e, serial) == 1 && g_busy == 2, "busy is asked again (%d)", g_busy);
    marvin_devsel_set_prober(NULL);
}

/* the Windows driver check of the device listing (marvin_hw_enum.c), without Windows: the port
 * chain from a Plug and Play location path, and which driver services libusb can open */
static void test_driver_check_parts(void)
{
    uint8_t p[8];
    CHECK(marvin_hw_enum_location_ports("PCIROOT(0)#PCI(1400)#USBROOT(0)#USB(2)#USB(1)", p, 8) == 2 &&
          p[0] == 2 && p[1] == 1, "two ports");
    CHECK(marvin_hw_enum_location_ports("PCIROOT(0)#PCI(0801)#PCI(0004)#USBROOT(0)#USB(12)", p, 8) == 1 &&
          p[0] == 12, "one port");
    CHECK(marvin_hw_enum_location_ports("ACPI(_SB_)#ACPI(PCI0)", p, 8) == -1, "not USB");
    CHECK(marvin_hw_enum_location_ports("PCIROOT(0)#USBROOT(0)#USB(x)", p, 8) == -1, "malformed");
    CHECK(marvin_hw_enum_location_ports(NULL, p, 8) == -1, "NULL");
    CHECK(marvin_hw_enum_service_state("WinUSB") == MARVIN_HW_ENUM_READY &&
          marvin_hw_enum_service_state("winusb") == MARVIN_HW_ENUM_READY &&
          marvin_hw_enum_service_state("libusbK") == MARVIN_HW_ENUM_READY &&
          marvin_hw_enum_service_state("libusb0") == MARVIN_HW_ENUM_READY, "libusb drivers");
    CHECK(marvin_hw_enum_service_state("MarvinAVS") == MARVIN_HW_ENUM_NO_DRIVER &&
          marvin_hw_enum_service_state("usbccgp") == MARVIN_HW_ENUM_NO_DRIVER &&
          marvin_hw_enum_service_state("") == MARVIN_HW_ENUM_NO_DRIVER &&
          marvin_hw_enum_service_state(NULL) == MARVIN_HW_ENUM_NO_DRIVER, "other or no driver");
}

/* --list-devices -d ID: only the unit -d names (round 13: it listed every unit) */
static void test_filter(void)
{
    marvin_device_info_t d[4];
    d[0] = dev("usb:1-1", 0x0213, MARVIN_DEV_READY, "00308D1203AD82FB");
    d[1] = dev("usb:2-1", 0x0212, MARVIN_DEV_READY, "0030AB1203AD8300");
    d[2] = dev("usb:3-1", 0x0223, MARVIN_DEV_IN_USE, "");
    d[3] = dev("usb:4-1", 0x0213, MARVIN_DEV_READY, "00308D1200000001");
    CHECK(marvin_devsel_filter(d, 4, NULL) == 4 && marvin_devsel_filter(d, 4, "") == 4 &&
          marvin_devsel_filter(d, 4, "first") == 4, "no -d: all");
    marvin_device_info_t f[4];
    memcpy(f, d, sizeof(d));
    CHECK(marvin_devsel_filter(f, 4, "usb:3-1") == 1 && strcmp(f[0].id, "usb:3-1") == 0, "by id");
    memcpy(f, d, sizeof(d));
    CHECK(marvin_devsel_filter(f, 4, "61702907") == 1 && strcmp(f[0].id, "usb:1-1") == 0, "by label serial");
    memcpy(f, d, sizeof(d));
    CHECK(marvin_devsel_filter(f, 4, "61702907") == 1 && strcmp(f[0].id, "usb:1-1") == 0, "by the last 8 digits");
    memcpy(f, d, sizeof(d));
    CHECK(marvin_devsel_filter(f, 4, "0030ab1203ad8300") == 1 && strcmp(f[0].id, "usb:2-1") == 0, "by GUID, any case");
    memcpy(f, d, sizeof(d));
    CHECK(marvin_devsel_filter(f, 4, "usb:9-9") == 0, "no such id: none");
    memcpy(f, d, sizeof(d));
    CHECK(marvin_devsel_filter(f, 4, "12345678") == 0, "no such serial: none");
    CHECK(marvin_devsel_filter(NULL, 4, "usb:1-1") == 0 && marvin_devsel_filter(f, 0, "usb:1-1") == 0, "nothing in");
    /* a label (settings.ini in the working directory); without the file no unit has one */
    marvin_settings_set_dir("test_marvin_devsel_settings");
    char path[1024], table[2048];
    CHECK(marvin_settings_default_path(path, sizeof(path)) == 0, "settings path");
    remove(path);
    memcpy(f, d, sizeof(d));
    CHECK(marvin_devsel_filter(f, 4, "MV890") == 0, "no settings file: no label");
    marvin_settings_kv_t kv = { "dev_00308D1203AD82FB.label", "MV890" };
    CHECK(marvin_settings_update(path, &kv, 1) == 0, "label stored");
    memcpy(f, d, sizeof(d));
    CHECK(marvin_devsel_filter(f, 4, "mv890") == 1 && strcmp(f[0].id, "usb:1-1") == 0, "by label, any case");
    marvin_devsel_table_text(table, sizeof(table), d, 4, 4, -1, NULL, NULL);
    CHECK(strstr(table, "label") && strstr(table, "MV890"), "label listed");
    remove(path);
    marvin_settings_set_dir(NULL);
}

int main(void)
{
    test_driver_check_parts();
    test_open_unit_info();
    test_probe_serial_cache();
    test_filter();

    /* the capability rule */
    CHECK(marvin_hw_model_can_output(0x0212, MARVIN_HW_OUT_ANALOG), "700-USB analog");
    CHECK(marvin_hw_model_can_output(0x0224, MARVIN_HW_OUT_ANALOG), "710-USB analog");
    CHECK(marvin_hw_model_can_output(0x0206, MARVIN_HW_OUT_ANALOG), "Deluxe analog");
    CHECK(!marvin_hw_model_can_output(0x0213, MARVIN_HW_OUT_ANALOG), "500-USB analog");
    CHECK(!marvin_hw_model_can_output(0x0223, MARVIN_HW_OUT_ANALOG), "510-USB analog");
    CHECK(!marvin_hw_model_can_output(0x9999, MARVIN_HW_OUT_ANALOG), "unknown pid analog");
    for (int i = 0; i < marvin_hw_model_table_count; i++) {
        uint16_t pid = marvin_hw_model_table[i].pid;
        CHECK(marvin_hw_model_can_output(pid, MARVIN_HW_OUT_DV), "DV out of %04x", pid);
        CHECK(marvin_hw_model_table[i].analog_out == marvin_hw_model_can_output(pid, MARVIN_HW_OUT_ANALOG),
              "analog out agrees with the table for %04x", pid);
    }
    CHECK(!marvin_hw_model_can_output(0x9999, MARVIN_HW_OUT_DV), "unknown pid DV");

    marvin_device_info_t d[4] = {
        dev("usb:2-1", 0x0223, MARVIN_DEV_READY, "AAAAAAAA00000000"),
        dev("usb:2-2", 0x0223, MARVIN_DEV_IN_USE, "00000000BBBBBBBB"),
        dev("usb:3-1", 0x0212, MARVIN_DEV_IN_USE, "00000000CCCCCCCC"),
        dev("usb:3-2", 0x0224, MARVIN_DEV_READY, ""),
    };
    d[2].owner_pid = 4242;
    char err[300];
    int idx = -1;

    /* no -d: the first free unit that can */
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_ANALOG, NULL, &idx, err, sizeof(err)) == 0 && idx == 3,
          "first analog: %d %s", idx, err);
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_DV, "first", &idx, err, sizeof(err)) == 0 && idx == 0,
          "first DV: %d", idx);
    CHECK(marvin_devsel_pick(d, 3, MARVIN_HW_OUT_ANALOG, "", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "no free device"), "all capable busy: %s", err);
    CHECK(marvin_devsel_pick(d, 2, MARVIN_HW_OUT_ANALOG, NULL, &idx, err, sizeof(err)) != 0 &&
          strstr(err, "no device"), "no capable: %s", err);
    CHECK(marvin_devsel_pick(d, 0, MARVIN_HW_OUT_DV, NULL, &idx, err, sizeof(err)) != 0, "no units");

    /* an id */
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_ANALOG, "usb:3-2", &idx, err, sizeof(err)) == 0 && idx == 3,
          "id");
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_ANALOG, "usb:2-1", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "cannot do") && strstr(err, "usb:3-2"), "510 cannot analog, names the one that can: %s", err);
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_ANALOG, "usb:3-1", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "in use") && strstr(err, "4242"), "busy: %s", err);
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_DV, "usb:2-2", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "in use"), "busy DV");
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_DV, "usb:9-9", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "usb:9-9") && strstr(err, "--list-devices"), "unknown id: %s", err);

    /* a serial, any letter case */
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_DV, "aaaaaaaa00000000", &idx, err, sizeof(err)) == 0 && idx == 0,
          "serial lower case");
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_DV, "2863311530", &idx, err, sizeof(err)) == 0 && idx == 0,
          "serial as on the label");
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_ANALOG, "AAAAAAAA00000000", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "cannot do"), "serial of an incapable unit");
    CHECK(marvin_devsel_pick(d, 4, MARVIN_HW_OUT_DV, "0123456789ABCDEF", &idx, err, sizeof(err)) != 0 &&
          strstr(err, "serial") && strstr(err, "did not tell"), "unknown serial, one unit unknown: %s", err);
    CHECK(marvin_devsel_looks_like_serial("0123456789abcdef") && !marvin_devsel_looks_like_serial("usb:2-1") &&
          !marvin_devsel_looks_like_serial("0123456789abcde") && !marvin_devsel_looks_like_serial("0123456789abcdeg"),
          "looks_like_serial");

    /* the serial as on the box label: the GUID's low word in decimal (the label's last 8 digits) */
    {
        char b[64];
        marvin_devsel_serial_text("00308d1203ad82fb", b, sizeof(b));
        CHECK(!strcmp(b, "61702907"), "500-USB label serial: %s", b);
        /* as real devices enumerate it: stored (EEPROM) byte order, low byte first */
        marvin_devsel_serial_text("FB82AD03128D3000", b, sizeof(b));
        CHECK(!strcmp(b, "61702907"), "500-USB, stored order: %s", b);
        marvin_devsel_serial_text("36959603128D3000", b, sizeof(b));
        CHECK(!strcmp(b, "60200246"), "700-USB, stored order: %s", b);
        CHECK(marvin_devsel_serial_matches("FB82AD03128D3000", "61702907") &&
              marvin_devsel_serial_matches("FB82AD03128D3000", "241000845161702907"), "stored order matches label");
        marvin_devsel_serial_text("00308D1200000007", b, sizeof(b));
        CHECK(!strcmp(b, "00000007"), "zero-padded: %s", b);
        marvin_devsel_serial_text("ffff01010909a4a4", b, sizeof(b));
        CHECK(!strcmp(b, "16908287 (not unique)"), "Deluxe constant flagged: %s", b);
        /* the Deluxe's GUID from its ID EEPROM (00308d12:0288dbfe, label 203560741542523646), in the
         * stored order marvin_hw_deluxe_guid_parse gives (tests/test_fx2fw_client.c) */
        marvin_devsel_serial_text("FEDB8802128D3000", b, sizeof(b));
        CHECK(!strcmp(b, "42523646"), "Deluxe from its EEPROM: %s", b);
        CHECK(marvin_devsel_serial_unique("FEDB8802128D3000"), "Deluxe EEPROM GUID is unique");
        CHECK(marvin_devsel_serial_matches("FEDB8802128D3000", "42523646") &&
              marvin_devsel_serial_matches("FEDB8802128D3000", "42523646") &&
              marvin_devsel_serial_matches("FEDB8802128D3000", "203560741542523646") &&
              !marvin_devsel_serial_matches("FEDB8802128D3000", "61702907"), "Deluxe -d by label");
        CHECK(!marvin_devsel_serial_unique("FFFF01010909A4A4") && marvin_devsel_serial_unique("00308D1203AD82FB"),
              "unique");
        marvin_devsel_serial_text("REPLAY", b, sizeof(b));
        CHECK(!strcmp(b, "REPLAY"), "not a GUID: as is");
        marvin_devsel_serial_text("", b, 4);
        CHECK(b[0] == 0, "empty");
        marvin_devsel_serial_text("00308d1203ad82fb", b, 6);
        CHECK(strlen(b) == 5, "cut to the buffer");

        CHECK(marvin_devsel_looks_like_serial("61702907") && marvin_devsel_looks_like_serial("61702907") &&
              marvin_devsel_looks_like_serial("241000845161702907") && !marvin_devsel_looks_like_serial("6170290") &&
              !marvin_devsel_looks_like_serial("....61702907") && !marvin_devsel_looks_like_serial("1"),
              "label forms");
        const char *g = "00308D1203AD82FB";
        CHECK(marvin_devsel_serial_matches(g, "00308d1203ad82fb") && marvin_devsel_serial_matches(g, "61702907") &&
              marvin_devsel_serial_matches(g, "61702907") && marvin_devsel_serial_matches(g, "241000845161702907"),
              "matches: hex, digits, shown text, whole label number");
        CHECK(!marvin_devsel_serial_matches(g, "61702908") && !marvin_devsel_serial_matches(g, "161702907") &&
              !marvin_devsel_serial_matches(g, "241000845161702908") && !marvin_devsel_serial_matches("", "61702907") &&
              !marvin_devsel_serial_matches(g, "usb:2-1"), "no match");
        CHECK(marvin_devsel_serial_matches("FFFF01010909A4A4", "16908287"), "Deluxe digits");
    }

    /* the table */
    char t[2048];
    int nd = 9, hub = 9;
    CHECK(marvin_devsel_table_text(t, sizeof(t), d, 4, 4, MARVIN_HW_OUT_ANALOG, &nd, &hub) == 4 && !nd && !hub,
          "rows");
    CHECK(strstr(t, "analog out") && strstr(t, "usb:3-1") && strstr(t, "in use (pid 4242)"), "table: %s", t);
    CHECK(strstr(t, "2863311530") && !strstr(t, "AAAAAAAA") && !strstr(t, "aaaaaaaa"),
          "table: the serial as on the label, no hex: %s", t);
    char *l = strstr(t, "usb:2-1");
    CHECK(l && strstr(l, " no "), "510 analog: no");
    l = strstr(t, "usb:3-2");
    CHECK(l && strstr(l, " yes "), "710 analog: yes");
    CHECK(marvin_devsel_table_text(t, sizeof(t), d, 4, 4, -1, NULL, NULL) == 4 && !strstr(t, "out ") &&
          strstr(t, "serial") && strstr(t, "usb:2-1"), "no column for the capture CLI");
    d[1].state = MARVIN_DEV_NO_DRIVER;
    d[0].hub_depth = 1;
    marvin_devsel_table_text(t, sizeof(t), d, 4, 4, MARVIN_HW_OUT_DV, &nd, &hub);
    CHECK(nd == 1 && hub == 1 && strstr(t, "DV out") && strstr(t, "no driver") && strstr(t, "behind USB hub"),
          "no driver / hub flags");
    marvin_devsel_table_text(t, sizeof(t), d, 0, 0, MARVIN_HW_OUT_DV, NULL, NULL);
    CHECK(!strcmp(t, "No devices found.\n"), "empty");
    marvin_devsel_table_text(t, 40, d, 4, 4, MARVIN_HW_OUT_DV, NULL, NULL);
    CHECK(strlen(t) < 40, "text is cut to the buffer");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_devsel: ok\n");
    return 0;
}
