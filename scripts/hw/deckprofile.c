/*
 * deckprofile -- drives a deck by a list of steps and writes down where the tape is, as often as the deck answers:
 * TRANSPORT STATE, TIME CODE and ABSOLUTE TRACK NUMBER in turn, and what every frame of the stream says. For
 * docs/tested-players.md and the retry engine's deck model. Developer tool, built by scripts/hw/deckprofile.sh.
 *
 *   deckprofile DEVICE OUT.csv STEP...
 *     play stop rew ff pause   transport commands
 *     XXXX                     any other, as opcode and operand (c34f: reverse search fastest)
 *     w:SECONDS                wait
 *     stopped:SECONDS          wait until the deck says that it stopped, at most so long
 *     below:SECONDS above:SECONDS   wait until TIME CODE is below / above that (60 s at most)
 *     x:HEX                    a longer command (x:0020512000300500: TIME CODE search, FF SS MM HH)
 *     q:HEX                    a status query, its answer into the log
 *
 * Lines of OUT.csv: seconds, kind, ...
 *   cmd,NAME,ANSWERED,CTYPE   state,CTYPE,OPCODE,OPERAND   tc|atn,CTYPE,BYTES   q,QUERY,ANSWER
 *   dv,TIMECODE,ATN,BF,STA%,DATE TIME    hdv,DTS,BYTES,SEQ,ERROR
 */
#include "marvin_session_priv.h"
#include "marvin_session.h"
#include "marvin_api.h"
#include "marvin_deck.h"
#include "hdv_error.h"
#include "dv_error.h"
#include "dv_subcode.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *g_ev;
static double T0;
static volatile sig_atomic_t g_quit;
static marvin_session_t *S;
static int g_turn, g_kind;              /* what the poll in flight asks for: 1 = ATN, 2 = a query of ours */
static uint8_t g_q[8];
static unsigned g_qlen;

static double now(void) { return marvin_session_now() - T0; }

static void hex(FILE *f, const uint8_t *p, int n)
{
    for (int i = 0; i < n; i++) fprintf(f, "%02x", p[i]);
}

/* ---- the session's polls: ours instead */

void __real_marvin_deck_async_start_query(marvin_deck_async_t *a, marvin_hw_1394_t *l, uint16_t n, marvin_deck_query_t q, double t);
void __wrap_marvin_deck_async_start_query(marvin_deck_async_t *a, marvin_hw_1394_t *l, uint16_t n, marvin_deck_query_t q, double t)
{
    static const uint8_t ATN[8] = { 0x01, 0x20, 0x52, 0x71, 0xff, 0xff, 0xff, 0xff };
    (void)q;
    g_kind = 0;
    if (g_qlen) {
        g_kind = 2;
        marvin_deck_async_start_bytes(a, l, n, g_q, g_qlen, 1, t);
        g_qlen = 0;
        return;
    }
    g_turn = (g_turn + 1) % 3;
    if (g_turn == 2) {
        g_kind = 1;
        marvin_deck_async_start_bytes(a, l, n, ATN, 8, 1, t);
        return;
    }
    __real_marvin_deck_async_start_query(a, l, n, g_turn ? MARVIN_DECK_QUERY_TIMECODE : MARVIN_DECK_QUERY_STATE, t);
}

marvin_deck_async_status_t __real_marvin_deck_async_poll(marvin_deck_async_t *a, double t);
marvin_deck_async_status_t __wrap_marvin_deck_async_poll(marvin_deck_async_t *a, double t)
{
    marvin_deck_async_status_t before = a->status, st = __real_marvin_deck_async_poll(a, t);
    if (before != MARVIN_DECK_ASYNC_RUNNING || st == MARVIN_DECK_ASYNC_RUNNING || !g_ev || a->cmd[0] == 0x02) return st;
    int n = a->resp_len;
    if (a->cmd[0] == 0x00) return st;
    fprintf(g_ev, "%.3f,", now());
    if (g_kind == 2) { fprintf(g_ev, "q,"); hex(g_ev, a->cmd, (int)a->cmd_len); fprintf(g_ev, ","); hex(g_ev, a->resp, n > 0 ? n : 0); }
    else if (a->cmd[2] == 0xd0) fprintf(g_ev, "state,%02x,%02x,%02x", n > 0 ? a->resp[0] : 0, n > 3 ? a->resp[2] : 0, n > 3 ? a->resp[3] : 0);
    else { fprintf(g_ev, "%s,%02x,", g_kind == 1 ? "atn" : "tc", n > 0 ? a->resp[0] : 0); if (n > 4) hex(g_ev, a->resp + 4, n - 4); }
    fprintf(g_ev, "\n");
    if (g_kind && n > 0) a->resp[0] = 0x08;       /* the session must not take it for a transport state */
    g_kind = 0;
    return st;
}

/* ---- the stream */

/* The frame's track number: bits 22-0 << 1 | bf, over three sync blocks (IEC 61834-2), the most frequent of all copies. */
static int frame_atn(const uint8_t *fr, size_t len, long *atn, int *bf)
{
    uint32_t v[64]; int n[64], k = 0;
    for (size_t s = 0; s + DV_SEQ_SIZE <= len && s < DV_SEQ_SIZE; s += DV_SEQ_SIZE) {      /* the first sequence: the frame's first track */
        int b[12]; memset(b, -1, sizeof(b));
        for (int j = 1; j <= 2; j++) {
            const uint8_t *p = fr + s + j * 80;
            if (p[0] >> 5 != 1) continue;
            for (int i = 0; i < 6; i++) { const uint8_t *q = p + 3 + 8 * i; if ((q[1] & 15) < 12) b[q[1] & 15] = (q[0] & 15) << 4 | q[1] >> 4; }
        }
        for (int g = 0; g < 12; g += 3) {
            if (b[g] < 0 || b[g + 1] < 0 || b[g + 2] < 0) continue;
            uint32_t x = (uint32_t)(b[g] | b[g + 1] << 8 | b[g + 2] << 16); int i = 0;
            while (i < k && v[i] != x) i++;
            if (i == k) { v[k] = x; n[k++] = 0; }
            n[i]++;
        }
    }
    int best = -1;
    for (int i = 0; i < k; i++) if (best < 0 || n[i] > n[best]) best = i;
    if (best < 0 || v[best] == 0xffffff) return 0;
    *atn = v[best] >> 1; *bf = v[best] & 1;
    return 1;
}

void __real_marvin_previewer_push_dv(void *p, const uint8_t *d, size_t len, int pal);
void __wrap_marvin_previewer_push_dv(void *p, const uint8_t *d, size_t len, int pal)
{
    dv_frame_info_t i; long atn = -1; int bf = 0;
    memset(&i, 0, sizeof(i));
    dv_subcode_parse_frame(d, len, &i);
    frame_atn(d, len, &atn, &bf);
    if (g_ev) {
        fprintf(g_ev, "%.3f,dv,", now());
        if (i.timecode.valid) fprintf(g_ev, "%02d:%02d:%02d:%02d", i.timecode.hour, i.timecode.minute, i.timecode.second, i.timecode.frame);
        fprintf(g_ev, ",%ld,%d,%d,", atn, bf, dv_error_sta14_pct(d, len));
        if (i.rec_date.valid) fprintf(g_ev, "%04d-%02d-%02d", i.rec_date.year, i.rec_date.month, i.rec_date.day);
        if (i.rec_time.valid) fprintf(g_ev, " %02d:%02d:%02d", i.rec_time.hour, i.rec_time.minute, i.rec_time.second);
        fprintf(g_ev, "\n");
    }
    __real_marvin_previewer_push_dv(p, d, len, pal);
}

void __real_hdv_error_analyze(void *st, const uint8_t *d, size_t n, int v, int a, hdv_unit_errors_t *o);
void __wrap_hdv_error_analyze(void *st, const uint8_t *d, size_t n, int v, int a, hdv_unit_errors_t *o)
{
    __real_hdv_error_analyze(st, d, n, v, a, o);
    if (g_ev) fprintf(g_ev, "%.3f,hdv,%lld,%u,%d,%d\n", now(), o->dts_valid ? (long long)o->dts : -1LL, (unsigned)(n * 188), o->seq_found, o->frame_error);
}

/* ---- the steps */

static void on_sig(int x) { (void)x; g_quit = 1; }

static marvin_deck_state_t tick(void)
{
    static double last;
    struct timespec q = { 0, 8000000 };
    nanosleep(&q, NULL);
    marvin_session_lock(S);
    S->seek_active = 1;
    if (now() - last > 0.1) { S->last_transport_poll_s = 0; last = now(); }
    marvin_deck_state_t d = S->deck;
    marvin_session_unlock(S);
    return d;
}

static void wait_s(double s) { double e = now() + s; while (now() < e && !g_quit) tick(); }

static void cmd_n(const char *name, const uint8_t *c, unsigned len)
{
    uint8_t resp[8] = { 0 }; int rl = 0, got = 0; unsigned tk = 0; double t = now();
    marvin_status_t ps = marvin_session_deck_bytes(S, c, len, 1, &tk);
    while (ps == MARVIN_OK && !(got = marvin_session_deck_bytes_result(S, tk, resp, 8, &rl)) && now() - t < 8) tick();
    marvin_session_lock(S);
    fprintf(g_ev, "%.3f,cmd,%s,%.3f,%02x\n", t, name, now(), got == 1 && rl > 0 ? resp[0] : 0); fflush(g_ev);
    marvin_session_unlock(S);
    printf("%8.1f %s: %02x\n", t, name, got == 1 && rl > 0 ? resp[0] : 0); fflush(stdout);
}

static void cmd(const char *name, uint8_t a, uint8_t b)
{
    const uint8_t c[4] = { 0x00, 0x20, a, b };
    cmd_n(name, c, 4);
}

static unsigned bytes_of(const char *s, uint8_t b[8])
{
    unsigned n = 0, v;
    for (; n < 8 && s[0] && s[1] && sscanf(s, "%2x", &v) == 1; s += 2)
        b[n++] = (uint8_t)v;
    return n;
}

int main(int argc, char **argv)
{
    if (argc < 4) { printf("deckprofile DEVICE OUT.csv STEP...\n"); return 1; }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    if (getenv("DECKPROFILE_DEBUG")) marvin_set_log_level(0);     /* the AV/C traffic */
    FILE *f = fopen(argv[2], "w");
    T0 = marvin_session_now();
    if (!f || marvin_open(argv[1], &S) != MARVIN_OK) { printf("open failed\n"); return 2; }
    marvin_set_input(S, MARVIN_INPUT_DV);
    double t = marvin_session_now(); int ok = 0;
    while (marvin_session_now() - t < 30 && !ok) {
        marvin_status_snapshot_t st = { .size = sizeof(st) };
        marvin_get_status(S, &st);
        ok = st.state == MARVIN_STATE_READY && st.camera_present > 0;
        struct timespec q = { 0, 50000000 }; nanosleep(&q, NULL);
        if (ok) printf("%s\n", st.camera_name);
    }
    if (!ok) { printf("no camera\n"); marvin_close(S); return 3; }
    for (;;) {              /* the session's own questions to the deck first */
        marvin_session_lock(S); int left = S->probe_next < marvin_deck_probe_count() || S->probe_inflight; marvin_session_unlock(S);
        if (!left || g_quit || now() > 60) break;
        struct timespec q = { 0, 50000000 }; nanosleep(&q, NULL);
    }
    marvin_session_lock(S);
    for (int k = 0; k < marvin_deck_probe_count(); k++) fprintf(f, "%.3f,probe,%s,%s\n", now(), marvin_deck_probe(k)->name, S->probe_res[k]);
    g_ev = f;
    marvin_session_unlock(S);
    wait_s(1.5);
    for (int i = 3; i < argc && !g_quit; i++) {
        const char *s = argv[i]; unsigned v; double d;
        if (!strcmp(s, "play")) cmd(s, 0xc3, 0x75);
        else if (!strcmp(s, "pause")) cmd(s, 0xc3, 0x7d);
        else if (!strcmp(s, "stop")) cmd(s, 0xc4, 0x60);
        else if (!strcmp(s, "rew")) cmd(s, 0xc4, 0x65);
        else if (!strcmp(s, "ff")) cmd(s, 0xc4, 0x75);
        else if (sscanf(s, "w:%lf", &d) == 1) wait_s(d);
        else if (sscanf(s, "stopped:%lf", &d) == 1) {
            double e = now() + d, since = 0; wait_s(3);
            while (now() < e && !g_quit) { if (tick() != MARVIN_DECK_STOPPED) since = 0; else if (!since) since = now(); else if (now() - since > 1.5) break; }
            printf("%8.1f %s\n", now(), since ? "stopped" : "did not stop"); fflush(stdout);
        } else if (sscanf(s, "below:%lf", &d) == 1 || sscanf(s, "above:%lf", &d) == 1) {
            const int below = s[0] == 'b'; const double t0 = marvin_session_now(); int done = 0;
            while (!done && !g_quit && marvin_session_now() - t0 < 60) {
                tick();
                marvin_session_lock(S);
                const double tc = S->deck_tc.hour * 3600.0 + S->deck_tc.minute * 60 + S->deck_tc.second;
                /* (what it said before the wind is no news; 23:59:.. is before 0) */
                done = S->deck_tc_valid && S->deck_tc_s > t0 + 2 && (below ? tc < d || tc > 80000 : tc > d && tc < 80000);
                marvin_session_unlock(S);
            }
        } else if (!strncmp(s, "q:", 2)) {
            uint8_t b[8] = { 0 }; const unsigned n = bytes_of(s + 2, b);
            marvin_session_lock(S); memcpy(g_q, b, 8); g_qlen = n; marvin_session_unlock(S);
            wait_s(0.5);
        } else if (!strncmp(s, "x:", 2)) {
            uint8_t b[8] = { 0 }; const unsigned n = bytes_of(s + 2, b);
            cmd_n(s, b, n);
        } else if (strlen(s) == 4 && sscanf(s, "%4x", &v) == 1) cmd(s, (uint8_t)(v >> 8), (uint8_t)v);
        else { printf("unknown step %s\n", s); break; }
    }
    if (g_quit) { g_quit = 0; cmd("stop", 0xc4, 0x60); }
    marvin_session_lock(S); g_ev = NULL; marvin_session_unlock(S);
    fclose(f);
    marvin_close(S);
    printf("done, %.0f s\n", now());
    return 0;
}
