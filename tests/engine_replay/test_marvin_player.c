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

/*
 * ctest: playback of captured files (marvin_media_probe, marvin_media_thumbnail, marvin_player_*) on
 * every container a capture writes (tests/data/README.md): the first picture shows while
 * paused, playing gives pictures on time and the sine as sound, a seek lands on its picture,
 * the end stops playback and play starts again from the beginning. A codec the core does not
 * decode is reported as not playable.
 *
 * Usage: test_marvin_player <test data dir>
 */

#include "replay_test_util.h"

#include <math.h>

typedef struct {
    const char *name;
    int width, height, dar_num, dar_den;
    double duration;
} media_t;

static const media_t MEDIA[] = {
    { "dv-pal.dv", 720, 576, 4, 3, 2.0 },
    { "dv-pal.avi", 720, 576, 4, 3, 2.0 },
    { "dv-pal.mov", 720, 576, 4, 3, 2.0 },
    { "hdv.ts", 1440, 1080, 16, 9, 2.0 },
    { "hdv.mkv", 1440, 1080, 16, 9, 2.0 },
    { "hdv.mov", 1440, 1080, 16, 9, 2.0 },
    { "analog-ffv1.mkv", 720, 576, 4, 3, 2.0 },
    { "analog-yuy2.avi", 720, 576, 4, 3, 1.0 },
};

static char g_dir[1024];

static const char *path_of(const char *name)
{
    static char p[1200];
    snprintf(p, sizeof(p), "%s/%s", g_dir, name);
    return p;
}

static marvin_player_status_t status_of(marvin_player_t *p)
{
    marvin_player_status_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    CHECK(marvin_player_get_status(p, &st) == MARVIN_OK);
    return st;
}

/* Waits for a picture to show (paused: a seek's) and returns its size; 0 if none came. */
static int shown_picture(marvin_player_t *p, uint64_t *seq, marvin_frame_t *out)
{
    for (int i = 0; i < 40; i++) {
        if (marvin_player_wait(p, *seq, 100) != 1)
            continue;
        memset(out, 0, sizeof(*out));
        out->size = sizeof(*out);
        if (marvin_player_lock_due(p, marvin_clock_now(), out) == MARVIN_OK) {
            *seq = out->seq;
            marvin_player_unlock(p);
            return 1;
        }
    }
    return 0;
}

/* Plays for `seconds` like a renderer and an audio output would: returns the pictures shown,
 * and the peak of the sound in *peak. */
static int play_for(marvin_player_t *p, double seconds, uint64_t *seq, int *peak)
{
    int16_t pcm[2 * 480];
    int shown = 0;
    double end = marvin_clock_now() + seconds;
    double next_audio = marvin_clock_now();
    *peak = 0;
    while (marvin_clock_now() < end) {
        marvin_frame_t f;
        memset(&f, 0, sizeof(f));
        f.size = sizeof(f);
        if (marvin_player_lock_due(p, marvin_clock_now(), &f) == MARVIN_OK) {
            CHECK(f.seq > *seq);
            CHECK(f.plane[0] && f.plane[1] && f.plane[2]);
            *seq = f.seq;
            shown++;
            marvin_player_unlock(p);
        }
        while (marvin_clock_now() >= next_audio) {  /* 10 ms per read, as an output would pull */
            CHECK(marvin_player_audio_read(p, pcm, 480, 0.02) == 480);
            for (int i = 0; i < 2 * 480; i++)
                if (abs(pcm[i]) > *peak)
                    *peak = abs(pcm[i]);
            next_audio += 0.01;
        }
        marvin_test_sleep_ms(4);
    }
    return shown;
}

static void test_file(const media_t *m)
{
    printf("-- %s\n", m->name);
    const char *path = path_of(m->name);

    marvin_media_info_t info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    CHECK(marvin_media_probe(path, &info) == MARVIN_OK);
    CHECK(info.playable);
    CHECK(info.has_video && info.has_audio);
    CHECK_EQ_I(info.width, m->width);
    CHECK_EQ_I(info.height, m->height);
    CHECK_EQ_I(info.dar_num, m->dar_num);
    CHECK_EQ_I(info.dar_den, m->dar_den);
    CHECK(fabs(info.duration - m->duration) < 0.25);

    /* thumbnail, fitted by the display aspect into 160 x 160 */
    static uint32_t argb[160 * 160];
    int tw = 0, th = 0;
    CHECK(marvin_media_thumbnail(path, 160, 160, argb, &tw, &th) == MARVIN_OK);
    CHECK_EQ_I(tw, 160);
    CHECK_EQ_I(th, m->dar_num == 16 ? 90 : 120);
    int colours = 0;
    for (int i = 1; i < tw * th; i++)
        if (argb[i] != argb[0])
            colours = 1;
    CHECK(colours);   /* testsrc2 is colourful */
    CHECK((argb[0] >> 24) == 0xff);

    marvin_player_t *p = NULL;
    CHECK(marvin_player_open(path, &p) == MARVIN_OK && p);

    /* paused at the start, the first picture shown */
    uint64_t seq = 0;
    marvin_frame_t f;
    CHECK(shown_picture(p, &seq, &f));
    CHECK_EQ_I(f.width, m->width);
    CHECK_EQ_I(f.height, m->height);
    CHECK_EQ_I(f.dar_num, m->dar_num);
    CHECK_EQ_I(f.dar_den, m->dar_den);
    marvin_player_status_t st = status_of(p);
    CHECK(!st.playing && !st.ended && !st.seeking);
    CHECK(st.position < 0.05);
    CHECK(fabs(st.duration - m->duration) < 0.25);
    /* paused, nothing more comes */
    CHECK(marvin_player_wait(p, seq, 100) == 0);
    double t;
    CHECK(marvin_player_next_time(p, &t) == 0);

    /* play 0.4 s: about 10 pictures at 25 fps (some slack for a slow machine), the sine heard */
    marvin_player_play(p);
    int peak = 0;
    int shown = play_for(p, 0.4, &seq, &peak);
    printf("   played 0.4 s: %d pictures, peak %d\n", shown, peak);
    CHECK(shown >= 5);
    CHECK(peak > 1500);   /* ffmpeg's sine is at 1/8 of full scale */
    st = status_of(p);
    CHECK(st.playing);
    CHECK(st.position > 0.15 && st.position < 0.8);

    /* pause holds the position */
    marvin_player_pause(p);
    double held = status_of(p).position;
    marvin_test_sleep_ms(100);
    CHECK(fabs(status_of(p).position - held) < 1e-6);
    CHECK(!status_of(p).playing);

    /* a seek while paused shows its picture */
    double target = m->duration / 2 + 0.1;
    marvin_player_seek(p, target);
    CHECK(shown_picture(p, &seq, &f));
    st = status_of(p);
    CHECK(!st.seeking && !st.playing);
    CHECK(fabs(st.position - target) < 0.05);

    /* to the end: playing stops, ended */
    marvin_player_seek(p, m->duration - 0.2);
    marvin_player_play(p);
    for (int i = 0; i < 300 && !status_of(p).ended; i++)
        play_for(p, 0.01, &seq, &peak);
    st = status_of(p);
    CHECK(st.ended && !st.playing);
    CHECK(fabs(st.position - st.duration) < 0.1);
    CHECK(marvin_player_next_time(p, &t) == 0);

    /* play again: from the beginning */
    marvin_player_play(p);
    shown = play_for(p, 0.25, &seq, &peak);
    st = status_of(p);
    CHECK(st.playing && !st.ended);
    CHECK(st.position < 0.5);
    CHECK(shown >= 2);

    /* seeks in quick succession (a slider): the last one wins */
    for (int i = 0; i < 10; i++)
        marvin_player_seek(p, 0.05 * i);
    marvin_player_pause(p);
    CHECK(shown_picture(p, &seq, &f));
    CHECK(fabs(status_of(p).position - 0.45) < 0.05);

    CHECK(status_of(p).error == MARVIN_OK);
    marvin_player_close(p);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    snprintf(g_dir, sizeof(g_dir), "%s", argv[1]);
    marvin_test_require_fixture(path_of("analog-yuy2.avi"));

    for (size_t i = 0; i < sizeof(MEDIA) / sizeof(MEDIA[0]); i++)
        test_file(&MEDIA[i]);

    /* a codec the core does not decode: the platform's player has to */
    marvin_media_info_t info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    CHECK(marvin_media_probe(path_of("mjpeg.avi"), &info) == MARVIN_OK);
    CHECK(!info.playable && info.has_video);
    CHECK(strcmp(info.video_codec, "mjpeg") == 0);
    marvin_player_t *p = (marvin_player_t *)1;
    CHECK(marvin_player_open(path_of("mjpeg.avi"), &p) == MARVIN_ERR_CODEC && p == NULL);
    uint32_t px[16];
    int w, h;
    CHECK(marvin_media_thumbnail(path_of("mjpeg.avi"), 4, 4, px, &w, &h) == MARVIN_ERR_CODEC);

    /* not there, not media */
    CHECK(marvin_media_probe(path_of("no-such-file.dv"), &info) == MARVIN_ERR_IO);
    CHECK(marvin_player_open(path_of("no-such-file.dv"), &p) == MARVIN_ERR_IO);
    CHECK(marvin_media_probe(path_of("fixtures.stamp"), &info) == MARVIN_ERR_IO);
    /* a wrong struct size */
    info.size = 8;
    CHECK(marvin_media_probe(path_of("dv-pal.dv"), &info) == MARVIN_ERR_ABI);
    CHECK(marvin_media_thumbnail(path_of("dv-pal.dv"), 0, 4, px, &w, &h) == MARVIN_ERR_ARG);

    char b[32];
    marvin_format_play_time(65.5, 120, b, sizeof(b));
    CHECK(strcmp(b, "1:05") == 0);
    marvin_format_play_time(65.5, 3700, b, sizeof(b));
    CHECK(strcmp(b, "0:01:05") == 0);

    marvin_player_close(NULL);
    printf("PASS\n");
    return 0;
}
