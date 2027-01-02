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

/* marvin_device_pick_initial / marvin_device_remember_value: which unit a GUI opens while it has none
 * open (start-up, device list changes), and the note it shows when that is not the unit asked
 * for / used last time. The settings (device labels) go to a temporary directory
 * (marvin_set_app_dirs), never the user's. Links src/api/marvin_api.c. */

#include "../../src/api/marvin_api.h"
#include "../../src/engine/marvin_devsel.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)
#define CHECK_STR(a, b, msg)                                                 \
    do {                                                                     \
        if (strcmp((a), (b)) != 0) {                                         \
            printf("FAIL %s:%d: %s (got \"%s\", want \"%s\")\n", __FILE__,   \
                   __LINE__, msg, (a), (b));                                 \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

/* The two 510s of the Windows bug report (docs/reference/core-runtime.md#windows-on-hardware): usb:1-8 = 82338660
 * (labelled "MV890"), usb:2-1 = 03502862. Serials as the core lists them (stored order). */
#define SER_18 "6463E804128D3000"
#define SER_21 "0E733500128D3000"
#define NAME "Pinnacle 510-USB"

static marvin_device_info_t unit(const char *id, const char *serial, marvin_dev_state_t st, uint32_t pid)
{
    marvin_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.size = sizeof(d);
    snprintf(d.id, sizeof(d.id), "%s", id);
    snprintf(d.name, sizeof(d.name), "%s", NAME);
    snprintf(d.serial, sizeof(d.serial), "%s", serial);
    d.vid = 0x2304;
    d.pid = 0x0223;
    d.state = st;
    d.owner_pid = pid;
    d.hub_depth = 0;
    return d;
}

static void temp_dirs(void)
{
    const char *tmp = getenv("TMPDIR");
#if defined(_WIN32)
    if (!tmp || !tmp[0])
        tmp = getenv("TEMP");
    long pid = (long)_getpid();
#else
    long pid = (long)getpid();
#endif
    char base[600], cfg[700], run[700], tdir[700];
    snprintf(base, sizeof(base), "%s/marvin-devpick-%ld-%ld", tmp && tmp[0] ? tmp : "/tmp", (long)time(NULL), pid);
    snprintf(cfg, sizeof(cfg), "%s/config", base);
    snprintf(run, sizeof(run), "%s/run", base);
    snprintf(tdir, sizeof(tdir), "%s/tmp", base);
    if (marvin_set_app_dirs(cfg, run, tdir) != MARVIN_OK) {
        printf("FAIL: marvin_set_app_dirs\n");
        exit(1);
    }
}

static void test_remembered(void)
{
    char note[1024];
    /* the order the Windows host listed them in does not matter */
    marvin_device_info_t l[2] = { unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0), unit("usb:2-1", SER_21, MARVIN_DEV_READY, 0) };

    CHECK(marvin_device_pick_initial(l, 2, NULL, SER_21, note, sizeof(note)) == 1, "remembered 2-1 (second listed)");
    CHECK_STR(note, "", "remembered and opened: nothing to say");
    CHECK(marvin_device_pick_initial(l, 2, NULL, SER_18, note, sizeof(note)) == 0, "remembered 1-8");
    CHECK(marvin_device_pick_initial(l, 2, NULL, "0e733500128d3000", note, sizeof(note)) == 1, "serial in any case");
    CHECK(marvin_device_pick_initial(l, 2, "", SER_21, note, sizeof(note)) == 1, "empty --device = none");
    CHECK(marvin_device_pick_initial(l, 2, NULL, "usb:2-1", note, sizeof(note)) == 1, "remembered by id (no serial then)");
    CHECK_STR(note, "", "by id: nothing to say");

    /* nothing remembered (first start): the first usable one, silently */
    CHECK(marvin_device_pick_initial(l, 2, NULL, NULL, note, sizeof(note)) == 0, "nothing remembered");
    CHECK_STR(note, "", "first start");
    CHECK(marvin_device_pick_initial(l, 2, NULL, "", note, sizeof(note)) == 0, "empty remembered");
    CHECK_STR(note, "", "empty remembered: nothing to say");

    /* present but in use by another window: never silently another one */
    l[1] = unit("usb:2-1", SER_21, MARVIN_DEV_IN_USE, 4242);
    CHECK(marvin_device_pick_initial(l, 2, NULL, SER_21, note, sizeof(note)) == 0, "remembered in use: the free one");
    CHECK_STR(note, "The device used last time, " NAME " (03502862), can't be opened: in use by another "
              "window (pid 4242). Opened " NAME " (MV890) instead.", "in use: said so");

    /* ... and nothing else free: none, and why */
    l[0] = unit("usb:1-8", SER_18, MARVIN_DEV_PREPARING, 77);
    CHECK(marvin_device_pick_initial(l, 2, NULL, SER_21, note, sizeof(note)) == -1, "nothing usable");
    CHECK_STR(note, "The device used last time, " NAME " (03502862), can't be opened: in use by another "
              "window (pid 4242).", "nothing usable: the reason only");

    /* OPEN_HERE counts as usable (the GUI has it open already) */
    l[1] = unit("usb:2-1", SER_21, MARVIN_DEV_OPEN_HERE, 0);
    CHECK(marvin_device_pick_initial(l, 2, NULL, SER_21, note, sizeof(note)) == 1, "open here");
    CHECK_STR(note, "", "open here: nothing to say");

    /* absent: the existing rule, and said so (with its label when it has one) */
    marvin_device_info_t one[1] = { unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0) };
    CHECK(marvin_device_pick_initial(one, 1, NULL, SER_21, note, sizeof(note)) == 0, "remembered absent");
    CHECK_STR(note, "The device used last time (03502862) is not connected. Opened " NAME " (MV890) instead.",
              "absent: said so");
    CHECK(marvin_device_label_set(SER_21, "usb:2-1", "NV-GS17E") == MARVIN_OK, "label 2-1");
    marvin_device_pick_initial(one, 1, NULL, SER_21, note, sizeof(note));
    CHECK_STR(note, "The device used last time (NV-GS17E) is not connected. Opened " NAME " (MV890) instead.",
              "absent: its label");
    CHECK(marvin_device_pick_initial(one, 1, NULL, "usb:2-4.3", note, sizeof(note)) == 0, "remembered id absent");
    CHECK_STR(note, "The device used last time (usb:2-4.3) is not connected. Opened " NAME " (MV890) instead.",
              "absent id: said so");
    CHECK(marvin_device_pick_initial(NULL, 0, NULL, SER_21, note, sizeof(note)) == -1, "no devices at all");
    CHECK_STR(note, "The device used last time (NV-GS17E) is not connected.", "no devices: just that");

    /* a unit whose serial is not known yet may be the remembered one: said so */
    marvin_device_info_t unk[2] = { unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0), unit("usb:2-1", "", MARVIN_DEV_IN_USE, 9) };
    CHECK(marvin_device_pick_initial(unk, 2, NULL, SER_21, note, sizeof(note)) == 0, "unknown serial");
    CHECK_STR(note, "The device used last time (NV-GS17E) is not connected. 1 connected device could not be "
              "identified yet; it may be that one. Opened " NAME " (MV890) instead.", "unknown serial: said so");
}

/* A settings file from before this version: whatever it holds, no crash, and a value this
 * version does not write is forgotten without a word. */
static void test_old_values(void)
{
    char note[1024];
    marvin_device_info_t l[2] = { unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0), unit("usb:2-1", SER_21, MARVIN_DEV_READY, 0) };
    const char *old[] = { "REPLAY", "61702907", "03502862", "241000845161702907", "MV890", "dev_x", "usb",
                          "6463E804128D30", "6463E804128D3000ZZ", "\xff\xfe\x80", "first", " " };
    for (size_t i = 0; i < sizeof(old) / sizeof(old[0]); i++) {
        CHECK(marvin_device_pick_initial(l, 2, NULL, old[i], note, sizeof(note)) == 0, old[i]);
        CHECK_STR(note, "", old[i]);
    }
    char huge[5000];
    memset(huge, 'A', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = 0;
    CHECK(marvin_device_pick_initial(l, 2, NULL, huge, note, sizeof(note)) == 0, "huge value");
    CHECK_STR(note, "", "huge value: ignored");
    memcpy(huge, "usb:", 4);
    CHECK(marvin_device_pick_initial(l, 2, huge, huge, note, sizeof(note)) == 0, "huge id");
    CHECK(strlen(note) < sizeof(note), "huge id: note cut, not overrun");

    /* a tiny / missing note buffer */
    char small[12];
    CHECK(marvin_device_pick_initial(l, 1, NULL, SER_21, small, sizeof(small)) == 0, "small note");
    CHECK(strlen(small) == sizeof(small) - 1, "small note: cut");
    CHECK(marvin_device_pick_initial(l, 1, NULL, SER_21, NULL, 0) == 0, "no note buffer");
}

static void test_wanted(void)
{
    char note[1024];
    marvin_device_info_t l[2] = { unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0), unit("usb:2-1", SER_21, MARVIN_DEV_READY, 0) };
    CHECK(marvin_device_pick_initial(l, 2, "usb:2-1", SER_18, note, sizeof(note)) == 1, "--device id beats remembered");
    CHECK_STR(note, "", "--device found");
    CHECK(marvin_device_pick_initial(l, 2, "03502862", SER_18, note, sizeof(note)) == 1, "--device label digits");
    CHECK(marvin_device_pick_initial(l, 2, "first", SER_21, note, sizeof(note)) == 0, "first: remembered not looked at");
    CHECK_STR(note, "", "first: nothing to say");

    CHECK(marvin_device_pick_initial(l, 2, "usb:9-9", SER_21, note, sizeof(note)) == 1, "--device absent: remembered");
    CHECK_STR(note, "The device asked for on the command line (usb:9-9) is not connected. Opened the device used "
              "last time, " NAME " (NV-GS17E), instead.", "--device absent: said so");
    CHECK(marvin_device_pick_initial(l, 2, "usb:9-9", NULL, note, sizeof(note)) == 0, "--device absent, none remembered");
    CHECK_STR(note, "The device asked for on the command line (usb:9-9) is not connected. Opened " NAME
              " (MV890) instead.", "--device absent: first usable");

    l[0] = unit("usb:1-8", SER_18, MARVIN_DEV_IN_USE, 5);
    CHECK(marvin_device_pick_initial(l, 2, "usb:1-8", NULL, note, sizeof(note)) == 1, "--device in use");
    CHECK_STR(note, "The device asked for on the command line, " NAME " (MV890), can't be opened: in use by "
              "another window (pid 5). Opened " NAME " (NV-GS17E) instead.", "--device in use: said so");

    /* replay: listed by its "replay:<name>" id */
    marvin_device_info_t r[2] = { unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0), unit("replay:x.dv", "REPLAY", MARVIN_DEV_READY, 0) };
    snprintf(r[1].name, sizeof(r[1].name), "Replay: x.dv");
    CHECK(marvin_device_pick_initial(r, 2, "replay:x.dv", SER_18, note, sizeof(note)) == 1, "replay by id");
    CHECK_STR(note, "", "replay: nothing to say");
}

static void test_remember_value(void)
{
    char v[64];
    marvin_device_info_t d = unit("usb:2-1", SER_21, MARVIN_DEV_OPEN_HERE, 0);
    marvin_device_remember_value(&d, v, sizeof(v));
    CHECK_STR(v, SER_21, "the serial");
    d.serial[0] = 0;
    marvin_device_remember_value(&d, v, sizeof(v));
    CHECK_STR(v, "usb:2-1", "the id without a serial");
    marvin_device_info_t r = unit("replay:x.dv", "REPLAY", MARVIN_DEV_READY, 0);
    marvin_device_remember_value(&r, v, sizeof(v));
    CHECK_STR(v, "", "a replay file is not remembered");
    marvin_device_remember_value(NULL, v, sizeof(v));
    CHECK_STR(v, "", "NULL");
    /* round trip: what is remembered is picked again */
    char note[256];
    marvin_device_info_t l[2] = { unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0), unit("usb:2-1", SER_21, MARVIN_DEV_READY, 0) };
    marvin_device_remember_value(&l[1], v, sizeof(v));
    CHECK(marvin_device_pick_initial(l, 2, NULL, v, note, sizeof(note)) == 1, "round trip");
}

/* A caller built against the marvin_device_info_t without hub_depth passes that stride. */
static void test_old_stride(void)
{
    size_t old = offsetof(marvin_device_info_t, hub_depth);
    marvin_device_info_t store[3];  /* aligned storage, filled with the older, shorter stride */
    unsigned char *buf = (unsigned char *)store;
    memset(store, 0, sizeof(store));
    marvin_device_info_t a = unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0), b = unit("usb:2-1", SER_21, MARVIN_DEV_READY, 0);
    a.size = b.size = (uint32_t)old;
    memcpy(buf, &a, old);
    memcpy(buf + old, &b, old);
    char note[256];
    CHECK(marvin_device_pick_initial((const marvin_device_info_t *)(const void *)buf, 2, NULL, SER_21, note, sizeof(note)) == 1,
          "old stride");
}

static void test_recent(void)
{
    char v[64], t[256];
    marvin_device_info_t a = unit("usb:1-8", SER_18, MARVIN_DEV_OPEN_HERE, 0);
    marvin_device_info_t b = unit("usb:2-1", "", MARVIN_DEV_OPEN_HERE, 0);
    marvin_device_info_t r = unit("replay:x.dv", "REPLAY", MARVIN_DEV_READY, 0);

    CHECK(marvin_device_recent(0, v, sizeof(v), t, sizeof(t)) == 0, "nothing stored");
    marvin_device_recent_add(&a);
    marvin_device_recent_add(&r);
    CHECK(marvin_device_recent(0, v, sizeof(v), t, sizeof(t)) == 0, "one unit (a replay is none): no section");

    marvin_device_recent_add(&b);
    CHECK(marvin_device_recent(0, v, sizeof(v), t, sizeof(t)) == 1, "newest");
    CHECK_STR(v, "usb:2-1", "no serial: the id");
    CHECK_STR(t, NAME " (usb:2-1)", "text by id");
    CHECK(marvin_device_recent(1, v, sizeof(v), t, sizeof(t)) == 1, "older");
    CHECK_STR(v, SER_18, "the serial");
    CHECK_STR(t, NAME " (MV890)", "text with the label");
    CHECK(marvin_device_recent(2, v, sizeof(v), t, sizeof(t)) == 0, "past the end");

    /* its serial is known now: the entry under the port id goes */
    snprintf(b.serial, sizeof(b.serial), "%s", SER_21);
    marvin_device_recent_add(&b);
    CHECK(marvin_device_recent(0, v, sizeof(v), t, sizeof(t)) == 1, "newest again");
    CHECK_STR(v, SER_21, "now by serial");
    CHECK(marvin_device_recent(2, v, sizeof(v), t, sizeof(t)) == 0, "still two");

    marvin_device_recent_add(&a);
    CHECK(marvin_device_recent(0, v, sizeof(v), t, sizeof(t)) == 1, "moved to the front");
    CHECK_STR(v, SER_18, "the one opened last");

    for (int i = 0; i < 8; i++) {
        char id[16];
        snprintf(id, sizeof(id), "usb:3-%d", i);
        marvin_device_info_t d = unit(id, "", MARVIN_DEV_OPEN_HERE, 0);
        snprintf(d.name, sizeof(d.name), "a;b|c");
        marvin_device_recent_add(&d);
    }
    CHECK(marvin_device_recent(4, v, sizeof(v), t, sizeof(t)) == 1, "five kept");
    CHECK_STR(t, "a b c (usb:3-3)", "separators in a name");
    CHECK(marvin_device_recent(5, v, sizeof(v), t, sizeof(t)) == 0, "no more than five");

    /* an entry an older version stored */
    snprintf(a.name, sizeof(a.name), "Pinnacle Studio 510-USB");
    marvin_device_recent_add(&a);
    CHECK(marvin_device_recent(0, v, sizeof(v), t, sizeof(t)) == 1, "old name listed");
    CHECK_STR(t, "Pinnacle 510-USB (MV890)", "old name without Studio");
}

/* -d / marvin_open(): the unit a serial or a user label names (the lookup of marvin_session.c), and the
 * text when none does although units are connected. Before the other tests label usb:2-1. */
static void test_open_by_label(void)
{
    CHECK(marvin_devsel_unit_matches(SER_18, "usb:1-8", "MV890"), "label");
    CHECK(marvin_devsel_unit_matches(SER_18, "usb:1-8", "mv890"), "label, any letter case");
    CHECK(marvin_devsel_unit_matches(SER_18, "usb:9-9", "mv890"), "the label follows the serial, not the port");
    CHECK(!marvin_devsel_unit_matches(SER_18, "usb:1-8", "mv89"), "part of a label");
    CHECK(!marvin_devsel_unit_matches(SER_21, "usb:2-1", "mv890"), "another unit");
    CHECK(marvin_devsel_unit_matches(SER_21, "usb:2-1", "03502862"), "serial digits");
    CHECK(marvin_devsel_unit_matches(SER_21, "usb:2-1", "0e733500128d3000"), "hex serial");
    CHECK(!marvin_devsel_unit_matches("", "usb:2-1", "03502862"), "serial not known");

    /* a unit whose serial cannot be read is labelled by its id */
    CHECK(marvin_device_label_set("", "usb:5-1", "Deck") == MARVIN_OK, "label by id");
    CHECK(marvin_devsel_unit_matches("", "usb:5-1", "deck"), "label by id matches");

    marvin_device_info_t l[2] = { unit("usb:2-1", SER_21, MARVIN_DEV_READY, 0), unit("usb:1-8", SER_18, MARVIN_DEV_READY, 0) };
    int idx = -1;
    char t[256];
    CHECK(marvin_devsel_pick(l, 2, MARVIN_HW_OUT_DV, "mv890", &idx, t, sizeof(t)) == 0 && idx == 1, "pick by label");

    marvin_devsel_no_match_text("dsr-11", 5, t, sizeof(t));
    CHECK_STR(t, "no connected device has the serial or label \"dsr-11\" (5 connected)", "no such label");
    marvin_devsel_no_match_text_for("SLV-E730", 5, "Claude_pzs8sxrjxfjjc", t, sizeof(t));
    CHECK_STR(t, "no connected device has the serial or label \"SLV-E730\" (5 connected); started from the packaged app "
              "Claude_pzs8sxrjxfjjc, this program sees that app's private copy of the settings", "private settings copy");
    marvin_devsel_no_match_text_for("61702907", 5, "Claude_pzs8sxrjxfjjc", t, sizeof(t));
    CHECK_STR(t, "no connected device has the serial \"61702907\" (5 connected)", "a serial needs no settings");
    marvin_devsel_no_match_text("61702907", 1, t, sizeof(t));
    CHECK_STR(t, "no connected device has the serial \"61702907\" (1 connected)", "no such serial");
    marvin_devsel_no_match_text("usb:9-9", 2, t, sizeof(t));
    CHECK_STR(t, "no connected device has the id \"usb:9-9\" (2 connected)", "no such id");
}

int main(void)
{
    temp_dirs();
    CHECK(marvin_device_label_set(SER_18, "usb:1-8", "MV890") == MARVIN_OK, "label 1-8");
    test_open_by_label();
    test_remembered();
    test_old_values();
    test_wanted();
    test_remember_value();
    test_old_stride();
    test_recent();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_devpick: all passed\n");
    return 0;
}
