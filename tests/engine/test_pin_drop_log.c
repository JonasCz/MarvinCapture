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

/* The dropped-frame log texts (pin_drop_log.h). */

#include "pin_drop_log.h"
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

int main(void)
{
    pin_drop_counts_t c;
    char buf[256];

    memset(&c, 0, sizeof(c));
    CHECK(pin_drop_summary(&c, buf, sizeof(buf)) == 0 && buf[0] == 0, "nothing dropped: empty");

    c.n[PIN_DROP_TRANSIT] = 4;
    CHECK(pin_drop_summary(&c, buf, sizeof(buf)) == 4, "4 in transit");
    CHECK(strcmp(buf, "4 dropped: 4 lost in transit") == 0, buf);

    c.mended = 1;
    c.n[PIN_DROP_EMPTY] = 2;
    c.write_queue = 3;
    CHECK(pin_drop_summary(&c, buf, sizeof(buf)) == 8, "mended ones are not dropped");
    CHECK(strcmp(buf, "8 dropped: 4 lost in transit (1 re-read by retry, now in the file), "
                      "2 arrived nearly empty, 3 refused by the full disk queue") == 0, buf);

    /* all re-read: still said, total 0 */
    memset(&c, 0, sizeof(c));
    c.n[PIN_DROP_TRANSIT] = 2;
    c.mended = 2;
    CHECK(pin_drop_summary(&c, buf, sizeof(buf)) == 0, "all mended: 0");
    CHECK(strcmp(buf, "0 dropped: 2 lost in transit (2 re-read by retry, now in the file)") == 0, buf);

    /* more mended than lost (counters reset in between) never wraps */
    c.mended = 5;
    CHECK(pin_drop_total(&c) == 0, "mended clamped");

    /* only the queue / the file's repeats */
    memset(&c, 0, sizeof(c));
    c.file_repeat = 7;
    pin_drop_summary(&c, buf, sizeof(buf));
    CHECK(strcmp(buf, "7 dropped: 7 repeated in the file for a lost picture") == 0, buf);

    /* a short buffer is cut, terminated */
    memset(&c, 0, sizeof(c));
    c.n[PIN_DROP_ANALOG_SHORT] = 12;
    c.n[PIN_DROP_ANALOG_DUP] = 3;
    char small[16];
    memset(small, 'x', sizeof(small));
    CHECK(pin_drop_summary(&c, small, sizeof(small)) == 15, "total with a short buffer");
    CHECK(memchr(small, 0, sizeof(small)) != NULL && strncmp(small, "15 dropped", 10) == 0, small);

    /* every cause has a text and a hint; the transit hint depends on the frame before */
    for (int i = 0; i < PIN_DROP_CAUSES; i++) {
        CHECK(pin_drop_cause_text((pin_drop_cause_t)i)[0] != 0, "cause text");
        const char *h = pin_drop_hint((pin_drop_cause_t)i, 0);
        CHECK(h[0] != 0 && h[strlen(h) - 1] == '.', "hint is a sentence");
    }
    CHECK(strstr(pin_drop_hint(PIN_DROP_TRANSIT, 1), "tape") != NULL, "tape errors before: tape");
    CHECK(strstr(pin_drop_hint(PIN_DROP_TRANSIT, 0), "USB") != NULL, "clean before: the link");
    /* analog: a frame the decoder never made is the source's doing, at a signal change or not */
    CHECK(strstr(pin_drop_hint(PIN_DROP_ANALOG_MISSING, 0), "not a USB problem") != NULL, "missing: not USB");
    CHECK(strstr(pin_drop_hint(PIN_DROP_ANALOG_SIGNAL, 0), "not a USB problem") != NULL, "signal: not USB");
    /* a frame repeated for rows the source never gave (every record came): not the USB bus */
    CHECK(strstr(pin_drop_hint(PIN_DROP_ANALOG_DAMAGED, 0), "not a USB problem") != NULL, "damaged: not USB");
    CHECK(strstr(pin_drop_hint(PIN_DROP_ANALOG_SHORT, 0), "USB") != NULL, "short: USB");
    memset(&c, 0, sizeof(c));
    c.n[PIN_DROP_ANALOG_SIGNAL] = 3;
    c.n[PIN_DROP_ANALOG_MISSING] = 1;
    CHECK(pin_drop_summary(&c, buf, sizeof(buf)) == 4, "signal changes are dropped frames");
    CHECK(strcmp(buf, "4 dropped: 1 repeated because the decoder made no frame, "
                      "3 repeated where the signal changed") == 0, buf);

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_drop_log: OK\n");
    return 0;
}
