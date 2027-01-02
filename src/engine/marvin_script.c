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

#include "marvin_script.h"
#include "marvin_deck_modes.h"
#include "marvin_format_opts.h"
#include "marvin_retry.h"
#include "marvin_controls.h"
#include "../core/marvin_str.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- small helpers -------------------------------------------------------- */

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
    return *a == *b;
}

static void why_set(char *why, size_t cap, const char *msg)
{
    if (why && cap)
        snprintf(why, cap, "%s", msg);
}

/* ---- timecodes and durations ------------------------------------------------ */

int marvin_tc_parse(const char *s, marvin_tc_t *out, char *why, size_t why_cap)
{
    static const char *shape = "malformed (expected HH:MM:SS:FF)";
    if (!s || strlen(s) != 11) {
        why_set(why, why_cap, shape);
        return 0;
    }
    for (int i = 0; i < 11; i++) {
        int sep = i == 2 || i == 5 || i == 8;
        if (sep ? !(s[i] == ':' || (i == 8 && s[i] == ';')) : !isdigit((unsigned char)s[i])) {
            why_set(why, why_cap, shape);
            return 0;
        }
    }
    marvin_tc_t t;
    t.h = (s[0] - '0') * 10 + (s[1] - '0');
    t.m = (s[3] - '0') * 10 + (s[4] - '0');
    t.s = (s[6] - '0') * 10 + (s[7] - '0');
    t.f = (s[9] - '0') * 10 + (s[10] - '0');
    t.sep = s[8];
    if (t.m > 59) { why_set(why, why_cap, "minutes must be 0..59"); return 0; }
    if (t.s > 59) { why_set(why, why_cap, "seconds must be 0..59"); return 0; }
    if (t.f > 29) { why_set(why, why_cap, "frames must be 0..29"); return 0; }
    if (out)
        *out = t;
    return 1;
}

void marvin_tc_format(const marvin_tc_t *tc, char *out, size_t cap)
{
    snprintf(out, cap, "%02d:%02d:%02d%c%02d", tc->h, tc->m, tc->s, tc->sep ? tc->sep : ':', tc->f);
}

int marvin_tc_compare(const marvin_tc_t *a, const marvin_tc_t *b)
{
    if (a->h != b->h) return a->h < b->h ? -1 : 1;
    if (a->m != b->m) return a->m < b->m ? -1 : 1;
    if (a->s != b->s) return a->s < b->s ? -1 : 1;
    if (a->f != b->f) return a->f < b->f ? -1 : 1;
    return 0;
}

double marvin_tc_seconds(const marvin_tc_t *tc, double fps)
{
    if (fps <= 0)
        fps = 25.0;
    return tc->h * 3600.0 + tc->m * 60.0 + tc->s + tc->f / fps;
}

/* ---- wait conditions ---------------------------------------------------------- */

/* A duration written with units: "80s", "1m30s", "2h", "1h2m3s" (h, m, s in that order, each at most
 * once, at least one). Case does not matter. Returns 1 with *secs set, 0 if it is not that shape. */
static int dur_parse_units(const char *s, long long *secs)
{
    long long total = 0;
    int last = -1, any = 0;
    while (*s) {
        if (!isdigit((unsigned char)*s))
            return 0;
        long long v = 0;
        int nd = 0;
        for (; isdigit((unsigned char)*s); s++) {
            if (++nd > 9)
                return 0;
            v = v * 10 + (*s - '0');
        }
        int u = tolower((unsigned char)*s);
        int rank = u == 'h' ? 0 : u == 'm' ? 1 : u == 's' ? 2 : -1;
        if (rank < 0 || rank <= last)
            return 0;
        last = rank;
        any = 1;
        total += v * (rank == 0 ? 3600 : rank == 1 ? 60 : 1);
        s++;
    }
    if (!any)
        return 0;
    *secs = total;
    return 1;
}

int marvin_dur_parse(const char *s, marvin_tc_t *out, char *why, size_t why_cap)
{
    static const char *shape =
        "malformed (expected HH:MM:SS, HH:MM:SS:FF, 80s, 1m30s, 2h, 1h2m3s or a number of seconds)";
    char buf[16];
    size_t n = s ? strlen(s) : 0;
    if (n == 0 || !strchr(s, ':')) {
        /* plain: a bare number of seconds, or h/m/s units. No ':' anywhere, so it cannot be a timecode form. */
        long long secs = 0;
        int bare = n > 0;
        for (size_t i = 0; i < n; i++)
            if (!isdigit((unsigned char)s[i]))
                bare = 0;
        if (bare) {
            if (n > 9) {
                why_set(why, why_cap, "too long (at most 99:59:59)");
                return 0;
            }
            secs = atoll(s);
        } else if (!dur_parse_units(s, &secs)) {
            why_set(why, why_cap, shape);
            return 0;
        }
        if (secs > 359999) {
            why_set(why, why_cap, "too long (at most 99:59:59)");
            return 0;
        }
        if (out) {
            memset(out, 0, sizeof(*out));
            out->h = (int)(secs / 3600);
            out->m = (int)(secs / 60 % 60);
            out->s = (int)(secs % 60);
            out->sep = ':';
        }
        return 1;
    }
    if (n == 8) {
        snprintf(buf, sizeof(buf), "%s:00", s);
    } else if (n == 11) {
        snprintf(buf, sizeof(buf), "%s", s);
    } else {
        why_set(why, why_cap, shape);
        return 0;
    }
    /* In an otherwise valid HH:MM:SS[:FF] duration, minutes or seconds over 59 are a likely slip
     * (wallclock=00:00:60): say what was meant. Durations only; timecodes keep marvin_tc_parse's message. */
    int ok = 1;
    for (int i = 0; i < 11; i++) {
        int sep = i == 2 || i == 5 || i == 8;
        if (sep ? buf[i] != ':' : !isdigit((unsigned char)buf[i]))
            ok = 0;
    }
    if (ok) {
        int h = (buf[0] - '0') * 10 + (buf[1] - '0');
        int m = (buf[3] - '0') * 10 + (buf[4] - '0');
        int sec = (buf[6] - '0') * 10 + (buf[7] - '0');
        if (m > 59 || sec > 59) {
            long long t = h * 3600LL + m * 60LL + sec;
            if (why && why_cap) {
                const char *field = m > 59 ? "minutes" : "seconds";
                if (t > 359999)
                    snprintf(why, why_cap, "%s must be 0-59 (and the duration is over 99:59:59)", field);
                else if (n == 11)
                    snprintf(why, why_cap, "%s must be 0-59; did you mean %02lld:%02lld:%02lld:%.2s?", field, t / 3600,
                             t / 60 % 60, t % 60, buf + 9);
                else
                    snprintf(why, why_cap, "%s must be 0-59; did you mean %02lld:%02lld:%02lld?", field, t / 3600,
                             t / 60 % 60, t % 60);
            }
            return 0;
        }
    }
    return marvin_tc_parse(buf, out, why, why_cap);
}

/* Default durations when the value is left out. */
static const char *k_default_idle = "00:00:05";
static const char *k_default_signal = "00:00:05";
static const char *k_default_nosignal = "00:01:00";

int marvin_script_cond_parse(const char *tok, marvin_script_cond_t *out, char *why, size_t why_cap)
{
    marvin_script_cond_t c;
    memset(&c, 0, sizeof(c));
    char inner[64];
    if (!tok || !*tok) {
        why_set(why, why_cap, "empty condition");
        return 0;
    }
    const char *eq = strchr(tok, '=');
    size_t n = eq ? (size_t)(eq - tok) : strlen(tok);
    const char *val = eq ? eq + 1 : NULL;
    const char *dflt = NULL; /* the value may be left out: this default */
    int is_tc = 0;      /* the value is a timecode, not a duration */
    if (n == 4 && strncmp(tok, "idle", n) == 0) { c.kind = MARVIN_COND_IDLE; dflt = k_default_idle; }
    else if (n == 6 && strncmp(tok, "signal", n) == 0) { c.kind = MARVIN_COND_SIGNAL; dflt = k_default_signal; }
    else if (n == 8 && strncmp(tok, "nosignal", n) == 0) { c.kind = MARVIN_COND_NOSIGNAL; dflt = k_default_nosignal; }
    else if (n == 8 && strncmp(tok, "timecode", n) == 0) { c.kind = MARVIN_COND_TIMECODE; is_tc = 1; }
    else if (n == 9 && strncmp(tok, "wallclock", n) == 0) c.kind = MARVIN_COND_WALLCLOCK;
    else if (n == 8 && strncmp(tok, "captured", n) == 0) c.kind = MARVIN_COND_CAPTURED;
    else if (n == 8 && strncmp(tok, "tape-end", n) == 0) {
        if (val) {
            why_set(why, why_cap, "tape-end takes no value");
            return 0;
        }
        c.kind = MARVIN_COND_TAPE_END;
        if (out)
            *out = c;
        return 1;
    } else {
        why_set(why, why_cap, "expected idle, signal, nosignal, tape-end, timecode=HH:MM:SS:FF, wallclock=DUR or "
                              "captured=DUR (DUR is HH:MM:SS, HH:MM:SS:FF, 80s, 1m30s, 2h, 1h2m3s or seconds)");
        return 0;
    }
    char name[16];
    snprintf(name, sizeof(name), "%.*s", (int)n, tok);
    if (!val && dflt) {
        val = dflt;
    } else if (!val) {
        if (why && why_cap)
            snprintf(why, why_cap, "%s needs a value (%s=%s)", name, name, is_tc ? "HH:MM:SS:FF" : "HH:MM:SS");
        return 0;
    }
    if (is_tc ? !marvin_tc_parse(val, &c.tc, inner, sizeof(inner)) : !marvin_dur_parse(val, &c.tc, inner, sizeof(inner))) {
        if (why && why_cap)
            snprintf(why, why_cap, "bad %s %s: %s", name, is_tc ? "timecode" : "duration", inner);
        return 0;
    }
    if (out)
        *out = c;
    return 1;
}

void marvin_script_cond_text(const marvin_script_cond_t *c, char *out, size_t cap)
{
    static const char *const names[] = { "idle", "nosignal", "signal", "timecode", "wallclock", "captured", "tape-end" };
    if (c->kind == MARVIN_COND_TAPE_END) {
        snprintf(out, cap, "tape-end");
        return;
    }
    char tc[16];
    marvin_tc_format(&c->tc, tc, sizeof(tc));
    if (c->kind != MARVIN_COND_TIMECODE && c->tc.f == 0)
        tc[8] = 0; /* HH:MM:SS */
    snprintf(out, cap, "%s=%s", names[c->kind], tc);
}

/* ---- extensions and formats ------------------------------------------------------ */

static const marvin_format_t k_default_format[3] = { MARVIN_FMT_ANALOG_AVI, MARVIN_FMT_DV_RAW, MARVIN_FMT_HDV_TS };

int marvin_script_ext_formats(const char *ext, marvin_format_t out[3], unsigned *unsupported_mask)
{
    /* analog, DV, HDV; MARVIN_FMT_COUNT = not possible */
    static const struct { const char *ext; marvin_format_t f[3]; } tbl[] = {
        { "dv",  { MARVIN_FMT_COUNT, MARVIN_FMT_DV_RAW, MARVIN_FMT_COUNT } },
        { "avi", { MARVIN_FMT_ANALOG_AVI, MARVIN_FMT_DV_AVI, MARVIN_FMT_COUNT } },
        { "mov", { MARVIN_FMT_COUNT, MARVIN_FMT_DV_MOV, MARVIN_FMT_HDV_MOV } },
        { "ts",  { MARVIN_FMT_COUNT, MARVIN_FMT_COUNT, MARVIN_FMT_HDV_TS } },
        { "m2t", { MARVIN_FMT_COUNT, MARVIN_FMT_COUNT, MARVIN_FMT_HDV_TS } },
        { "mkv", { MARVIN_FMT_ANALOG_FFV1_MKV, MARVIN_FMT_COUNT, MARVIN_FMT_HDV_MKV } },
    };
    if (!ext)
        return 0;
    for (unsigned i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (!ieq(ext, tbl[i].ext))
            continue;
        unsigned mask = 0;
        for (int k = 0; k < 3; k++) {
            if (tbl[i].f[k] == MARVIN_FMT_COUNT) {
                out[k] = k_default_format[k];
                mask |= 1u << k;
            } else {
                out[k] = tbl[i].f[k];
            }
        }
        if (unsupported_mask)
            *unsupported_mask = mask;
        return 1;
    }
    return 0;
}

void marvin_script_split_ext(const char *path, char *base, size_t base_cap, char *ext_out, size_t ext_cap)
{
    snprintf(base, base_cap, "%s", path);
    if (ext_out && ext_cap)
        ext_out[0] = 0;
    const char *dot = strrchr(path, '.');
    const char *s1 = strrchr(path, '/'), *s2 = strrchr(path, '\\');
    const char *sep = s1 && s2 ? (s1 > s2 ? s1 : s2) : (s1 ? s1 : s2);
    if (!dot || (sep && dot < sep) || dot == path)
        return;
    marvin_format_t tmp[3];
    if (!marvin_script_ext_formats(dot + 1, tmp, NULL))
        return;
    size_t n = (size_t)(dot - path);
    if (n >= base_cap)
        n = base_cap - 1;
    base[n] = 0;
    if (ext_out && ext_cap) {
        snprintf(ext_out, ext_cap, "%s", dot + 1);
        for (char *p = ext_out; *p; p++)
            *p = (char)tolower((unsigned char)*p);
    }
}

/* ---- help ------------------------------------------------------------------------ */

const char *marvin_script_help_text(void)
{
    /* No fixed line width: every entry is one line (or one line per sub-item), the terminal wraps it. */
    return
        "Usage: <program> [settings and actions...]\n"
        "\n"
        "Arguments are processed left to right. Settings change what the steps after them do; actions each do one thing. An action's argument is the next word unless it starts with --; --wait=idle also works.\n"
        "Transport actions (--rew --ff --play --pause --stop --eject --play-mode --avc-play --avc-wind) return as soon as the deck has accepted the command, not when it has finished. Use a wait to wait for it to complete (for example --rew --wait).\n"
        "Refused as probably not meant: a transport action or another --capture right after --capture, or --capture as the last action (each closes the capture before it gets a frame: put a wait after it), and any action after --eject.\n"
        "\n"
        "Settings cannot change while a capture is open (from --capture until the next transport action, --capture or the end of the arguments).\n"
        "\n"
        "General:\n"
        "  -d, --device ID          device id (usb:2-1), serial (as on the label: its last 8 digits, e.g. 61702907), label (\"Relabel device\" in the app), or a .dv/.ts/.m2t file or a dv image USB dump to replay (default: first device). See the device list at the end of this text. Only before the first action.\n"
        "                           fd:N: the USB device behind open file descriptor N, for Android, where programs cannot list USB devices (Termux: termux-usb passes the descriptor; see docs/cli.md). Linux and Android only.\n"
        "  --log FILE               also write everything printed (with --debug: the debug log) into FILE, overwriting it; use this rather than piping into Tee-Object: Ctrl+C on a PowerShell pipeline kills the program before it can finish the file. Only before the first action. Without it there is still a log of every run, with more detail than is printed (the core's info lines), in the same folder as the GUI's (the system's temporary folder: MarvinCaptureCLI-DATE-TIME-PID.log, deleted after 7 days); its path is printed at the start.\n"
        "  --debug                  status as one plain line per second, plus debug logging (raw AV/C traffic, bring-up details)\n"
        "  --overwrite              overwrite an existing target file (else an error)\n"
        "  --exit-when-done         GUI only: close the window when the steps finish, with the exit code below. The CLI always exits when done and ignores this.\n"
        "\n"
        "Input:\n"
        "  -i, --input dv|svideo|composite\n"
        "                           dv = DV and HDV over FireWire (default). svideo / composite = the analog inputs (picture and stereo audio)\n"
        "  --std S                  analog standard: auto pal ntsc pal-m pal-n pal-60 ntsc-443 ntsc-j secam. auto (default) finds pal, ntsc, ntsc-443 or pal-60 from the signal\n"
        "\n"
        "Output file:\n"
        "  --format KEY             output file format. Overrides the file extension if one is given with the file name passed to --capture; the format's extension is appended if none is given. One per input signal type:\n"
        "                             analog (-i svideo|composite)  avi ffv1-mkv h264-mkv hevc-mkv\n"
        "                             DV  (-i dv, DV tape)          dv dv-avi dv-mov dv-h264-mkv dv-hevc-mkv\n"
        "                             HDV (-i dv, HDV tape)         hdv-ts hdv-ts-repair hdv-mov hdv-mkv\n"
        "                           A later --format for the same signal replaces the earlier one. If no --format suits the signal that arrives, the --capture file extension decides (.avi .mkv for analog; .dv .avi .mov for DV; .ts .m2t .mov .mkv for HDV). If there is no extension either, the default is used: the first format listed above for that signal. An extension the arriving signal cannot use falls back to the default with a warning.\n"
        "                           h264-mkv, hevc-mkv, dv-h264-mkv and dv-hevc-mkv encode with the operating system's own (normally hardware) video encoder, with FLAC audio: small files, but lossy. Windows, macOS and Android, where the encoder is there; never on Linux. A --capture with one that is missing fails (exit 1). See --quality and --deinterlace.\n"
        "                           hdv-mov and hdv-mkv are written live, every GOP decoded to check it: undamaged GOPs are copied; damaged ones (tape dropouts: a lost or flagged packet, or anything the decoder had to conceal) are encoded again from the decoded pictures as MPEG-2 of the same size and bit rate; lost pictures repeat the one before and lost audio is silence, so each file keeps the tape's length and its sync, with timestamps from 0. Frames re-encoded or with silenced audio count as errors. Not truly lossless: editors such as DaVinci Resolve take the files better, but can no longer tell where the damage was; for a truly lossless copy use hdv-ts. They always split into scenes, as with --split (each recording gets its own numbered file). If the computer cannot keep up (checking, or repairing a badly damaged tape), the capture stops (exit 4): use hdv-ts then.\n"
        "                           hdv-ts-repair (.m2t or .ts, only with this key: the extension alone means hdv-ts) checks and repairs in the same way, but stays the tape's own transport stream: only the packets of damaged pictures and damaged sound are replaced, the rest (timestamps, the tape's timecode, the recording date) stays as it came, and a tape without damage gives the same file as hdv-ts.\n"
        "  --quality N              H.264 / HEVC: 0 (best, biggest files) to 51 (smallest), like x264's CRF: 6 steps up halve the size (default 18)\n"
        "  --deinterlace yes|no     H.264 / HEVC: yes (default) turns every field into a frame (bwdif), 25i into 50p and 29.97i into 59.94p; no keeps the fields, storing each interlaced frame as one progressive picture, which loses quality on motion\n"
        "  --pcm-audio yes|no       hdv-mov and hdv-mkv: yes converts the tape's MP2 audio to 16-bit PCM, about 0.5 GB per hour more but more compatible; no copies the MP2 audio. Default: yes for hdv-mov (DaVinci Resolve imports a MOV with MP2 audio without sound), no for hdv-mkv\n"
        "  --timecode-track yes|no  dv-mov and hdv-mov: yes (default) adds a timecode track that starts at the tape's timecode, so that editors show it; hdv-mkv: stores that timecode as a tag (MKV has no timecode track; many programs ignore the tag). no leaves it out. A recording without timecode gets none either way\n"
        "  --aspect auto|4:3|16:9   (default auto) sets the display aspect ratio flag in the output file, for the formats that store one: avi, ffv1-mkv, h264-mkv, hevc-mkv, dv-avi, dv-mov, dv-h264-mkv, dv-hevc-mkv, hdv-mov, hdv-mkv, and the analog NUT stream on stdout. Raw .dv (dv) and .ts/.m2t (hdv-ts, hdv-ts-repair) files have no such flag and are unchanged: players take the aspect from the video itself. auto = from the stream for DV, 16:9 for HDV, 4:3 for analog.\n"
        "  --split                  scene split (DV/HDV): a confirmed timecode or recording-date break (HDV: also a jump of the camera's clock, or its mark for a new recording) starts a new file. Always on for hdv-mov and hdv-mkv. Files are named NAME-0001.EXT, NAME-0002.EXT, ... (NAME is the --capture path without its extension). A new file is only started once the new scene is at least 1 s and 1 MB long; shorter scraps are appended to the previous file.\n"
        "  --title T                metadata title, stored by avi, ffv1-mkv, h264-mkv, hevc-mkv, dv-avi, dv-mov, dv-h264-mkv, dv-hevc-mkv, hdv-mov, hdv-mkv and the analog NUT stream on stdout, and by raw .ts/.m2t (hdv-ts, hdv-ts-repair, and HDV on stdout) as the DVB service name (ffprobe: the program's service_name; MediaInfo: \"Service name\"). Raw .dv (dv) files have no title. A tape that switches between DV and HDV gets it in each file whose format stores one.\n"
        "  --double-speed           Write a DV tape that plays in slow motion at normal speed: each frame once (a deck repeats it 2 to 16 times), its original sound, or every other sample where the deck slows the sound down (such decks may also delay it a little). Intended for use with --play-mode slow (or slow-fwd-1 ...): some decks read certain tapes much better in slow motion. The speed is measured from the frames; captured= and the times shown are of the tape. DV only.\n"
        "  --slow-speed auto|1..7   the slow play speed for --retry-slow (and for the re-reads of --double-speed --retry): auto (default) finds the one the deck reads the tape best at, 1 is its fastest, 7 its slowest (slow-fwd-1 to slowest-fwd of --play-mode); several can be the same on a deck, and one it refuses counts as auto\n"
        "  --keep-raw               keep the raw .dv/.ts next to a rewrapped file\n"
        "\n"
        "DV / HDV: retrying sections with errors (before the first action; every capture):\n"
        "  --retry                  the same as --retry-attempts auto (the GUIs' default). Off unless given.\n"
        "  --retry-attempts auto|auto:N|N\n"
        "                           retry sections with errors, N re-reads of each at most (1 to 10; 0 = off, the default). auto:N (2 to 10; auto = auto:3): another re-read only if the last one mended something. When the camera reads errors (dirt, a dropout), the capture winds back, reads the section again and keeps the best of every read (DV block by block, HDV GOP by GOP), so the file gets the cleanest copy the tape gives; with a plain N, a section with errors left gets all N. Bad spots close together are re-read in one go. Needs a camera that takes deck commands (start the tape with --play as usual); not with --capture -. Like the other --retry settings, it comes before the first action and applies to every capture.\n"
        "  --retry-window S         the longest stretch of tape held for one retry, 10 to 3600 seconds (at most 600 with --retry-store ram), or 0 (default): automatic, up to 20 minutes; a value that is set is used as it is (--retry-mode whole is not limited by it)\n"
        "  --retry-preroll S        how far before a section with errors the deck starts playing again, 1 to 30 seconds, or 0 (default): learned, just enough for how precisely the deck lands (twice the scatter of its landings plus a second to settle; 3 s for reverse search and 6 s for rewind until measured)\n"
        "  --retry-ignore S         do not re-read errors within S seconds of the start or end of a recording or a scene change, 0 to 600 (default 5; 0 = off): partial frames are normal there, and a deck needs a moment to lock on after PLAY (--retry-ignore-start: the old name)\n"
        "  --retry-wind auto|search|rew\n"
        "                           how a retry winds back: search = reverse search (PLAY FAST REVERSE: the tape stays threaded, no unloading and reloading as with stop and rewind, less wear; the search speeds are tried fastest first, those the camera does not have are left out, without one it rewinds), rew = rewind, auto (default) = search, rewind when that is much quicker (a long way back)\n"
        "  --retry-on any|uncorrected\n"
        "                           which errors ask for a re-read: any (default; also what the camera concealed) or uncorrected (errors nobody concealed, lost frames)\n"
        "  --retry-slow             re-read sections with errors in slow motion while the rest of the tape plays at normal speed (turns --retry on; DV only, on a deck with slow motion; --slow-speed sets the speed). With --slow-speed auto the first re-read plays on past its section until the best speed is found, and is repeated once more, on top of the set number, if errors are left. Not with --double-speed, where every re-read is slow anyway.\n"
        "  --retry-mode auto|section|whole\n"
        "                           section: rewind as soon as the section with errors is over (quickest for a few bad spots; a lone spot is re-read at once, the more errors follow the more is re-read in one go). whole: read to the end of the recording, then rewind once and re-read from the first error, pass after pass: far fewer rewinds, less deck and tape wear, the file is written at the end and the drive needs room for the tape twice. auto (default): the same as section\n"
        "  --retry-store auto|ram|file\n"
        "                           where held tape is kept: auto (default) memory for the first 60 s held, a temporary file next to the output beyond that (deleted afterwards); ram (at most 600 s); file (all of it). whole always uses a file\n"
        "\n"
        "Analog input (-i svideo | composite) signal path\n"
        "  Hardware decoder (--decoder hardware, the default): input -> input gain (--video-gain: auto = the chip's automatic gain, with --white-peak) -> converter -> the decoder chip (SAA7113): sync (--sync-mode), colour (--colour-*, --force-colour, --comb-filter, --chroma-delay), brightness detail (--prefilter, --sharpness, --peaking-centre) -> brightness, contrast, saturation, hue (in the chip) -> over USB -> --unlocked -> file\n"
        "  Software decoder (--decoder software): input -> input gain (--auto-gain on: steered by this program; off: --video-gain N) -> converter (in the decoder chip, which decodes nothing) -> the raw samples over USB -> this program: sync and line and frame time base correction, colour (--delay-line, --chroma-delay, --force-colour), --h-position -> brightness, contrast, saturation -> --unlocked -> file\n"
        "  Sound: line input -> --audio-gain (in the audio chip) -> file, the same with either decoder.\n"
        "  Below: [both] = with either decoder, [hw] = hardware decoder only, [sw] = software decoder only; an option for the other decoder is kept and does nothing.\n"
        "\n"
        "Analog: decoder\n"
        "  --decoder hardware|software\n"
        "                           hardware (default): the decoder chip (SAA7113) makes the picture. software: the raw capture image (araw) sends the raw samples and this program decodes them, with line and frame time base correction, also through a tape's damaged or missing vertical sync (PAL and NTSC, S-Video and composite; needs the marvindecode library next to the core; not on phones). Where the software decoder cannot run (PAL-M, PAL-N, PAL-60, NTSC 4.43, NTSC-J, SECAM, no library) the hardware decoder is used and the log says why. If this computer cannot decode in real time (a host buffer rides out stalls of about 3 s), a capture stops before a frame is lost, exit 4, and says so: use the hardware decoder then. Given before the first action, the input comes up on the chosen decoder at once\n"
        "  --chroma-delay N         [both] shift chroma left (negative) or right, in tenths of a pixel, -40 to 40 (default 0), can be used to fix colour bleeding on edges. Hardware decoder: whole pixels, -30 to 40; software decoder: S-Video only\n"
        "  --unlocked pass|repeat\n"
        "                           [both] while sync is lost: pass (default) shows whatever is passed to the input (snow, noise, garbled frames), repeat holds the last frame when there is no input sync. Only relevant for unstable inputs such as tape. The default comes from the settings file's [Analog] unlocked\n"
        "  --field-order tff|bff    [both] which field starts a frame, and what the file says: tff (default) top field first, bff bottom field first (DV material, such as a DV deck on the analog input)\n"
        "\n"
        "Analog: picture and sound (both decoders unless marked):\n"
        "  --brightness N           [both] 0 to 255 (default 128)\n"
        "  --contrast N             [both] 0 to 127 (default 64)\n"
        "  --saturation N           [both] 0 to 127 (default 64)\n"
        "  --hue N                  [hw] -128 to 127 (default 0); works on NTSC only, ignored for PAL and SECAM\n"
        "  --sharpness N            [hw] 0 to 3 (default 2); the decoder chip has four steps only\n"
        "  --audio-gain N           [both] the audio chip's line input gain, in tenths of a dB, -345 to 120 in steps of 15 (default 0 = 0 dB)\n"
        "  --video-gain auto|N      [both] the video input gain: automatic (default), or manual in tenths of a dB, -30 to 60 (-3 to +6 dB), if auto-gain produces undesired results, such as brightness changes\n"
        "                           with the hardware decoder auto is the chip's own automatic gain; with the software decoder auto is --auto-gain on, and a fixed N needs --auto-gain off\n"
        "  --auto-gain on|off       [sw] set the input gain of the ADC automatically (default on); off uses --video-gain N. To change the brightness or other properties of the picture, use --brightness, --contrast and --saturation, not the gain\n"
        "  --white-peak on|off      [hw] the automatic gain turns down where bright parts would clip (default off)\n"
        "  --force-colour on|off    [both] keep the colour on where the decoder would switch it off (the colour killer): for weak colour that flickers to black and white (default off)\n"
        "\n"
        "Analog: hardware decoder options (the decoder chip's own; the defaults are its usual settings):\n"
        "  --sync-mode vtr|tv       how the decoder follows the line sync: vtr (default) for tapes; tv (fast locking) for stable sources such as a camera, broadcast or DVD. On a worn VHS copy tv lost no fewer frames and the picture wobbled more\n"
        "  --colour-gain auto|N     automatic colour gain (default), or a fixed one, 0 to 127: 0 = 0.5 times, 36 = nominal (1.125), 127 = 7.5 times. Not for SECAM\n"
        "  --colour-bandwidth narrow|nominal|medium|wide\n"
        "                           colour detail: 620, 800 (default), 920 or 1000 kHz. Narrow cuts VHS colour noise, wide suits S-Video, broadcast or DVD. Not for SECAM\n"
        "  --colour-lock auto|nominal|fast\n"
        "                           how quickly the decoder follows the colour carrier; auto (default) is the standard's own: fast for PAL-M, PAL-N, PAL-60, NTSC 4.43 and NTSC-J. Not for SECAM\n"
        "  --comb-filter on|off     NTSC only: the chroma comb filter against rainbow patterns on fine detail (default off)\n"
        "  --prefilter on|off       lift the fine detail of the brightness signal before the sharpening (default off)\n"
        "  --peaking-centre 4.1|3.8|2.9|2.6\n"
        "                           the detail size, in MHz, that --sharpness works on (default 4.1); lower suits VHS. Composite only\n"
        "  The color spellings (--colour-gain as --color-gain, ...) and --peaking-center work too.\n"
        "\n"
        "Analog: software decoder options (--decoder software):\n"
        "  --delay-line on|off      PAL delay line: averages the chroma of neighbouring lines, which cancels hue errors (default on). On: less chroma noise; off: more chroma detail\n"
        "  --h-position N           picture position, in pixels, -40 to 40 (default 0)\n"
        "  --full-frame on|off      capture full frame video with horizontal and vertical blanking included (default off). The output file is 864 x 628 (PAL) or 864 x 528 (NTSC); ffmpeg cuts the picture out again with crop=720:576:144:46 or crop=720:480:144:38\n"
        "  --write-raw-samples BASE developer option, with --decoder software: also write the raw samples the software decoder gets, one byte per sample at 13.5 MHz: BASE.pal.y.u8 and BASE.pal.c.u8 (S-Video: luma, chroma) or BASE.pal.cvbs.u8 (composite); ntsc in place of pal for NTSC. They grow by 27 MB (S-Video) or 13.5 MB (composite) a second, from the moment the input comes up, not only while capturing. Decode them offline with ycdec (decode/ycdecode/README.md). Existing files are never written over. Only before the first action\n"
        "\n"
        "Deck actions (DV/HDV input):\n"
        "  --rew --ff --play --pause --stop --eject\n"
        "                           transport command; returns as soon as the deck accepted it (use a wait to wait for the action to complete). Closes an open capture first (the tape keeps running); --stop also stops the tape; --eject stops a moving tape and ejects the cassette (only on a deck that can eject on command: most camcorders cannot, exit 3). DV/HDV input only.\n"
        "  --play-mode NAME         transport command with any PLAY (search, slow, frame step, reverse) or WIND mode of the AV/C tape spec, like the actions above (closes an open capture first; returns once the deck accepted it). A deck has only some of them: one it refuses or does not have fails with exit 3 (see --list-play-modes). Names (speeds rise left to right: slow 6 is slower than slow 1, fast 6 faster than fast 1):\n"
        "                             forward:  next-frame slowest-fwd slow-fwd-6 .. slow-fwd-1 x1 ff-1 .. ff-6 fastest-fwd\n"
        "                             reverse:  prev-frame slowest-rev slow-rev-6 .. slow-rev-1 x1-rev fr-1 .. fr-6 fastest-rev\n"
        "                             also:     forward forward-pause reverse reverse-pause (PLAY c3 75 / 7d / 65 / 6d: forward = --play, forward-pause = --pause)\n"
        "                             slow:     tries slow-fwd-1 to slow-fwd-6 and slowest-fwd while the tape plays and takes the one with the least errors in picture and sound, the fastest of similar ones (the log says which and how fast)\n"
        "                             WIND:     wind-ff wind-rew wind-hs-rew wind-stop (c4 75 / 65 / 45 / 60: = --ff, --rew, high speed rewind, --stop)\n"
        "  --avc-play OP, --avc-wind OP\n"
        "                           the same with the operand byte in hex (0x00 to 0xff): PLAY 00 20 c3 OP / WIND 00 20 c4 OP, also for operands without a name\n"
        "  --seek HH:MM:SS:FF       winds the tape to this timecode and leaves the deck paused there (within a few frames): FF or REW to a few seconds before it (watching the deck's timecode while it winds), then PLAY up to it and PAUSE. --play --capture FILE after it captures from there. Closes an open capture first. Fails with exit 3 when the tape ends first, the deck shows no timecode (blank tape) or it pauses more than 2 s away. DV/HDV input only.\n"
        "  --where                  prints where the tape is: the deck's state, its timecode and the camera's name. Moves nothing; an open capture stays open (its state and timecode come from the capture then). DV/HDV input only.\n"
        "  --list-play-modes        asks the deck which of the modes above it has (AV/C SPECIFIC INQUIRY, answered without moving the tape) and prints one line per mode: IMPLEMENTED, NOT IMPLEMENTED, REJECTED or no answer. DV/HDV input only.\n"
        "\n"
        "Capture and wait:\n"
        "  --capture PATH           start capturing to PATH; the file format comes from --format, else from the extension, else the default (see --format). It stays open across any number of waits and closes at the next transport action, the next --capture or the end of the arguments, whichever comes first. Put a wait after it, or the end of the arguments is reached at once and the capture closes immediately.\n"
        "                           A tape that changes format (DV/HDV, PAL/NTSC, HDV 1080i/720p; aspect or audio mode too, except into raw .dv) goes on in a new file in the new format, NAME-0002.EXT and so on (with --split: the next scene number). On a FAT32 drive, which takes no file over 4 GiB, a DV or HDV file goes on in the next one the same way before it gets there; an analog capture stops there, exit 4.\n"
        "                           PATH - writes the stream to stdout (pipe it into a program): DV as raw DIF, HDV as MPEG-TS, analog as NUT (YUY2 + PCM). --format is ignored; --split is refused; once per command line. If the reader exits or cannot keep up, or the tape changes between DV and HDV, the capture stops, exit 4.\n"
        "  --wait-any COND[,COND...]\n"
        "                           block until any condition is met\n"
        "  --wait-all COND[,COND...]\n"
        "                           block until all conditions are met\n"
        "  --wait [COND[,COND...]]  same as --wait-any; bare --wait is --wait-any idle\n"
        "  Any number of waits can follow each other; they run one after another.\n"
        "\n"
        "Playout (separate programs):\n"
        "  Analog playout (S-Video, composite and the audio out of a MovieBox Deluxe, 700-USB or 710-USB): MarvinPlayoutAnalog (MarvinPlayoutAnalog --help).\n"
        "  DV / HDV playout over FireWire (the unit as a tape deck): MarvinPlayoutDV (MarvinPlayoutDV --help).\n"
        "\n"
        "Wait conditions (DUR is HH:MM:SS or HH:MM:SS:FF, no leading +; or plain: 80s, 1m30s, 2h, 1h2m3s, or a bare number of seconds such as 80; at most 99:59:59. In HH:MM:SS minutes and seconds are 0-59: write 00:01:00 or 1m, not 00:00:60. timecode= takes only HH:MM:SS:FF):\n"
        "  idle[=DUR]               the deck was moving after the last transport command and is now stopped or paused, and has stayed still for DUR (default 00:00:05; never less than about 3 s). Met at once if no transport command was sent since the last idle wait and the deck is stopped or paused. DV/HDV input only.\n"
        "  signal[=DUR]             a signal has been present without a break for DUR (default 00:00:05)\n"
        "  nosignal[=DUR]           no signal without a break for DUR (default 00:01:00)\n"
        "  tape-end                 the deck left PLAY by itself after playing the tape forward for a moment: it stopped, or rewound or searched back on its own, as camcorders do at the end of the tape (or someone pressed stop on it). A command from this program (a retry winding back, --stop) is not counted. DV/HDV input only.\n"
        "  timecode=HH:MM:SS:FF     the deck timecode reaches or passes this value in the direction the tape moves; fails if the deck goes idle first. DV/HDV input only. While winding the deck says its timecode only about once a second, so the tape goes on well past it before a following --stop: to position the tape use --seek.\n"
        "  wallclock=DUR            DUR of real time has passed since the wait began\n"
        "  captured=DUR             the file of the open capture is DUR long: frames written, divided by the frame rate. Time without a signal does not count. Counted over the whole capture, not from the start of the wait. Needs an open --capture before it in the arguments; works on every input.\n"
        "  Analog inputs only allow signal, nosignal, wallclock and captured.\n"
        "  To the end of a tape: --wait-any tape-end,nosignal=00:01:00. tape-end ends it where the camera stops or rewinds by itself; nosignal where it plays on into blank tape after the last recording (many camcorders do), which tape-end does not see. (A deck that goes on sending one still picture there: tape-end after 15 s, and nosignal counts too.)\n"
        "\n"
        "How a wait is evaluated (polled about 10 times a second):\n"
        "  - wallclock, timecode, captured and tape-end latch: once met they stay met for the rest of that wait.\n"
        "  - idle, signal and nosignal are states: the durations count only inside the current wait (from its start or from when the state began, if later), and under --wait-all they must all be true at the same moment.\n"
        "  - --wait-any: a condition that is met beats one that failed (timecode when the deck went idle first), whatever the order; the wait fails only when every condition has failed. --wait-all: one failure fails the wait. No camera or no tape fails idle and timecode at once.\n"
        "  - wallclock counts from the start of the wait, not from the first captured frame: after --play --capture f --wait wallclock=00:00:15 the file is shorter by the time the deck needs to start playing (about 3 s seen). Use captured= for the length of the file.\n"
        "  - Winding for a duration (--rew/--ff --wait wallclock=00:00:30) depends on the deck's wind speed, so the position reached is not precise; do not use it to position the tape. Many decks report the timecode only while playing or stopped, so timecode waits are most reliable during --play.\n"
        "\n"
        "Exit codes: 0 ok, 1 usage error, 2 device or bring-up error, 3 deck error, 4 capture ended abnormally (including a file that could not be written completely when it was closed, which gives 4 also after Ctrl-C or a deck error), 5 a capture received no video (nothing written), 130 cancelled (Ctrl-C; also SIGTERM, SIGHUP and SIGQUIT, and closing the console window on Windows: the files are finished first, and a tape this command line started is stopped. A second Ctrl-C quits at once and leaves the files unfinished; the other signals never do. A process killed outright (Task Manager, Stop-Process, taskkill /F, kill -9) can do neither: the files are left unfinished and the tape keeps running). A capture that gets no video, e.g. an empty tape, leaves no file; the later steps still run and the script exits 5 at the end, unless a more severe error (1-4, 130) occurs first.\n"
        "\n"
        "Examples:\n"
        "  Capture the whole tape, retrying sections with errors; stops at the end of the tape, or after a minute of blank tape:\n"
        "    --retry --rew --wait --play --capture tape01.avi --wait-any tape-end,nosignal=00:01:00 --stop\n"
        "  A clip between two timecodes, then stop the tape:\n"
        "    --seek 00:14:30:00 --play --capture clip.dv --wait-any timecode=00:21:00:00 --stop\n"
        "  Where is the tape?\n"
        "    --where\n"
        "  Analog: wait for a signal, stop 30 s after it is lost or after 4 hours:\n"
        "    -i svideo --std pal --capture vhs.mkv --wait-any signal=00:00:05 --wait-any nosignal=00:00:30,captured=04:00:00\n"
        "  Stop when the deck is idle and the picture has been gone for 10 s:\n"
        "    --rew --wait --play --capture t.avi --wait-all idle,nosignal=00:00:10\n"
        "\n"
        "-h, --help, or no arguments at all: this text, followed by the device list. --list-devices: the device list alone (with -d ID: only that unit; --debug: with the debug log). --version: the version.\n";
}

/* ---- the parser -------------------------------------------------------------------- */

typedef struct {
    marvin_script_t *sc;
    char *err;
    size_t err_cap;
    marvin_input_t input;
    marvin_format_t fmt[3];
    int fmt_set[3];
    marvin_aspect_t aspect;
    int split;
    char title[MARVIN_TEXT_MAX];
    int keep_raw;
    int overwrite;
    int deinterlace;
    int video_quality;
    int pcm_audio, timecode_track;
    int slow_play, retry_slow, slow_speed;
    int retry, retry_attempts, retry_window_s, retry_preroll_s, retry_trigger, retry_mode, retry_storage, retry_ignore_s, retry_wind;
    int started;
    int capture_open;
    int capture_fresh;          /* the last action was a --capture (no wait after it yet) */
    const char *fresh_path;
    const char *open_path;      /* the --capture that is open (capture_open) */
    int ejected;                /* an --eject came before: no tape for what follows */
    int stdout_used;            /* a --capture - was seen: only one per script */
} parser_t;

static marvin_status_t fail(parser_t *p, const char *fmt, ...)
{
    if (p->err && p->err_cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(p->err, p->err_cap, fmt, ap);
        va_end(ap);
    }
    return MARVIN_ERR_ARG;
}

static marvin_script_item_t *item_add(parser_t *p)
{
    marvin_script_t *sc = p->sc;
    if (sc->nitems == sc->cap_items) {
        int ncap = sc->cap_items ? sc->cap_items * 2 : 16;
        marvin_script_item_t *n = realloc(sc->items, (size_t)ncap * sizeof(*n));
        if (!n)
            return NULL;
        sc->items = n;
        sc->cap_items = ncap;
    }
    marvin_script_item_t *it = &sc->items[sc->nitems++];
    memset(it, 0, sizeof(*it));
    it->step = -1;
    return it;
}

static int parse_int(const char *s, int32_t *out)
{
    if (!s || !*s)
        return 0;
    char *end;
    long v = strtol(s, &end, 10);
    if (*end || v < -1000000 || v > 1000000)
        return 0;
    *out = (int32_t)v;
    return 1;
}

static int fmt_kind(marvin_format_t f)
{
    switch (f) {
    case MARVIN_FMT_ANALOG_AVI: case MARVIN_FMT_ANALOG_FFV1_MKV:
    case MARVIN_FMT_ANALOG_H264_MKV: case MARVIN_FMT_ANALOG_HEVC_MKV: return MARVIN_KIND_ANALOG;
    case MARVIN_FMT_DV_RAW: case MARVIN_FMT_DV_AVI: case MARVIN_FMT_DV_MOV:
    case MARVIN_FMT_DV_H264_MKV: case MARVIN_FMT_DV_HEVC_MKV: return MARVIN_KIND_DV;
    default: return MARVIN_KIND_HDV;
    }
}

static int fmt_from_key(const char *key, marvin_format_t *out)
{
    static const struct { const char *key; marvin_format_t f; } tbl[] = {
        { "dv", MARVIN_FMT_DV_RAW }, { "dv-avi", MARVIN_FMT_DV_AVI }, { "dv-mov", MARVIN_FMT_DV_MOV },
        { "dv-h264-mkv", MARVIN_FMT_DV_H264_MKV }, { "dv-hevc-mkv", MARVIN_FMT_DV_HEVC_MKV },
        { "hdv-ts", MARVIN_FMT_HDV_TS }, { "hdv-ts-repair", MARVIN_FMT_HDV_TS_REPAIR },
        { "hdv-mov", MARVIN_FMT_HDV_MOV }, { "hdv-mkv", MARVIN_FMT_HDV_MKV },
        { "avi", MARVIN_FMT_ANALOG_AVI }, { "ffv1-mkv", MARVIN_FMT_ANALOG_FFV1_MKV },
        { "h264-mkv", MARVIN_FMT_ANALOG_H264_MKV }, { "hevc-mkv", MARVIN_FMT_ANALOG_HEVC_MKV },
    };
    for (unsigned i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
        if (strcmp(key, tbl[i].key) == 0) {
            *out = tbl[i].f;
            return 1;
        }
    return 0;
}

static int std_from_key(const char *s, marvin_std_t *out)
{
    static const struct { const char *name; marvin_std_t std; } tbl[] = {
        { "auto", MARVIN_STD_AUTO }, { "pal", MARVIN_STD_PAL }, { "ntsc", MARVIN_STD_NTSC },
        { "pal-m", MARVIN_STD_PAL_M }, { "pal-n", MARVIN_STD_PAL_N }, { "pal-60", MARVIN_STD_PAL_60 },
        { "ntsc-443", MARVIN_STD_NTSC_443 }, { "ntsc443", MARVIN_STD_NTSC_443 },
        { "ntsc-j", MARVIN_STD_NTSC_J }, { "secam", MARVIN_STD_SECAM },
    };
    for (unsigned i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
        if (ieq(s, tbl[i].name)) {
            *out = tbl[i].std;
            return 1;
        }
    return 0;
}

static int32_t *settings_control_slot(marvin_script_settings_t *st, marvin_control_t c)
{
    switch (c) {
    case MARVIN_CTL_BRIGHTNESS: return &st->control_brightness;
    case MARVIN_CTL_CONTRAST: return &st->control_contrast;
    case MARVIN_CTL_SATURATION: return &st->control_saturation;
    case MARVIN_CTL_HUE: return &st->control_hue;
    case MARVIN_CTL_SHARPNESS: return &st->control_sharpness;
    case MARVIN_CTL_AUDIO_GAIN: return &st->control_audio_gain;
    default: return NULL;
    }
}

static int is_analog(const parser_t *p) { return p->input != MARVIN_INPUT_DV; }

marvin_status_t marvin_script_parse_args(int argc, const char *const *argv, marvin_script_t **out,
                                         char *err, size_t err_cap)
{
    if (err && err_cap)
        err[0] = 0;
    if (!out)
        return MARVIN_ERR_ARG;
    *out = NULL;
    marvin_script_t *sc = calloc(1, sizeof(*sc));
    if (!sc)
        return MARVIN_ERR_NOMEM;
    sc->initial.size = sizeof(sc->initial);

    parser_t p;
    memset(&p, 0, sizeof(p));
    p.sc = sc;
    p.err = err;
    p.err_cap = err_cap;
    p.input = MARVIN_INPUT_DV;
    p.retry_ignore_s = MARVIN_RETRY_IGNORE_DEFAULT;
    for (int k = 0; k < 3; k++)
        p.fmt[k] = k_default_format[k];
    p.deinterlace = MARVIN_DEINTERLACE_DEFAULT;
    p.video_quality = MARVIN_QUALITY_DEFAULT;
    p.pcm_audio = -1;       /* the format's default */
    p.timecode_track = 1;

    if (argc <= 0) {
        sc->help = 1;
        *out = sc;
        return MARVIN_OK;
    }
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            sc->help = 1;
            *out = sc;
            return MARVIN_OK;
        }
    }
    /* the other two that print something and do nothing else; of the rest of the line only what
     * applies to the listing is looked at, wherever it stands: -d / --device ID (only that unit) and
     * --debug (the listing's debug log) */
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "--list-devices") == 0) {
            if (strcmp(argv[i], "--version") == 0) {
                sc->version = 1;
            } else {
                sc->list_devices = 1;
                for (int j = 0; j < argc; j++) {
                    const char *a = argv[j], *v = NULL;
                    if (strcmp(a, "--debug") == 0)
                        sc->debug = 1;
                    else if (strncmp(a, "--device=", 9) == 0)
                        v = a + 9;
                    else if ((strcmp(a, "-d") == 0 || strcmp(a, "--device") == 0) && j + 1 < argc)
                        v = argv[++j];
                    if (v && *v && strlen(v) < sizeof(sc->device)) {
                        snprintf(sc->device, sizeof(sc->device), "%s", v);
                        sc->has_device = 1;
                    }
                }
            }
            *out = sc;
            return MARVIN_OK;
        }
    }

    marvin_status_t rc = MARVIN_OK;
    for (int i = 0; i < argc && rc == MARVIN_OK; i++) {
        const char *arg = argv[i];
        char name[64];
        const char *inl = NULL; /* value after '=' */
        if (arg[0] == '-' && arg[1] == '-') {
            const char *eq = strchr(arg, '=');
            size_t n = eq ? (size_t)(eq - arg) : strlen(arg);
            if (n >= sizeof(name))
                return marvin_script_destroy(sc), fail(&p, "unknown option \"%s\"", arg);
            memcpy(name, arg, n);
            name[n] = 0;
            inl = eq ? eq + 1 : NULL;
        } else if (arg[0] == '-' && arg[1] && !arg[2]) {
            /* short options */
            const char *long_name = arg[1] == 'd' ? "--device" : arg[1] == 'i' ? "--input" : NULL;
            if (!long_name) {
                marvin_script_destroy(sc);
                return fail(&p, "unknown option \"%s\"", arg);
            }
            snprintf(name, sizeof(name), "%s", long_name);
        } else {
            marvin_script_destroy(sc);
            return fail(&p, "unexpected argument \"%s\" (a value belongs right after the option that takes it)", arg);
        }

#define FAIL(...) do { rc = fail(&p, __VA_ARGS__); goto parse_end; } while (0)
        /* the value of a setting: after '=' or the next word, whatever it is */
        const char *val = NULL;
        static const char *const value_opts[] = { "--device", "--log", "--write-raw-samples", "--input", "--std", "--format", "--aspect",
            "--title", "--brightness", "--contrast", "--saturation", "--hue", "--sharpness", "--audio-gain", "--sync-mode",
            "--quality", "--deinterlace", "--pcm-audio", "--timecode-track", "--retry-attempts", "--retry-window",
            "--retry-preroll", "--retry-on", "--retry-mode", "--retry-store", "--retry-ignore", "--retry-ignore-start", "--retry-wind",
            "--slow-speed" };
        int takes_value = 0;
        for (unsigned k = 0; k < sizeof(value_opts) / sizeof(value_opts[0]); k++)
            if (strcmp(name, value_opts[k]) == 0)
                takes_value = 1;
        marvin_control_t opt_ctl = MARVIN_CTL_BRIGHTNESS;  /* --brightness ... --peaking-centre */
        int is_control = strncmp(name, "--", 2) == 0 && marvin_controls_from_option(name + 2, &opt_ctl);
        if (is_control)
            takes_value = 1;
        if (takes_value) {
            if (inl)
                val = inl;
            else if (i + 1 < argc)
                val = argv[++i];
            else
                FAIL("%s needs a value", name);
        }
        int is_setting = takes_value || strcmp(name, "--split") == 0 || strcmp(name, "--keep-raw") == 0 ||
                         strcmp(name, "--double-speed") == 0 || strcmp(name, "--overwrite") == 0 || strcmp(name, "--retry") == 0 ||
                         strcmp(name, "--retry-slow") == 0;
        if (is_setting && p.capture_open)
            FAIL("%s comes after --capture %s, but a setting only applies to the --capture after it: "
                 "put %s before --capture %s", name, p.open_path, name, p.open_path);
        int is_flag = strcmp(name, "--split") == 0 || strcmp(name, "--keep-raw") == 0 ||
                      strcmp(name, "--double-speed") == 0 || strcmp(name, "--retry") == 0 ||
                      strcmp(name, "--retry-slow") == 0 ||
                      strcmp(name, "--overwrite") == 0 || strcmp(name, "--debug") == 0 ||
                      strcmp(name, "--exit-when-done") == 0;
        if (is_flag && inl)
            FAIL("%s takes no value (got \"%s\")", name, inl);
        /* the retry is configuration: once, for every capture */
        if ((strncmp(name, "--retry-", 8) == 0 || strcmp(name, "--retry") == 0) && p.started)
            FAIL("%s must come before the first action: it applies to every capture", name);

        if (strcmp(name, "--device") == 0) {
            if (p.started)
                FAIL("%s must come before the first action", name);
            if (!*val)
                FAIL("%s needs a value", name);
            snprintf(sc->device, sizeof(sc->device), "%s", val);
            sc->has_device = 1;
        } else if (strcmp(name, "--log") == 0) {
            if (p.started)
                FAIL("%s must come before the first action", name);
            if (!*val)
                FAIL("%s needs a file name", name);
            if (strlen(val) >= sizeof(sc->log_path))
                FAIL("--log: path too long");
            snprintf(sc->log_path, sizeof(sc->log_path), "%s", val);
        } else if (strcmp(name, "--write-raw-samples") == 0) {
            if (p.started)
                FAIL("%s must come before the first action", name);
            if (!*val)
                FAIL("%s needs a base name (BASE.pal.y.u8 / BASE.pal.c.u8 or BASE.pal.cvbs.u8)", name);
            if (strlen(val) + 16 >= sizeof(sc->raw_samples))
                FAIL("--write-raw-samples: path too long");
            snprintf(sc->raw_samples, sizeof(sc->raw_samples), "%s", val);
        } else if (strcmp(name, "--input") == 0) {
            marvin_input_t in;
            if (strcmp(val, "dv") == 0) in = MARVIN_INPUT_DV;
            else if (strcmp(val, "svideo") == 0) in = MARVIN_INPUT_SVIDEO;
            else if (strcmp(val, "composite") == 0) in = MARVIN_INPUT_COMPOSITE;
            else FAIL("--input: expected dv, svideo or composite, got \"%s\"", val);
            p.input = in;
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_INPUT;
            it->input = in;
            if (!p.started) {
                sc->initial.has_input = 1;
                sc->initial.input = in;
            }
        } else if (strcmp(name, "--std") == 0) {
            marvin_std_t std;
            if (!std_from_key(val, &std))
                FAIL("--std: unknown standard \"%s\" (auto pal ntsc pal-m pal-n pal-60 ntsc-443 ntsc-j secam)", val);
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_STD;
            it->std = std;
            if (!p.started) {
                sc->initial.has_std = 1;
                sc->initial.std = std;
            }
        } else if (strcmp(name, "--format") == 0) {
            marvin_format_t f;
            if (!fmt_from_key(val, &f))
                FAIL("--format: unknown format \"%s\" (dv dv-avi dv-mov dv-h264-mkv dv-hevc-mkv hdv-ts hdv-ts-repair hdv-mov hdv-mkv "
                     "avi ffv1-mkv h264-mkv hevc-mkv)", val);
            int k = fmt_kind(f);
            p.fmt[k] = f;
            p.fmt_set[k] = 1;
            if (!p.started) {
                if (k == MARVIN_KIND_ANALOG) { sc->initial.has_format_analog = 1; sc->initial.format_analog = f; }
                else if (k == MARVIN_KIND_DV) { sc->initial.has_format_dv = 1; sc->initial.format_dv = f; }
                else { sc->initial.has_format_hdv = 1; sc->initial.format_hdv = f; }
            }
        } else if (strcmp(name, "--aspect") == 0) {
            if (strcmp(val, "auto") == 0) p.aspect = MARVIN_ASPECT_AUTO;
            else if (strcmp(val, "4:3") == 0) p.aspect = MARVIN_ASPECT_4_3;
            else if (strcmp(val, "16:9") == 0) p.aspect = MARVIN_ASPECT_16_9;
            else FAIL("--aspect: expected auto, 4:3 or 16:9, got \"%s\"", val);
            if (!p.started) { sc->initial.has_aspect = 1; sc->initial.aspect = p.aspect; }
        } else if (strcmp(name, "--split") == 0) {
            p.split = 1;
            if (!p.started) { sc->initial.has_split = 1; sc->initial.split = 1; }
        } else if (strcmp(name, "--title") == 0) {
            if (strlen(val) >= MARVIN_TEXT_MAX)
                FAIL("--title: too long");
            snprintf(p.title, sizeof(p.title), "%s", val);
            if (!p.started) {
                sc->initial.has_title = 1;
                snprintf(sc->initial.title, sizeof(sc->initial.title), "%s", val);
            }
        } else if (strcmp(name, "--keep-raw") == 0) {
            p.keep_raw = 1;
            if (!p.started) { sc->initial.has_keep_raw = 1; sc->initial.keep_raw = 1; }
        } else if (strcmp(name, "--quality") == 0) {
            int32_t q;
            if (!parse_int(val, &q) || q < MARVIN_QUALITY_MIN || q > MARVIN_QUALITY_MAX)
                FAIL("--quality: expected a whole number from %d to %d, got \"%s\"", MARVIN_QUALITY_MIN,
                     MARVIN_QUALITY_MAX, val);
            p.video_quality = (int)q;
            if (!p.started) { sc->initial.has_video_quality = 1; sc->initial.video_quality = (int)q; }
        } else if (strcmp(name, "--deinterlace") == 0) {
            int d;
            if (ieq(val, "yes")) d = MARVIN_DEINTERLACE_DOUBLE_RATE;
            else if (ieq(val, "no")) d = MARVIN_DEINTERLACE_KEEP_FIELDS;
            else FAIL("--deinterlace: expected yes or no, got \"%s\"", val);
            p.deinterlace = d;
            if (!p.started) { sc->initial.has_deinterlace = 1; sc->initial.deinterlace = d; }
        } else if (strcmp(name, "--pcm-audio") == 0 || strcmp(name, "--timecode-track") == 0) {
            int on = ieq(val, "yes");
            if (!on && !ieq(val, "no"))
                FAIL("%s: expected yes or no, got \"%s\"", name, val);
            if (strcmp(name, "--pcm-audio") == 0) {
                p.pcm_audio = on;
                if (!p.started) { sc->initial.has_pcm_audio = 1; sc->initial.pcm_audio = on; }
            } else {
                p.timecode_track = on;
                if (!p.started) { sc->initial.has_timecode_track = 1; sc->initial.timecode_track = on; }
            }
        } else if (strcmp(name, "--double-speed") == 0) {
            p.slow_play = 1;
        } else if (strcmp(name, "--slow-speed") == 0) {
            int32_t v = 0;
            if (!ieq(val, "auto") && (!parse_int(val, &v) || v < 1 || v > marvin_deck_speeds_slow_count()))
                FAIL("--slow-speed: expected auto or a whole number from 1 to %d, got \"%s\"",
                     marvin_deck_speeds_slow_count(), val);
            p.slow_speed = v ? marvin_deck_speeds_slow_first() + (int)v - 1 : 0;
        } else if (strcmp(name, "--retry-slow") == 0) {
            p.retry = p.retry_slow = 1;
        } else if (strcmp(name, "--retry") == 0) {
            /* on, with the default number of re-reads (unless --retry-attempts gives one) */
            p.retry = 1;
        } else if (strcmp(name, "--retry-attempts") == 0 || strcmp(name, "--retry-window") == 0 ||
                   strcmp(name, "--retry-preroll") == 0) {
            int which = strcmp(name, "--retry-attempts") == 0 ? 0 : strcmp(name, "--retry-window") == 0 ? 1 : 2;
            int lo = which == 1 ? MARVIN_RETRY_WINDOW_MIN : 1;
            int hi = which == 0 ? MARVIN_RETRY_ATTEMPTS_MAX : which == 1 ? MARVIN_RETRY_WINDOW_MAX
                                                                      : MARVIN_RETRY_PREROLL_MAX;
            int32_t v;
            /* attempts: 0 = off; window and preroll: 0 = automatic */
            if (which == 0 && (ieq(val, "auto") || !strncmp(val, "auto:", 5))) {
                v = 3;
                if (val[4] && (!parse_int(val + 5, &v) || v < 2 || v > hi))
                    FAIL("%s: expected auto:N with N from 2 to %d, got \"%s\"", name, hi, val);
                p.retry = 1;
                p.retry_attempts = MARVIN_RETRY_ATTEMPTS_AUTO((int)v);
                continue;
            }
            if (!parse_int(val, &v) || ((v < lo || v > hi) && v != 0))
                FAIL("%s: expected %sa whole number from %d to %d, got \"%s\"", name,
                     which ? "0 (automatic) or " : "auto, auto:N, 0 (off) or ", lo, hi, val);
            if (which == 0) {
                p.retry_attempts = (int)v;
                p.retry = v > 0;
            }
            else if (which == 1) p.retry_window_s = (int)v;
            else p.retry_preroll_s = (int)v;
        } else if (strcmp(name, "--retry-ignore") == 0 || strcmp(name, "--retry-ignore-start") == 0) {
            int32_t v;
            if (!parse_int(val, &v) || v < 0 || v > MARVIN_RETRY_IGNORE_MAX)
                FAIL("%s: expected a whole number from 0 to %d, got \"%s\"", name, MARVIN_RETRY_IGNORE_MAX, val);
            p.retry_ignore_s = (int)v;
        } else if (strcmp(name, "--retry-wind") == 0) {
            if (ieq(val, "auto")) p.retry_wind = MARVIN_RETRY_BACK_AUTO;
            else if (ieq(val, "search")) p.retry_wind = MARVIN_RETRY_BACK_SEARCH;
            else if (ieq(val, "rew")) p.retry_wind = MARVIN_RETRY_BACK_REWIND;
            else FAIL("--retry-wind: expected auto, search or rew, got \"%s\"", val);
        } else if (strcmp(name, "--retry-mode") == 0) {
            if (ieq(val, "auto")) p.retry_mode = MARVIN_RETRY_AUTO;
            else if (ieq(val, "section")) p.retry_mode = MARVIN_RETRY_EACH_SECTION;
            else if (ieq(val, "whole")) p.retry_mode = MARVIN_RETRY_WHOLE_TAPE;
            else FAIL("--retry-mode: expected auto, section or whole, got \"%s\"", val);
        } else if (strcmp(name, "--retry-store") == 0) {
            if (ieq(val, "auto")) p.retry_storage = MARVIN_RETRY_STORAGE_AUTO;
            else if (ieq(val, "ram")) p.retry_storage = MARVIN_RETRY_IN_MEMORY;
            else if (ieq(val, "file")) p.retry_storage = MARVIN_RETRY_IN_FILE;
            else FAIL("--retry-store: expected auto, ram or file, got \"%s\"", val);
        } else if (strcmp(name, "--retry-on") == 0) {
            if (ieq(val, "any")) p.retry_trigger = MARVIN_RETRY_ON_ANY_DAMAGE;
            else if (ieq(val, "uncorrected")) p.retry_trigger = MARVIN_RETRY_ON_UNCORRECTED;
            else FAIL("--retry-on: expected any or uncorrected, got \"%s\"", val);
        } else if (strcmp(name, "--overwrite") == 0) {
            p.overwrite = 1;
        } else if (strcmp(name, "--debug") == 0) {
            sc->debug = 1;
        } else if (strcmp(name, "--exit-when-done") == 0) {
            sc->exit_when_done = 1;
        } else if (is_control) {
            /* the picture and audio controls: whole numbers, kept as before (the session clamps
             * them); the decoder options checked against their range. --video-gain and
             * --colour-gain take "auto" for the automatic gain, a number turns it off. */
            marvin_control_t c = opt_ctl, agc = c == MARVIN_CTL_VIDEO_GAIN ? MARVIN_CTL_VIDEO_AGC
                                            : c == MARVIN_CTL_COLOUR_GAIN ? MARVIN_CTL_COLOUR_AGC : MARVIN_CTL_COUNT;
            const marvin_control_desc_t *d = marvin_controls_desc(c);
            int32_t v = 0;
            int auto_gain = agc != MARVIN_CTL_COUNT && ieq(val, "auto");
            if (c < MARVIN_CTL_FIRST_DECODER_OPTION) {
                if (!parse_int(val, &v))
                    FAIL("%s: expected a whole number, got \"%s\"", name, val);
            } else if (!auto_gain && !marvin_controls_parse_value(c, val, &v)) {
                if (d->kind == MARVIN_CTL_KIND_TOGGLE)
                    FAIL("%s: expected on or off, got \"%s\"", name, val);
                if (d->kind == MARVIN_CTL_KIND_CHOICE)
                    FAIL("%s: expected %s, got \"%s\"", name, marvin_controls_choice_words(c), val);
                FAIL("%s: expected %sa whole number from %d to %d, got \"%s\"", name,
                     agc != MARVIN_CTL_COUNT ? "auto or " : "", (int)d->min, (int)d->max, val);
            }
            /* the gain's AGC first, then (with a number) the gain itself */
            for (int k = 0; k < 2; k++) {
                marvin_control_t ic = k == 0 ? agc : c;
                int32_t iv = k == 0 ? auto_gain : v;
                if (ic == MARVIN_CTL_COUNT || (k == 1 && auto_gain))
                    continue;
                marvin_script_item_t *it = item_add(&p);
                if (!it) { rc = MARVIN_ERR_NOMEM; goto parse_end; }
                it->kind = MARVIN_SITEM_CONTROL;
                it->ctl = ic;
                it->value = iv;
                if (!p.started) {
                    sc->initial.controls_set |= 1u << ic;
                    sc->initial.controls[ic] = iv;
                    int32_t *slot = settings_control_slot(&sc->initial, ic);
                    if (slot)
                        *slot = iv;
                }
            }
        } else if (strcmp(name, "--sync-mode") == 0) {
            marvin_sync_mode_t m;
            if (ieq(val, "vtr")) m = MARVIN_SYNC_VTR;
            else if (ieq(val, "tv")) m = MARVIN_SYNC_TV;
            else FAIL("--sync-mode: expected vtr or tv, got \"%s\"", val);
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_SYNC;
            it->value = (int32_t)m;
        } else if (strcmp(name, "--rew") == 0 || strcmp(name, "--ff") == 0 || strcmp(name, "--play") == 0 ||
                   strcmp(name, "--pause") == 0 || strcmp(name, "--stop") == 0 ||
                   strcmp(name, "--eject") == 0) {
            if (inl)
                FAIL("%s takes no value (got \"%s\")", name, inl);
            if (is_analog(&p))
                FAIL("%s needs the DV input; analog inputs have no deck", name);
            /* what is probably not meant: */
            if (p.capture_fresh)
                FAIL("%s right after --capture %s closes that capture before it gets a frame: put a wait "
                     "between them (for example --capture FILE --wait nosignal=00:00:30 %s)", name,
                     p.fresh_path, name);
            if (p.ejected && strcmp(name, "--eject") != 0)
                FAIL("%s after --eject: the cassette is out", name);
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_STEP;
            it->step = sc->nsteps++;
            p.ejected = strcmp(name, "--eject") == 0;
            it->step_kind = strcmp(name, "--rew") == 0 ? MARVIN_SSTEP_REW : strcmp(name, "--ff") == 0 ? MARVIN_SSTEP_FF
                            : strcmp(name, "--play") == 0 ? MARVIN_SSTEP_PLAY : strcmp(name, "--pause") == 0 ? MARVIN_SSTEP_PAUSE
                            : strcmp(name, "--eject") == 0 ? MARVIN_SSTEP_EJECT : MARVIN_SSTEP_STOP;
            p.started = 1;
            p.capture_open = 0;
        } else if (strcmp(name, "--play-mode") == 0 || strcmp(name, "--avc-play") == 0 ||
                   strcmp(name, "--avc-wind") == 0 || strcmp(name, "--list-play-modes") == 0) {
            int list = strcmp(name, "--list-play-modes") == 0;
            if (list && inl)
                FAIL("%s takes no value (got \"%s\")", name, inl);
            if (!list && !inl && i + 1 < argc && !(argv[i + 1][0] == '-' && argv[i + 1][1] == '-'))
                inl = argv[++i];
            uint8_t opcode = strcmp(name, "--avc-wind") == 0 ? 0xc4 : 0xc3, operand = 0;
            if (strcmp(name, "--play-mode") == 0 && inl && ieq(inl, "slow")) {
                opcode = 0;
            } else if (strcmp(name, "--play-mode") == 0) {
                const marvin_deck_mode_t *m = inl ? marvin_deck_modes_find(inl) : NULL;
                if (!m)
                    FAIL("--play-mode: %s \"%s\" (see --help for the names, or --list-play-modes)",
                         inl ? "unknown mode" : "needs a mode name, got", inl ? inl : "");
                opcode = m->opcode;
                operand = m->operand;
            } else if (!list) {
                const char *v = inl ? inl : "";
                if (v[0] == '0' && (v[1] == 'x' || v[1] == 'X'))
                    v += 2;
                char *end = NULL;
                unsigned long x = *v ? strtoul(v, &end, 16) : 256;
                if (x > 0xff || !end || *end)
                    FAIL("%s: expected an operand byte in hex, 0x00 to 0xff (for example 0x47), got \"%s\"",
                         name, inl ? inl : "");
                operand = (uint8_t)x;
            }
            if (is_analog(&p))
                FAIL("%s needs the DV input; analog inputs have no deck", name);
            if (p.capture_fresh)
                FAIL("%s right after --capture %s closes that capture before it gets a frame: put a wait "
                     "between them (for example --capture FILE --wait nosignal=00:00:30 %s)", name,
                     p.fresh_path, name);
            if (p.ejected)
                FAIL("%s after --eject: the cassette is out", name);
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_STEP;
            it->step = sc->nsteps++;
            it->step_kind = list ? MARVIN_SSTEP_LIST_MODES : MARVIN_SSTEP_MODE;
            it->mode_opcode = opcode;
            it->mode_operand = operand;
            p.started = 1;
            p.capture_open = 0;
        } else if (strcmp(name, "--where") == 0) {
            /* only asks: an open capture stays open (its wait still has to come) */
            if (inl)
                FAIL("%s takes no value (got \"%s\")", name, inl);
            if (is_analog(&p))
                FAIL("%s needs the DV input; analog inputs have no deck", name);
            if (p.ejected)
                FAIL("%s after --eject: the cassette is out", name);
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_STEP;
            it->step = sc->nsteps++;
            it->step_kind = MARVIN_SSTEP_WHERE;
            p.started = 1;
        } else if (strcmp(name, "--seek") == 0) {
            if (!inl && i + 1 < argc && !(argv[i + 1][0] == '-' && argv[i + 1][1] == '-'))
                inl = argv[++i];
            char why[96];
            marvin_tc_t tc;
            if (!inl || !*inl)
                FAIL("--seek needs a timecode (HH:MM:SS:FF)");
            if (!marvin_tc_parse(inl, &tc, why, sizeof(why)))
                FAIL("--seek %s: %s", inl, why);
            if (is_analog(&p))
                FAIL("%s needs the DV input; analog inputs have no deck", name);
            if (p.capture_fresh)
                FAIL("%s right after --capture %s closes that capture before it gets a frame: put a wait "
                     "between them (for example --capture FILE --wait nosignal=00:00:30 %s)", name,
                     p.fresh_path, name);
            if (p.ejected)
                FAIL("%s after --eject: the cassette is out", name);
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_STEP;
            it->step = sc->nsteps++;
            it->step_kind = MARVIN_SSTEP_SEEK;
            it->seek_tc = tc;
            p.started = 1;
            p.capture_open = 0;
        } else if (strcmp(name, "--capture") == 0) {
            if (!inl && i + 1 < argc && !(argv[i + 1][0] == '-' && argv[i + 1][1] == '-'))
                inl = argv[++i];
            if (!inl || !*inl)
                FAIL("--capture needs a file name (or - for stdout)");
            if (p.capture_fresh)
                FAIL("--capture %s right after --capture %s: the first one would get nothing; put a wait "
                     "between them", inl, p.fresh_path);
            if (p.ejected)
                FAIL("--capture after --eject: the cassette is out");
            if (strlen(inl) >= MARVIN_PATH_MAX)
                FAIL("--capture: path too long");
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_STEP;
            it->step = sc->nsteps++;
            it->step_kind = MARVIN_SSTEP_CAPTURE;
            marvin_script_capture_t *c = &it->cap;
            snprintf(c->path, sizeof(c->path), "%s", inl);
            c->aspect = p.aspect;
            c->split = p.split;
            snprintf(c->title, sizeof(c->title), "%s", p.title);
            c->keep_raw = p.keep_raw;
            c->overwrite = p.overwrite;
            c->deinterlace = p.deinterlace;
            c->video_quality = p.video_quality;
            c->pcm_audio = p.pcm_audio;
            c->timecode_track = p.timecode_track;
            c->slow_play = p.slow_play;
            c->retry_slow = p.retry && p.retry_slow && !p.slow_play;
            c->slow_play_speed = p.slow_speed;
            c->retry = p.retry;
            c->retry_attempts = p.retry_attempts;
            c->retry_window_s = p.retry_window_s;
            c->retry_preroll_s = p.retry_preroll_s;
            c->retry_trigger = p.retry_trigger;
            c->retry_mode = p.retry_mode;
            c->retry_storage = p.retry_storage;
            c->retry_ignore_s = p.retry_ignore_s;
            c->retry_wind = p.retry_wind;
            for (int k = 0; k < 3; k++)
                c->format[k] = p.fmt[k];
            if (strcmp(inl, "-") == 0) {
                if (p.split)
                    FAIL("--capture -: --split does not apply to a stream on stdout");
                if (p.stdout_used)
                    FAIL("--capture - can be used only once (the stream has one stdout)");
                p.stdout_used = 1;
                c->to_stdout = 1;
            } else {
                char ext[16];
                marvin_script_split_ext(inl, c->base, sizeof(c->base), ext, sizeof(ext));
                if (strcmp(ext, "m2t") == 0 || strcmp(ext, "ts") == 0)   /* default is m2t; keep a typed .ts */
                    marvin_str_copy(c->ts_ext, sizeof(c->ts_ext), ext);  /* "m2t" or "ts" */
                marvin_format_t extfmt[3];
                unsigned unsupp = 0;
                int known = ext[0] && marvin_script_ext_formats(ext, extfmt, &unsupp);
                /* No extension at all (no dot in the file name): each kind's default format and
                 * extension are used, silently. A dot that is not a known extension is a mistake. */
                const char *leaf = inl;
                for (const char *q = inl; *q; q++)
                    if (*q == '/' || *q == '\\')
                        leaf = q + 1;
                int no_ext = strchr(leaf, '.') == NULL;
                if (!known && !no_ext && !(p.fmt_set[0] || p.fmt_set[1] || p.fmt_set[2]))
                    FAIL("--capture %s: cannot tell the format from the file name (use .dv .avi .mov .ts .m2t "
                         ".mkv, no extension for the default, or give --format)", inl);
                for (int k = 0; k < 3; k++) {
                    if (p.fmt_set[k])
                        continue;
                    if (!known)
                        c->format[k] = k_default_format[k];
                    else {
                        c->format[k] = extfmt[k];
                        if (unsupp & (1u << k))
                            c->warn_mask |= 1u << k;
                    }
                }
            }
            p.started = 1;
            p.capture_open = 1;
            p.capture_fresh = 1;
            p.fresh_path = inl;
            p.open_path = inl;
        } else if (strcmp(name, "--playout") == 0 || strcmp(name, "--playout-time") == 0) {
            FAIL("%s: analog playout is a separate program now: MarvinPlayoutAnalog (MarvinPlayoutAnalog --help)", name);
        } else if (strcmp(name, "--wait") == 0 || strcmp(name, "--wait-any") == 0 ||
                   strcmp(name, "--wait-all") == 0) {
            int bare_ok = strcmp(name, "--wait") == 0;
            p.capture_fresh = 0;
            if (!inl && i + 1 < argc && !(argv[i + 1][0] == '-' && argv[i + 1][1] == '-'))
                inl = argv[++i];
            if (!inl && !bare_ok)
                FAIL("%s needs a condition list", name);
            marvin_script_item_t *it = item_add(&p);
            if (!it) { rc = MARVIN_ERR_NOMEM; break; }
            it->kind = MARVIN_SITEM_STEP;
            it->step = sc->nsteps++;
            it->step_kind = MARVIN_SSTEP_WAIT;
            it->wait_all = strcmp(name, "--wait-all") == 0;
            if (!inl) {
                it->nconds = 1;
                it->conds[0].kind = MARVIN_COND_IDLE;
                marvin_dur_parse(k_default_idle, &it->conds[0].tc, NULL, 0);
            } else {
                char buf[256];
                if (strlen(inl) >= sizeof(buf))
                    FAIL("%s: condition list too long", name);
                snprintf(buf, sizeof(buf), "%s", inl);
                char *save = buf;
                for (;;) {
                    char *comma = strchr(save, ',');
                    if (comma)
                        *comma = 0;
                    char why[160];
                    if (it->nconds >= MARVIN_SCRIPT_MAX_CONDS)
                        FAIL("%s: too many conditions (max %d)", name, MARVIN_SCRIPT_MAX_CONDS);
                    if (!marvin_script_cond_parse(save, &it->conds[it->nconds], why, sizeof(why)))
                        FAIL("%s %s: %s", name, inl, why);
                    marvin_script_cond_t *cd = &it->conds[it->nconds++];
                    if (is_analog(&p) && (cd->kind == MARVIN_COND_IDLE || cd->kind == MARVIN_COND_TIMECODE ||
                                          cd->kind == MARVIN_COND_TAPE_END))
                        FAIL("%s %s: %s needs the DV input; analog inputs only allow signal, nosignal, "
                             "wallclock and captured", name, inl,
                             cd->kind == MARVIN_COND_IDLE ? "idle" : cd->kind == MARVIN_COND_TAPE_END ? "tape-end" : "timecode");
                    if (cd->kind == MARVIN_COND_CAPTURED && !p.capture_open)
                        FAIL("%s %s: captured needs an open capture (a --capture before it, with no "
                             "transport action in between)", name, inl);
                    if (!comma)
                        break;
                    save = comma + 1;
                }
            }
            p.started = 1;
        } else {
            FAIL("unknown option \"%s\"", arg);
        }
#undef FAIL
    }
    if (rc == MARVIN_OK && sc->raw_samples[0] &&
        !((sc->initial.controls_set & (1u << MARVIN_CTL_DECODER)) && sc->initial.controls[MARVIN_CTL_DECODER] == 1))
        rc = fail(&p, "--write-raw-samples needs --decoder software before the first action (the raw samples "
                  "are what the software decoder gets)");
    if (rc == MARVIN_OK && p.capture_fresh && !sc->help) {
        /* the end of the arguments closes it at once */
        rc = fail(&p, "--capture %s is the last action, so it closes at once and gets nothing: put a "
                  "wait after it (for example --wait nosignal=00:00:30)", p.fresh_path);
    }
parse_end:
    if (rc != MARVIN_OK) {
        marvin_script_destroy(sc);
        return rc;
    }
    *out = sc;
    return MARVIN_OK;
}

void marvin_script_destroy(marvin_script_t *sc)
{
    if (!sc)
        return;
    free(sc->items);
    free(sc);
}

marvin_script_t *marvin_script_clone(const marvin_script_t *sc)
{
    if (!sc)
        return NULL;
    marvin_script_t *c = malloc(sizeof(*c));
    if (!c)
        return NULL;
    *c = *sc;
    c->items = NULL;
    c->cap_items = c->nitems = 0;
    if (sc->nitems > 0) {
        c->items = malloc((size_t)sc->nitems * sizeof(*c->items));
        if (!c->items) {
            free(c);
            return NULL;
        }
        memcpy(c->items, sc->items, (size_t)sc->nitems * sizeof(*c->items));
        c->nitems = c->cap_items = sc->nitems;
    }
    return c;
}

marvin_status_t marvin_script_step_description(const marvin_script_t *sc, int step, char *out, size_t cap)
{
    if (!sc || !out || cap == 0 || step < 0 || step >= sc->nsteps)
        return MARVIN_ERR_ARG;
    int analog_in = 0;   /* the last -i before this step was an analog one */
    for (int i = 0; i < sc->nitems; i++) {
        const marvin_script_item_t *it = &sc->items[i];
        if (it->kind == MARVIN_SITEM_INPUT)
            analog_in = it->input != MARVIN_INPUT_DV;
        if (it->kind != MARVIN_SITEM_STEP || it->step != step)
            continue;
        switch (it->step_kind) {
        case MARVIN_SSTEP_REW: snprintf(out, cap, "rew"); break;
        case MARVIN_SSTEP_FF: snprintf(out, cap, "ff"); break;
        case MARVIN_SSTEP_PLAY: snprintf(out, cap, "play"); break;
        case MARVIN_SSTEP_PAUSE: snprintf(out, cap, "pause"); break;
        case MARVIN_SSTEP_STOP: snprintf(out, cap, "stop"); break;
        case MARVIN_SSTEP_EJECT: snprintf(out, cap, "eject"); break;
        case MARVIN_SSTEP_MODE: {
            if (!it->mode_opcode) {
                snprintf(out, cap, "play-mode slow (the slow motion this deck does best)");
                break;
            }
            const marvin_deck_mode_t *m = marvin_deck_modes_by_code(it->mode_opcode, it->mode_operand);
            if (m)
                snprintf(out, cap, "play-mode %s (%s, %02x %02x)", m->name, m->label, it->mode_opcode,
                         it->mode_operand);
            else
                snprintf(out, cap, "%s 0x%02x (%02x %02x)", it->mode_opcode == 0xc4 ? "avc-wind" : "avc-play",
                         it->mode_operand, it->mode_opcode, it->mode_operand);
            break;
        }
        case MARVIN_SSTEP_LIST_MODES: snprintf(out, cap, "list-play-modes"); break;
        case MARVIN_SSTEP_WHERE: snprintf(out, cap, "where"); break;
        case MARVIN_SSTEP_SEEK: {
            char tc[16];
            marvin_tc_format(&it->seek_tc, tc, sizeof(tc));
            snprintf(out, cap, "seek %s", tc);
            break;
        }
        case MARVIN_SSTEP_CAPTURE:
            snprintf(out, cap, "capture %s", it->cap.path);
            /* HDV MOV / MKV always split into scenes: say so where --split was not given, and not
             * after an analog -i (no HDV can arrive there) */
            if (!analog_in && !it->cap.split && !it->cap.to_stdout &&
                marvin_fmt_always_splits(it->cap.format[MARVIN_KIND_HDV])) {
                size_t l = strlen(out);
                snprintf(out + l, cap > l ? cap - l : 0, " (HDV: split into scenes, as HDV %s always is)",
                         it->cap.format[MARVIN_KIND_HDV] == MARVIN_FMT_HDV_MOV ? "MOV" : "MKV");
            }
            break;
        case MARVIN_SSTEP_WAIT: {
            size_t n = (size_t)snprintf(out, cap, "%s ", it->wait_all ? "wait-all" : "wait-any");
            for (int k = 0; k < it->nconds && n < cap; k++) {
                char t[32];
                marvin_script_cond_text(&it->conds[k], t, sizeof(t));
                n += (size_t)snprintf(out + n, cap - n, "%s%s", k ? "," : "", t);
            }
            break;
        }
        }
        return MARVIN_OK;
    }
    return MARVIN_ERR_ARG;
}
