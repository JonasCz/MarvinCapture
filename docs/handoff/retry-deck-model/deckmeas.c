/* measures a deck: deckmeas SERIAL OUTBASE [prep-seconds of reverse search] */
#include "marvin_session_priv.h"
#include "marvin_session.h"
#include "marvin_api.h"
#include "hdv_error.h"
#include <stdio.h>
#include <string.h>
#include <signal.h>
static FILE *g_ev, *g_ix, *g_raw; static double T0; static volatile int g_quit; static long long g_off; static marvin_session_t *S;
static double now(void) { return marvin_session_now() - T0; }
static unsigned long long fnv(const uint8_t *d, size_t n) { unsigned long long h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) h = (h ^ d[i]) * 1099511628211ull; return h; }
void __real_marvin_previewer_push_dv(void *p, const uint8_t *d, size_t len, int pal);
void __wrap_marvin_previewer_push_dv(void *p, const uint8_t *d, size_t len, int pal)
{
    if (g_ix) { fprintf(g_ix, "%.3f,dv,%s,%u,%lld\n", now(), S ? S->timecode : "", (unsigned)len, g_off); g_off += (long long)fwrite(d, 1, len, g_raw); }
    __real_marvin_previewer_push_dv(p, d, len, pal);
}
void __real_hdv_error_analyze(void *st, const uint8_t *d, size_t n, int v, int a, hdv_unit_errors_t *o);
void __wrap_hdv_error_analyze(void *st, const uint8_t *d, size_t n, int v, int a, hdv_unit_errors_t *o)
{
    __real_hdv_error_analyze(st, d, n, v, a, o);
    if (g_ix) { fprintf(g_ix, "%.3f,hdv,%lld,%u,%lld,%d,%d,%016llx\n", now(), o->dts_valid ? (long long)o->dts : -1LL, (unsigned)(n * 188), g_off, o->seq_found, o->frame_error, fnv(d, n * 188)); g_off += (long long)fwrite(d, 188, n, g_raw) * 188; }
}
static void on_sig(int x) { (void)x; g_quit = 1; }
static void sleep_until(double t)
{
    static int st0 = -1; static double tc0; static char s0[16];
    while (now() < t && !g_quit) {
        marvin_session_lock(S);
        S->seek_active = 1;
        int st = S->deck; double ts = S->deck_tc_s; long long f = S->deck_tc_frames; char tc[16]; snprintf(tc, sizeof(tc), "%s", S->timecode); int sig = S->signal;
        marvin_session_unlock(S);
        if (st != st0) { fprintf(g_ev, "%.3f,state,%s,%d\n", now(), marvin_deck_state_name(st), sig); st0 = st; }
        if (ts != tc0) { fprintf(g_ev, "%.3f,tc,%lld,%d\n", ts - T0, f, sig); tc0 = ts; }
        if (strcmp(tc, s0)) { fprintf(g_ev, "%.3f,disp,%s,%d\n", now(), tc, sig); strcpy(s0, tc); }
        { struct timespec q = { 0, 8000000 }; nanosleep(&q, NULL); }
    }
}
static int cmd(const char *name, uint8_t a, uint8_t b)
{
    uint8_t c[4] = { 0x00, 0x20, a, b }, resp[8] = { 0 }; int rl = 0; unsigned tk = 0; double t = now();
    marvin_status_t ps = marvin_session_deck_bytes(S, c, 4, 1, &tk);
    int got = 0;
    while (ps == MARVIN_OK && !(got = marvin_session_deck_bytes_result(S, tk, resp, 8, &rl)) && now() - t < 6) sleep_until(now() + 0.01);
    fprintf(g_ev, "%.3f,cmd,%s,%02x%02x,%.3f,%02x\n", t, name, a, b, now(), got == 1 && rl > 0 ? resp[0] : 0);
    fflush(g_ev);
    return got == 1 && rl > 0 && resp[0] == 0x09;
}
static void play(double s) { if (!cmd("play", 0xc3, 0x75)) { cmd("stop", 0xc4, 0x60); sleep_until(now() + 1); cmd("play", 0xc3, 0x75); } sleep_until(now() + s); }
int main(int argc, char **argv)
{
    char p[600]; signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    snprintf(p, sizeof(p), "%s.ev.csv", argv[2]); g_ev = fopen(p, "w");
    T0 = marvin_session_now();
    if (!g_ev || marvin_open(argv[1], &S) != MARVIN_OK) { printf("open failed\n"); return 2; }
    marvin_set_input(S, MARVIN_INPUT_DV);
    double t = marvin_session_now(); int ok = 0;
    while (marvin_session_now() - t < 30 && !ok) { marvin_status_snapshot_t st = { .size = sizeof(st) }; marvin_get_status(S, &st); ok = st.state == MARVIN_STATE_READY && st.camera_present > 0; struct timespec q = { 0, 50000000 }; nanosleep(&q, NULL); }
    if (!ok) { printf("%s: no camera\n", argv[1]); marvin_close(S); return 3; }
    snprintf(p, sizeof(p), "%s.ix.csv", argv[2]); FILE *ix = fopen(p, "w");
    snprintf(p, sizeof(p), "%s.raw", argv[2]); g_raw = fopen(p, "wb"); setvbuf(g_raw, NULL, _IOFBF, 8 << 20);
    sleep_until(now() + 16);     /* the session's own questions to the deck first */
    marvin_session_lock(S); g_ix = ix; marvin_session_unlock(S);
    if (argc > 3) { cmd("prep", 0xc4, 0x65); sleep_until(now() + atof(argv[3])); }
    if (argc > 4) {     /* the full speeds, a stretch searched both ways and then read */
        play(10);
        static const double D[] = { 5, 3, 9 };
        for (int i = 0; i < 3 && !g_quit; i++) { cmd("ff7", 0xc3, 0x3f); sleep_until(now() + D[i]); play(6); cmd("fr7", 0xc3, 0x4f); sleep_until(now() + D[i]); play(7); }
        for (int i = 0; i < 3 && !g_quit; i++) { cmd("FF", 0xc4, 0x75); sleep_until(now() + 4 + 3 * i); play(8); cmd("REW", 0xc4, 0x65); sleep_until(now() + 4 + 3 * i); play(8); }
        if (!g_quit) { cmd("ff7", 0xc3, 0x3f); sleep_until(now() + 4); play(5); cmd("fr7", 0xc3, 0x4f); sleep_until(now() + 7); play(75); }
        goto end;
    }
    play(8);
    static const struct { const char *n; uint8_t a, b; double s; const char *rn; uint8_t ra, rb; } Q[] = {
        { "ff1", 0xc3, 0x39, 5, "fr1", 0xc3, 0x49 }, { "ff2", 0xc3, 0x3a, 5, "fr2", 0xc3, 0x4a }, { "ff3", 0xc3, 0x3b, 5, "fr3", 0xc3, 0x4b },
        { "ff4", 0xc3, 0x3c, 5, "fr4", 0xc3, 0x4c }, { "ff5", 0xc3, 0x3d, 5, "fr5", 0xc3, 0x4d }, { "ff6", 0xc3, 0x3e, 5, "fr6", 0xc3, 0x4e },
        { "ff7", 0xc3, 0x3f, 5, "fr7", 0xc3, 0x4f }, { "FF", 0xc4, 0x75, 6, "REW", 0xc4, 0x65 }, { "ff7", 0xc3, 0x3f, 3, "fr7", 0xc3, 0x4f },
        { "ff7", 0xc3, 0x3f, 10, "fr7", 0xc3, 0x4f }, { "FF", 0xc4, 0x75, 4, "REW", 0xc4, 0x65 }, { "FF", 0xc4, 0x75, 9, "REW", 0xc4, 0x65 },
    };
    for (unsigned i = 0; i < sizeof(Q) / sizeof(Q[0]) && !g_quit; i++) {
        if (!cmd(Q[i].n, Q[i].a, Q[i].b)) continue;
        sleep_until(now() + Q[i].s); play(6);
        if (g_quit) break;
        if (cmd(Q[i].rn, Q[i].ra, Q[i].rb)) { sleep_until(now() + Q[i].s); play(6); }
    }
end:
    g_quit = 0; cmd("stop", 0xc4, 0x60); sleep_until(now() + 3);
    marvin_session_lock(S); g_ix = NULL; marvin_session_unlock(S);
    fclose(ix); fclose(g_raw); fclose(g_ev); printf("%s: done, %.0f s\n", argv[1], now());
    marvin_close(S);
    return 0;
}
