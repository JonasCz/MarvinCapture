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

#include "marvin_ui_text.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/marvin_fs.h"
#include "marvin_stop.h"  /* marvin_utf8_trim_end() */

/* The core never calls setlocale(), so printf's "%.1f" always uses '.' here. */

void marvin_ui_format_bytes(uint64_t bytes, char *out, size_t cap)
{
    static const char *const units[] = { "B", "KB", "MB", "GB", "TB" };
    if (!out || !cap)
        return;
    double size = (double)bytes;
    int unit = 0;
    while (size >= 1024 && unit < 4) {
        size /= 1024;
        unit++;
    }
    if (unit == 0)
        snprintf(out, cap, "%llu B", (unsigned long long)bytes);
    else
        snprintf(out, cap, "%.1f %s", size, units[unit]);
}

void marvin_ui_format_time_left(double seconds, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    long s = seconds >= 1 ? (long)seconds : 0; /* also NaN -> 0 */
    if (s >= 10 * 3600)
        snprintf(out, cap, "%ld h left", s / 3600);   /* the minutes of a 10 h+ estimate are noise */
    else if (s >= 3600)
        snprintf(out, cap, "%ld h %02ld min left", s / 3600, (s / 60) % 60);
    else
        snprintf(out, cap, "%ld min left", s / 60);
}

void marvin_ui_format_play_time(double seconds, double total, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    long s = seconds >= 1 ? (long)seconds : 0; /* also NaN -> 0 */
    if (s >= 3600 || total >= 3600)
        snprintf(out, cap, "%ld:%02ld:%02ld", s / 3600, (s / 60) % 60, s % 60);
    else
        snprintf(out, cap, "%ld:%02ld", s / 60, s % 60);
}

void marvin_ui_format_count_short(uint64_t n, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    if (n < 1000) {
        snprintf(out, cap, "%llu", (unsigned long long)n);
        return;
    }
    static const char unit[] = { 'k', 'M', 'G', 'T' };
    uint64_t div = 1000;
    for (unsigned u = 0; u < sizeof(unit); u++, div *= 1000) {
        uint64_t tenths = (n + div / 20) / (div / 10);   /* n / div in tenths, rounded */
        if (tenths < 1000) {
            snprintf(out, cap, "%llu.%llu%c", (unsigned long long)(tenths / 10),
                     (unsigned long long)(tenths % 10), unit[u]);
            return;
        }
        uint64_t whole = (n + div / 2) / div;
        if (whole < 1000 || u + 1 == sizeof(unit)) {
            snprintf(out, cap, "%llu%c", (unsigned long long)whole, unit[u]);
            return;
        }
    }
}

void marvin_ui_format_count(uint64_t n, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    char digits[24];
    int len = snprintf(digits, sizeof(digits), "%llu", (unsigned long long)n);
    char grouped[32];
    int o = 0;
    for (int i = 0; i < len; i++) {
        if (i > 0 && (len - i) % 3 == 0)
            grouped[o++] = ',';
        grouped[o++] = digits[i];
    }
    grouped[o] = 0;
    snprintf(out, cap, "%s", grouped);
}

/* ---- next file number ------------------------------------------------------ */

static int is_sep(char c)
{
    return c == '/' || c == '\\';
}

static int iequal_n(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return 0;
    return 1;
}

/* Does entry look like "<name>-<digits>.<ext>" (name compared case-insensitively,
 * ext non-empty without a dot)? Sets *number (ignored on a number that does not
 * fit 32 bits). */
static int match_numbered(const char *entry, const char *name, size_t name_len, uint32_t *number)
{
    if (strlen(entry) <= name_len + 1 || !iequal_n(entry, name, name_len) || entry[name_len] != '-')
        return 0;
    const char *p = entry + name_len + 1;
    uint64_t v = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        if (v <= UINT32_MAX)
            v = v * 10 + (uint64_t)(*p - '0');
        digits++;
        p++;
    }
    if (digits == 0 || *p != '.' || p[1] == 0 || strchr(p + 1, '.'))
        return 0;
    if (v > UINT32_MAX)
        return 0;
    *number = (uint32_t)v;
    return 1;
}

/* Calls visit(file name as UTF-8, ctx) for every entry of dir; returns 0 if the
 * directory can't be read. */
static int scan_dir(const char *dir, void (*visit)(const char *, void *), void *ctx)
{
    marvin_fs_dir_t *d = marvin_fs_opendir(dir);
    if (!d)
        return 0;
    const char *name;
    while ((name = marvin_fs_readdir(d)) != NULL)
        visit(name, ctx);
    marvin_fs_closedir(d);
    return 1;
}

typedef struct {
    const char *name;
    size_t name_len;
    uint32_t max;
} scan_ctx_t;

static void scan_visit(const char *entry, void *p)
{
    scan_ctx_t *c = p;
    uint32_t n;
    if (match_numbered(entry, c->name, c->name_len, &n) && n > c->max)
        c->max = n;
}

uint32_t marvin_ui_next_file_number(const char *path, const char *const *exts, int n_exts)
{
    if (!path)
        return 1;
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (is_sep(*p))
            base = p + 1;

    /* the directory part: "" -> ".", "/x" -> "/", "C:\\x" -> "C:\\", else up to the last separator */
    char dir[MARVIN_PATH_MAX];
    size_t dlen = (size_t)(base - path);
    if (dlen == 0)
        snprintf(dir, sizeof(dir), ".");
    else {
        if (dlen > 1 && !(dlen == 3 && path[1] == ':'))
            dlen--;
        if (dlen >= sizeof(dir))
            return 1;
        memcpy(dir, path, dlen);
        dir[dlen] = 0;
    }

    size_t name_len = strlen(base);
    if (name_len == 0)
        return 1;
    const char *dot = strrchr(base, '.');
    if (dot && dot[1]) {
        for (int i = 0; i < n_exts; i++) {
            if (exts[i] && strlen(exts[i]) == strlen(dot + 1) && iequal_n(dot + 1, exts[i], strlen(dot + 1))) {
                name_len = (size_t)(dot - base);
                break;
            }
        }
    }
    if (name_len == 0)
        return 1;

    scan_ctx_t ctx = { base, name_len, 0 };
    if (!scan_dir(dir, scan_visit, &ctx))
        return 1;
    return ctx.max == UINT32_MAX ? ctx.max : ctx.max + 1;
}

/* ---- enable rules ------------------------------------------------------------ */

/* The deck buttons work only while idle and READY, with a camera to talk to and a tape in it. */
static int deck_usable(marvin_state_t state, int deck_available, marvin_deck_state_t deck)
{
    return state == MARVIN_STATE_READY && deck_available && deck != MARVIN_DECK_NO_TAPE;
}

int marvin_ui_deck_cmd_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                               marvin_deck_cmd_t cmd)
{
    if (!deck_usable(state, deck_available, deck))
        return 0;
    switch (cmd) {
    case MARVIN_DECK_CMD_PLAY: return deck != MARVIN_DECK_PLAYING && deck != MARVIN_DECK_RECORDING;
    case MARVIN_DECK_CMD_PAUSE: return deck != MARVIN_DECK_PAUSED;
    case MARVIN_DECK_CMD_STOP: return deck != MARVIN_DECK_STOPPED;
    case MARVIN_DECK_CMD_FF: return deck != MARVIN_DECK_FAST_FORWARD;
    case MARVIN_DECK_CMD_REW: return deck != MARVIN_DECK_REWINDING;
    case MARVIN_DECK_CMD_EJECT: return deck != MARVIN_DECK_RECORDING;
    }
    return 0;
}

int marvin_ui_deck_speed_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck)
{
    return deck_usable(state, deck_available, deck) && deck != MARVIN_DECK_RECORDING;
}

int marvin_ui_counters_reset_allowed(marvin_state_t state, int signal)
{
    return state == MARVIN_STATE_READY && !signal;
}

const char *marvin_ui_manual_capture_block(int deck_available, marvin_deck_state_t deck, int signal)
{
    /* Manual capture takes what arrives and never commands the deck, so only the signal counts. */
    (void)deck_available;
    (void)deck;
    return signal ? "" : "No incoming video signal";
}

int marvin_ui_manual_capture_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                                     int signal)
{
    return marvin_ui_capture_action_allowed(state, deck_available, MARVIN_CAPTURE_START_MANUAL) &&
           marvin_ui_manual_capture_block(deck_available, deck, signal)[0] == '\0';
}

const char *marvin_ui_dv_no_signal_text(marvin_state_t state, int camera_present, marvin_deck_state_t deck)
{
    if (camera_present == 0)
        return "No camera found. Connect a DV or HDV camera to the FireWire port and switch it on.";
    if (state == MARVIN_STATE_REWINDING)
        return "Rewinding the tape to the start. The capture begins once it gets there.";
    switch (deck) {
    case MARVIN_DECK_REWINDING: return "Rewinding the tape. No picture while the tape winds.";
    case MARVIN_DECK_FAST_FORWARD: return "Fast-forwarding the tape. No picture while the tape winds.";
    case MARVIN_DECK_NO_TAPE: return "No tape in the camera. Insert a tape, or switch the camera to camera mode.";
    case MARVIN_DECK_STOPPED: return "Tape stopped. Press Play to see the picture.";
    default: break;
    }
    return "No camera or deck signal. Put the camera in camera mode, or press Play on the deck.";
}

const char *marvin_ui_device_held_elsewhere_text(void)
{
    return "Something else is using this device: another program has it open (not MarvinCapture). "
           "Close that program, or unplug the device and plug it back in, then try again.";
}

const char *marvin_ui_dv_playing_no_signal_text(int rewound, int frames_seen, int idle_stop_on)
{
    if (rewound && !frames_seen)
        return idle_stop_on
            ? "No signal yet. The tape is rewound and playing; a short gap after the rewind is "
              "normal. If it lasts, the tape may be blank, and the capture stops when the "
              "countdown ends."
            : "No signal yet. The tape is rewound and playing; a short gap after the rewind is "
              "normal. If it lasts, the tape may be blank.";
    return "Tape playing, no signal. This part of the tape may be blank, or the recording has ended.";
}

int marvin_ui_stop_unasked(marvin_stop_reason_t reason, int no_video)
{
    return (reason != MARVIN_STOP_NONE && reason != MARVIN_STOP_USER) || no_video != 0;
}

const char *marvin_ui_stop_hint(marvin_stop_reason_t reason, int no_video, marvin_input_t input, int signal,
                                int camera_present, marvin_deck_state_t deck)
{
    if (!no_video || signal || reason == MARVIN_STOP_DEVICE_LOST)
        return "";
    if (input != MARVIN_INPUT_DV)
        return "Check the cable and that the source is running.";
    if (camera_present == 0)
        return marvin_ui_dv_no_signal_text(MARVIN_STATE_READY, camera_present, deck);
    switch (deck) {
    case MARVIN_DECK_STOPPED:
    case MARVIN_DECK_PAUSED:
        /* at the end of the recording (or on a blank part) Play alone shows nothing */
        return reason == MARVIN_STOP_END_OF_TAPE || reason == MARVIN_STOP_NO_SIGNAL
            ? "Rewind and press Play to see the picture."
            : "Press Play to see the picture.";
    case MARVIN_DECK_PLAYING: return marvin_ui_dv_playing_no_signal_text(0, 1, 0);
    default: return marvin_ui_dv_no_signal_text(MARVIN_STATE_READY, camera_present, deck);
    }
}

void marvin_ui_stop_status_text(const char *stop_text, marvin_stop_reason_t reason, int no_video,
                                marvin_input_t input, int signal, int camera_present, marvin_deck_state_t deck,
                                char *out, size_t cap)
{
    if (!out || !cap)
        return;
    const char *hint = marvin_ui_stop_hint(reason, no_video, input, signal, camera_present, deck);
    if (!stop_text)
        stop_text = "";
    if (stop_text[0] && hint[0])
        snprintf(out, cap, "%s %s", stop_text, hint);
    else
        snprintf(out, cap, "%s", stop_text[0] ? stop_text : hint);
    marvin_utf8_trim_end(out);
}

int marvin_ui_capture_action_allowed(marvin_state_t state, int deck_available, marvin_capture_action_t action)
{
    int can_stop = state == MARVIN_STATE_CAPTURING || state == MARVIN_STATE_REWINDING;
    switch (action) {
    case MARVIN_CAPTURE_START_MANUAL: return state == MARVIN_STATE_READY;
    case MARVIN_CAPTURE_START_AUTO: return state == MARVIN_STATE_READY && deck_available;
    case MARVIN_CAPTURE_STOP: return can_stop;
    case MARVIN_CAPTURE_STOP_TAPE: return can_stop && deck_available;
    }
    return 0;
}

const char *marvin_ui_camera_vendor_name(uint32_t vendor_id)
{
    switch (vendor_id) {
    case 0x080046: return "Sony";
    case 0x008045: return "Panasonic";   /* Matsushita */
    case 0x000085: return "Canon";
    case 0x008088: return "JVC";         /* Victor Company of Japan */
    case 0x08001f: return "Sharp";
    case 0x0000f0: return "Samsung";
    }
    return NULL;
}

/* Decodes one UTF-8 character at s (n bytes left): its code point, or -1 for an invalid
 * sequence (overlong, surrogate, beyond U+10FFFF, cut short). *len = bytes used (1 when invalid). */
static long utf8_decode(const unsigned char *s, size_t n, size_t *len)
{
    *len = 1;
    unsigned c = s[0];
    if (c < 0x80)
        return (long)c;
    size_t k;
    long cp, min;
    if ((c & 0xe0) == 0xc0) { k = 2; cp = c & 0x1f; min = 0x80; }
    else if ((c & 0xf0) == 0xe0) { k = 3; cp = c & 0x0f; min = 0x800; }
    else if ((c & 0xf8) == 0xf0) { k = 4; cp = c & 0x07; min = 0x10000; }
    else return -1;
    if (n < k)
        return -1;
    for (size_t i = 1; i < k; i++) {
        if ((s[i] & 0xc0) != 0x80)
            return -1;
        cp = (cp << 6) | (s[i] & 0x3f);
    }
    if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
        return -1;
    *len = k;
    return cp;
}

void marvin_ui_device_label_clean(const char *in, int max_chars, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!in || max_chars <= 0)
        return;
    const unsigned char *s = (const unsigned char *)in;
    size_t n = strlen(in), o = 0, last_end = 0; /* last_end: length without a trailing space */
    int chars = 0, pending_space = 0;
    for (size_t i = 0; i < n;) {
        size_t len;
        long cp = utf8_decode(s + i, n - i, &len);
        const unsigned char *src = s + i;
        i += len;
        if (cp < 0)
            continue;   /* invalid UTF-8: dropped */
        if (cp <= 0x20 || cp == 0x7f || (cp >= 0x80 && cp <= 0x9f) || cp == 0x2028 || cp == 0x2029
            || cp == 0xa0) {
            pending_space = o > 0;   /* no leading space */
            continue;
        }
        size_t need = len + (pending_space ? 1 : 0);
        if (chars + (pending_space ? 1 : 0) + 1 > max_chars || o + need >= cap)
            break;
        if (pending_space) {
            out[o++] = ' ';
            chars++;
            pending_space = 0;
        }
        memcpy(out + o, src, len);
        o += len;
        chars++;
        last_end = o;
    }
    out[last_end] = 0;
}
