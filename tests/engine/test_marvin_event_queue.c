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

/* The event queue when it overflows: a log event goes first, and what is
 * left still comes out in the order it went in. Uses the process-wide
 * queue (s == NULL), which shares the code with the per-session one. */

#include "marvin_session.h"
#include "marvin_session_priv.h"
#include <stddef.h>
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

static void drain(void)
{
    marvin_event_t e;
    memset(&e, 0, sizeof(e));
    e.size = sizeof(e);
    while (marvin_session_poll_event(NULL, &e))
        ;
}

/* Full queue with one log event in the middle; one more push must drop the
 * log event and keep every other event in order. */
static void test_drops_log_keeps_order(void)
{
    drain();
    int n = 0;
    for (int i = 0; i < MARVIN_EVQ_CAP; i++) {
        if (i == 10)
            marvin_session_push_event(NULL, MARVIN_EVT_LOG, -1, "log");
        else
            marvin_session_push_event(NULL, MARVIN_EVT_STATE, n++, NULL);
    }
    marvin_session_push_event(NULL, MARVIN_EVT_STATE, n++, NULL);

    marvin_event_t e;
    memset(&e, 0, sizeof(e));
    e.size = sizeof(e);
    int got = 0, expect = 0, in_order = 1, saw_log = 0, saw_marker = 0;
    while (marvin_session_poll_event(NULL, &e)) {
        if (e.kind == MARVIN_EVT_LOG) {
            if (strcmp(e.text, "1 log lines dropped") == 0)
                saw_marker = 1;   /* one marker for the dropped line, not a queued event */
            else
                saw_log = 1;
            continue;
        }
        got++;
        if (e.a != expect)
            in_order = 0;
        expect++;
    }
    CHECK(got == MARVIN_EVQ_CAP, "queue holds exactly its capacity");
    CHECK(!saw_log, "the log event was the one dropped");
    CHECK(saw_marker, "the dropped line is announced once");
    CHECK(in_order, "the other events keep their order");
    CHECK(expect == n, "no other event was lost");
}

/* Full queue without log events: the oldest one goes. */
static void test_drops_oldest_without_log(void)
{
    drain();
    for (int i = 0; i <= MARVIN_EVQ_CAP; i++)
        marvin_session_push_event(NULL, MARVIN_EVT_STATE, i, NULL);

    marvin_event_t e;
    memset(&e, 0, sizeof(e));
    e.size = sizeof(e);
    int expect = 1, in_order = 1, got = 0;
    while (marvin_session_poll_event(NULL, &e)) {
        got++;
        if (e.a != expect++)
            in_order = 0;
    }
    CHECK(got == MARVIN_EVQ_CAP, "queue holds exactly its capacity");
    CHECK(in_order, "oldest dropped, the rest in order");
}

/* Log lines pushed out of a full queue are announced by one marker with their number. */
static void test_dropped_log_lines_are_announced(void)
{
    drain();
    for (int i = 0; i < MARVIN_EVQ_CAP + 5; i++)
        marvin_session_push_event(NULL, MARVIN_EVT_LOG, 1, "line");
    marvin_event_t e;
    memset(&e, 0, sizeof(e));
    e.size = sizeof(e);
    int markers = 0, lines = 0;
    while (marvin_session_poll_event(NULL, &e)) {
        if (strcmp(e.text, "5 log lines dropped") == 0)
            markers++;
        else
            lines++;
    }
    CHECK(markers == 1, "one marker with the count");
    CHECK(lines == MARVIN_EVQ_CAP, "the queue still holds its capacity of lines");
    marvin_session_push_event(NULL, MARVIN_EVT_LOG, 1, "line");
    CHECK(marvin_session_poll_event(NULL, &e) && strcmp(e.text, "line") == 0, "no second marker");
}

/* A caller built against a shorter marvin_event_t gets those fields and nothing behind them. */
static void test_short_caller_struct(void)
{
    drain();
    marvin_session_push_event(NULL, MARVIN_EVT_STATE, 7, "text");
    unsigned char buf[sizeof(marvin_event_t) + 16];
    memset(buf, 0xAB, sizeof(buf));
    marvin_event_t *e = (marvin_event_t *)buf;
    e->size = (uint32_t)offsetof(marvin_event_t, a);  /* size and kind only */
    CHECK(marvin_session_poll_event(NULL, e) == 1, "polled");
    CHECK(e->size == offsetof(marvin_event_t, a) && e->kind == MARVIN_EVT_STATE, "size and kind");
    int untouched = 1;
    for (size_t i = offsetof(marvin_event_t, a); i < sizeof(buf); i++)
        if (buf[i] != 0xAB)
            untouched = 0;
    CHECK(untouched, "nothing past the caller's size was written");
}

int main(void)
{
    test_short_caller_struct();
    test_drops_log_keeps_order();
    test_drops_oldest_without_log();
    test_dropped_log_lines_are_announced();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK\n");
    return 0;
}
