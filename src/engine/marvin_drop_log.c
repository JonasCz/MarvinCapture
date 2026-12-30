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

#include "marvin_drop_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

const char *marvin_drop_cause_text(marvin_drop_cause_t cause)
{
    switch (cause) {
    case MARVIN_DROP_TRANSIT:   return "lost in transit";
    case MARVIN_DROP_EMPTY:     return "arrived nearly empty";
    case MARVIN_DROP_UNPARSED:  return "arrived cut apart";
    case MARVIN_DROP_HDV_GATE:  return "lost waiting for an HDV sequence header";
    case MARVIN_DROP_ANALOG_SHORT: return "repeated because the frame came short";
    case MARVIN_DROP_ANALOG_LOST:  return "repeated because the frame was lost in transfer";
    case MARVIN_DROP_ANALOG_MISSING: return "repeated because the signal had no frame";
    case MARVIN_DROP_ANALOG_SIGNAL:  return "repeated where the signal changed";
    case MARVIN_DROP_ANALOG_DAMAGED: return "repeated because too much of the frame was damaged at the source";
    default:                    return "dropped";
    }
}

const char *marvin_drop_hint(marvin_drop_cause_t cause, int prev_tape_err)
{
    switch (cause) {
    case MARVIN_DROP_TRANSIT:
        return prev_tape_err
                   ? "The frame before it had tape errors: most likely a tape dropout or dirty heads."
                   : "The frame before it was clean: more likely data lost on the FireWire cable or the "
                     "USB bus (another busy device on the controller, a hub, USB power saving) than "
                     "the tape. Also normal for a frame or two when the deck starts playing.";
    case MARVIN_DROP_EMPTY:
        return "The deck sent a frame with almost no data: a tape dropout, dirty heads, or the deck "
               "starting or stopping playback.";
    case MARVIN_DROP_UNPARSED:
        return "Data lost in transit split the frame (neither 10 nor 12 DIF sequences), so no file "
               "can take it.";
    case MARVIN_DROP_HDV_GATE:
        return "The input format changed; an HDV file must start on a sequence header, the pictures "
               "before it are lost.";
    case MARVIN_DROP_ANALOG_SHORT:
        return "The USB bus did not keep up (another busy device on the controller, a hub, USB power "
               "saving).";
    case MARVIN_DROP_ANALOG_MISSING:
        return "The source's sync was unstable (VCR tracking, a worn tape, a weak signal), so the "
               "video decoder made no frame there; not a USB problem.";
    case MARVIN_DROP_ANALOG_SIGNAL:
        return "The source's signal was lost, regained or changed (a player or deck stopping or "
               "starting), and the video decoder made no frame while it found the new sync; not a "
               "USB problem.";
    case MARVIN_DROP_ANALOG_DAMAGED:
        return "Every record came over USB, but the video decoder gave too few good lines for the frame "
               "(a worn tape, a dropout over the vertical sync, VCR tracking); not a USB problem.";
    case MARVIN_DROP_ANALOG_LOST:
        return "Data was lost on the way: the computer did not read from the USB in time (see the "
               "host buffer and USB thread lines in the log).";
    default:
        return "";
    }
}

uint64_t marvin_drop_total(const marvin_drop_counts_t *c)
{
    uint64_t t = 0;
    for (int i = 0; i < MARVIN_DROP_CAUSES; i++)
        t += c->n[i];
    t -= c->mended < c->n[MARVIN_DROP_TRANSIT] ? c->mended : c->n[MARVIN_DROP_TRANSIT];
    return t + c->write_queue + c->file_repeat;
}

static void put(char *out, size_t cap, size_t *len, const char *fmt, ...)
{
    if (*len >= cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n > 0)
        *len = (size_t)n >= cap - *len ? cap - 1 : *len + (size_t)n;
}

uint64_t marvin_drop_summary(const marvin_drop_counts_t *c, char *out, size_t cap)
{
    if (!out || cap == 0)
        return marvin_drop_total(c);
    out[0] = 0;
    uint64_t total = marvin_drop_total(c);
    if (total == 0 && c->mended == 0)
        return 0;
    size_t len = 0;
    put(out, cap, &len, "%llu dropped%s", (unsigned long long)total, "");
    int first = 1;
    for (int i = 0; i < MARVIN_DROP_CAUSES; i++) {
        if (!c->n[i])
            continue;
        put(out, cap, &len, first ? ": %llu %s" : ", %llu %s", (unsigned long long)c->n[i],
            marvin_drop_cause_text((marvin_drop_cause_t)i));
        first = 0;
        if (i == MARVIN_DROP_TRANSIT && c->mended)
            put(out, cap, &len, " (%llu re-read by retry%s)", (unsigned long long)c->mended,
                ", now in the file");
    }
    if (c->write_queue) {
        put(out, cap, &len, first ? ": %llu %s" : ", %llu %s", (unsigned long long)c->write_queue,
            "refused by the full disk queue");
        first = 0;
    }
    if (c->file_repeat)
        put(out, cap, &len, first ? ": %llu %s" : ", %llu %s", (unsigned long long)c->file_repeat,
            "repeated in the file for a lost picture");
    return total;
}
