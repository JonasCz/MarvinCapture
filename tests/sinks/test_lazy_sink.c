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
 * ctest: marvin_sink_lazy() -- a file sink that creates its file with the first
 * video unit: nothing is created (or touched) when no video arrives, whatever
 * the container, and the first unit makes a normal file.
 */

#include "test_util.h"
#include "../../src/sinks/marvin_sink.h"
#include "../../src/engine/dv_subcode.h"
#include "../../src/core/marvin_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

static int exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

static long size_of(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

#if !defined(_WIN32)
/* numbered output: "lazy_n-NNNN.dv" from 5 on (the engine builds these with marvin_naming_build) */
static int name_after(void *ctx, unsigned k, char *out, size_t cap)
{
    unsigned first = *(const unsigned *)ctx;
    snprintf(out, cap, "lazy_n-%04u.dv", first + k);
    return 0;
}

static int g_ctx_freed;
static void ctx_free(void *ctx)
{
    (void)ctx;
    g_ctx_freed++;
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    CHECK(f);
    fputs(text, f);
    fclose(f);
}
#endif

static marvin_sink_params_t params(marvin_kind_t kind, int w, int h, int fn, int fd, marvin_aspect_t aspect)
{
    marvin_sink_params_t p;
    memset(&p, 0, sizeof(p));
    p.kind = kind;
    p.width = w;
    p.height = h;
    p.fps_num = fn;
    p.fps_den = fd;
    p.interlaced = 1;
    p.top_field_first = 1;
    p.aspect = aspect;
    p.audio_rate = 48000;
    p.audio_channels = 2;
    p.colour_matrix = MARVIN_MATRIX_BT601;
    return p;
}

/* opens a lazy sink of `format`, closes it without a unit: no file at all */
static void empty_leaves_nothing(marvin_format_t format, marvin_kind_t kind, const char *path, const char *tmp_extra)
{
    marvin_sink_params_t p = kind == MARVIN_KIND_HDV ? params(kind, 1440, 1080, 25, 1, MARVIN_ASPECT_16_9)
                                               : params(kind, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
    remove(path);
    marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(format));
    CHECK(s);
    CHECK_EQ_I(s->open(s, path, &p), MARVIN_OK);
    CHECK(!exists(path));                       /* open() creates nothing */
    if (tmp_extra)
        CHECK(!exists(tmp_extra));
    marvin_sink_status_t st;
    s->get_status(s, &st);
    CHECK_EQ_I(st.units_written, 0);
    CHECK_EQ_I(s->close(s), MARVIN_OK);
    CHECK(!exists(path));
    if (tmp_extra)
        CHECK(!exists(tmp_extra));
}

/* A sink whose open() creates the file and then fails, as ffv1_open() / hwenc_open() do when the
 * header or the encoder fails after avio_open(). */
static marvin_status_t stub_open(marvin_sink_t *s, const char *path, const marvin_sink_params_t *params)
{
    (void)params;
    if (!s->priv)
        return MARVIN_ERR_IO;       /* refuses without touching the file */
    FILE *f = fopen(path, "wb");
    CHECK(f);
    fputs("partial", f);
    fclose(f);
    return MARVIN_ERR_CODEC;
}
static marvin_status_t stub_write(marvin_sink_t *s, const uint8_t *d, size_t n)
{
    (void)s; (void)d; (void)n;
    return MARVIN_OK;
}
static marvin_status_t stub_close(marvin_sink_t *s)
{
    free(s);
    return MARVIN_OK;
}
static marvin_sink_t *stub_sink(int creates)
{
    marvin_sink_t *s = calloc(1, sizeof(*s));
    CHECK(s);
    s->priv = creates ? (void *)s : NULL;
    s->open = stub_open;
    s->write_unit = stub_write;
    s->write_video = (marvin_status_t (*)(marvin_sink_t *, const uint8_t *, size_t))stub_write;
    s->close = stub_close;
    return s;
}

int main(void)
{
    const size_t frame = (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE;
    uint8_t *fr = calloc(1, frame);
    CHECK(fr);

    /* nothing arrives: no file, in every container */
    static const struct { marvin_format_t fmt; marvin_kind_t kind; const char *path, *tmp; } empty[] = {
        { MARVIN_FMT_DV_RAW, MARVIN_KIND_DV, "lazy_a.dv", NULL },
        { MARVIN_FMT_HDV_TS, MARVIN_KIND_HDV, "lazy_a.ts", NULL },
        { MARVIN_FMT_DV_AVI, MARVIN_KIND_DV, "lazy_a.avi", NULL },
        { MARVIN_FMT_DV_MOV, MARVIN_KIND_DV, "lazy_a.mov", NULL },
        { MARVIN_FMT_HDV_MKV, MARVIN_KIND_HDV, "lazy_a.mkv", "lazy_a.mkv.rawts.tmp" },
        { MARVIN_FMT_HDV_MOV, MARVIN_KIND_HDV, "lazy_a_h.mov", "lazy_a_h.mov.rawts.tmp" },
        { MARVIN_FMT_ANALOG_AVI, MARVIN_KIND_ANALOG, "lazy_a2.avi", NULL },
        { MARVIN_FMT_ANALOG_FFV1_MKV, MARVIN_KIND_ANALOG, "lazy_a2.mkv", NULL },
    };
    for (size_t i = 0; i < sizeof(empty) / sizeof(empty[0]); i++)
        empty_leaves_nothing(empty[i].fmt, empty[i].kind, empty[i].path, empty[i].tmp);
    printf("OK: no unit, no file (raw, rewrap, analog)\n");

    /* a unit the sink drops as damaged is not video: no count, and a file with only those is removed */
    {
        marvin_sink_params_t p = params(MARVIN_KIND_DV, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(MARVIN_FMT_DV_RAW));
        CHECK(s && s->open(s, "lazy_dmg.dv", &p) == MARVIN_OK);
        CHECK_EQ_I(s->write_unit(s, fr, 1000), MARVIN_OK);
        marvin_sink_status_t st;
        s->get_status(s, &st);
        CHECK_EQ_I(st.units_written, 0);
        CHECK_EQ_I(s->close(s), MARVIN_OK);
        CHECK(!exists("lazy_dmg.dv"));

        s = marvin_sink_lazy(marvin_sink_create(MARVIN_FMT_DV_RAW));
        CHECK(s && s->open(s, "lazy_dmg.dv", &p) == MARVIN_OK);
        CHECK_EQ_I(s->write_unit(s, fr, 1000), MARVIN_OK);
        CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_OK);
        s->get_status(s, &st);
        CHECK_EQ_I(st.units_written, 1);
        CHECK_EQ_I(s->close(s), MARVIN_OK);
        CHECK_EQ_I(size_of("lazy_dmg.dv"), (long)frame);
        remove("lazy_dmg.dv");
    }
    printf("OK: damaged units are not counted as written\n");

    /* an open that fails after creating the file leaves nothing; one that fails before keeps the old file */
    {
        marvin_sink_params_t p = params(MARVIN_KIND_DV, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_sink_t *s = marvin_sink_lazy(stub_sink(1));
        CHECK(s && s->open(s, "lazy_fail.dv", &p) == MARVIN_OK);
        CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_ERR_CODEC);
        CHECK(exists("lazy_fail.dv"));
        CHECK_EQ_I(s->close(s), MARVIN_ERR_CODEC);
        CHECK(!exists("lazy_fail.dv"));

        FILE *of = fopen("lazy_old.dv", "wb");
        CHECK(of);
        fputs("old take", of);
        fclose(of);
        s = marvin_sink_lazy(stub_sink(0));
        CHECK(s && s->open(s, "lazy_old.dv", &p) == MARVIN_OK);
        CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_ERR_IO);
        CHECK_EQ_I(s->close(s), MARVIN_ERR_IO);
        CHECK_EQ_I(size_of("lazy_old.dv"), 8);
        remove("lazy_old.dv");
    }
    printf("OK: a failed open leaves no file of its own\n");

#if !defined(_WIN32)
    /* the file cannot be created (the name is a directory): close() must not write a header into a
     * muxer without a file */
    {
        marvin_sink_params_t p = params(MARVIN_KIND_DV, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_format_t fmts[] = { MARVIN_FMT_DV_AVI, MARVIN_FMT_DV_MOV };
        for (int i = 0; i < 2; i++) {
            const char *dir = i ? "lazy_isdir.mov" : "lazy_isdir.avi";
            CHECK(mkdir(dir, 0777) == 0);
            marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(fmts[i]));
            CHECK(s && s->open(s, dir, &p) == MARVIN_OK);
            CHECK(s->write_unit(s, fr, frame) != MARVIN_OK);
            CHECK(s->close(s) != MARVIN_OK);
            rmdir(dir);
        }
    }
    printf("OK: a file that cannot be created does not crash close\n");
#endif

    /* an existing file is not truncated before there is something to replace it with */
    {
        FILE *f = fopen("lazy_keep.dv", "wb");
        CHECK(f);
        fwrite("old take", 1, 8, f);
        fclose(f);
        marvin_sink_params_t p = params(MARVIN_KIND_DV, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(MARVIN_FMT_DV_RAW));
        CHECK(s && s->open(s, "lazy_keep.dv", &p) == MARVIN_OK);
        CHECK_EQ_I(size_of("lazy_keep.dv"), 8);
        CHECK_EQ_I(s->close(s), MARVIN_OK);
        CHECK_EQ_I(size_of("lazy_keep.dv"), 8);
        remove("lazy_keep.dv");
    }
    printf("OK: an existing file is untouched without video\n");

    /* the first unit creates the file; units are counted */
    {
        marvin_sink_params_t p = params(MARVIN_KIND_DV, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(MARVIN_FMT_DV_RAW));
        CHECK(s && s->open(s, "lazy_b.dv", &p) == MARVIN_OK);
        CHECK(!exists("lazy_b.dv"));
        CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_OK);
        CHECK(exists("lazy_b.dv"));
        CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_OK);
        marvin_sink_status_t st;
        s->get_status(s, &st);
        CHECK_EQ_I(st.units_written, 2);
        CHECK_EQ_I(s->close(s), MARVIN_OK);
        CHECK_EQ_I(size_of("lazy_b.dv"), 2 * (long)frame);
        remove("lazy_b.dv");
    }

    /* analog: audio before the first frame is dropped and does not create the file */
    {
        marvin_sink_params_t p = params(MARVIN_KIND_ANALOG, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(MARVIN_FMT_ANALOG_AVI));
        int16_t pcm[2 * 100] = { 0 };
        CHECK(s && s->open(s, "lazy_c.avi", &p) == MARVIN_OK);
        CHECK_EQ_I(s->write_audio(s, pcm, 100), MARVIN_OK);
        CHECK(!exists("lazy_c.avi"));
        uint8_t *yuyv = calloc(1, 720 * 576 * 2);
        CHECK(yuyv);
        CHECK_EQ_I(s->write_video(s, yuyv, 720 * 576 * 2), MARVIN_OK);
        CHECK(exists("lazy_c.avi"));
        CHECK_EQ_I(s->write_audio(s, pcm, 100), MARVIN_OK);
        marvin_sink_status_t st;
        s->get_status(s, &st);
        CHECK_EQ_I(st.units_written, 1);
        CHECK_EQ_I(s->close(s), MARVIN_OK);
        CHECK(size_of("lazy_c.avi") > 720 * 576 * 2);
        remove("lazy_c.avi");
        free(yuyv);
    }

    /* a directory that is not there is reported by open(), as before */
    {
        marvin_sink_params_t p = params(MARVIN_KIND_DV, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(MARVIN_FMT_DV_RAW));
        CHECK(s);
        CHECK_EQ_I(s->open(s, "no_such_dir_lazy/x.dv", &p), MARVIN_ERR_IO);
        s->close(s);
    }
    printf("OK: first unit creates the file; audio first is dropped; missing directory\n");

#if !defined(_WIN32)
    /* numbered output: a name that cannot be created (here: taken by an existing file; on
     * Android a file of an earlier installation the app cannot see) moves the file on to the
     * next free number, without touching the taken ones */
    {
        static unsigned first = 5;
        write_file("lazy_n-0005.dv", "taken");
        write_file("lazy_n-0006.dv", "taken too");
        remove("lazy_n-0007.dv");
        marvin_sink_params_t p = params(MARVIN_KIND_DV, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(MARVIN_FMT_DV_RAW));
        CHECK(s);
        g_ctx_freed = 0;
        marvin_sink_lazy_set_renumber(s, name_after, &first, ctx_free);
        CHECK_EQ_I(s->open(s, "lazy_n-0005.dv", &p), MARVIN_OK);
        char used[256] = "";
        CHECK_EQ_I(marvin_sink_lazy_renumbered(s, used, sizeof(used)), 0);  /* not yet created */
        CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_OK);
        CHECK_EQ_I(marvin_sink_lazy_renumbered(s, used, sizeof(used)), 2);
        CHECK(strcmp(used, "lazy_n-0007.dv") == 0);
        CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_OK);
        CHECK_EQ_I(s->close(s), MARVIN_OK);
        CHECK_EQ_I(g_ctx_freed, 1);
        CHECK_EQ_I(size_of("lazy_n-0005.dv"), 5);
        CHECK_EQ_I(size_of("lazy_n-0006.dv"), 9);
        CHECK_EQ_I(size_of("lazy_n-0007.dv"), 2 * (long)frame);
        remove("lazy_n-0005.dv");
        remove("lazy_n-0006.dv");
        remove("lazy_n-0007.dv");
    }
    /* a free name: kept, and the probe leaves nothing behind before the first unit */
    {
        static unsigned first = 10;
        remove("lazy_n-0010.dv");
        remove("lazy_n-0011.dv");
        marvin_sink_params_t p = params(MARVIN_KIND_DV, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
        marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(MARVIN_FMT_DV_RAW));
        CHECK(s);
        marvin_sink_lazy_set_renumber(s, name_after, &first, NULL);
        CHECK_EQ_I(s->open(s, "lazy_n-0010.dv", &p), MARVIN_OK);
        CHECK(!exists("lazy_n-0010.dv"));
        CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_OK);
        CHECK_EQ_I(marvin_sink_lazy_renumbered(s, NULL, 0), 0);
        CHECK_EQ_I(s->close(s), MARVIN_OK);
        CHECK_EQ_I(size_of("lazy_n-0010.dv"), (long)frame);
        CHECK(!exists("lazy_n-0011.dv"));
        remove("lazy_n-0010.dv");
    }
    /* not a lazy sink: the context is freed at once, nothing else happens */
    {
        marvin_sink_t *s = marvin_sink_create(MARVIN_FMT_DV_RAW);
        CHECK(s);
        g_ctx_freed = 0;
        marvin_sink_lazy_set_renumber(s, name_after, NULL, ctx_free);
        CHECK_EQ_I(g_ctx_freed, 1);
        CHECK_EQ_I(marvin_sink_lazy_renumbered(s, NULL, 0), 0);
        s->close(s);
    }
    printf("OK: numbered output skips taken names\n");
#endif

    /* a non-ASCII folder whose path is longer than Windows' MAX_PATH: raw DV (stdio), analog
     * AVI (avi_writer) and FFV1 MKV (FFmpeg's avio) all create, write and finish their file */
    {
        char dir[900] = "lazy_\xc3\xa9t\xc3\xa9";
        marvin_fs_mkdir(dir, 0755);
        for (int level = 0; level < 3; level++) {
            size_t n = strlen(dir);
            n += (size_t)snprintf(dir + n, sizeof(dir) - n, "/Caf\xc3\xa9-\xe2\x82\xac-%d-", level);
            for (int i = 0; i < 80; i++)
                dir[n++] = 'z';
            dir[n] = 0;
            marvin_fs_mkdir(dir, 0755);
        }
        CHECK(strlen(dir) > 260 && marvin_fs_is_dir(dir));
        char path[1000];
        uint8_t *yuyv = calloc(1, 720 * 576 * 2);
        CHECK(yuyv);
        struct { marvin_format_t fmt; marvin_kind_t kind; const char *name; } cases[] = {
            { MARVIN_FMT_DV_RAW, MARVIN_KIND_DV, "\xc3\x89t\xc3\xa9 1.dv" },
            { MARVIN_FMT_ANALOG_AVI, MARVIN_KIND_ANALOG, "\xc3\x89t\xc3\xa9 2.avi" },
            { MARVIN_FMT_ANALOG_FFV1_MKV, MARVIN_KIND_ANALOG, "\xc3\x89t\xc3\xa9 3.mkv" },
        };
        for (int i = 0; i < 3; i++) {
            snprintf(path, sizeof(path), "%s/%s", dir, cases[i].name);
            marvin_fs_remove(path);
            marvin_sink_params_t p = params(cases[i].kind, 720, 576, 25, 1, MARVIN_ASPECT_4_3);
            marvin_sink_t *s = marvin_sink_lazy(marvin_sink_create(cases[i].fmt));
            CHECK(s && s->open(s, path, &p) == MARVIN_OK);
            if (cases[i].kind == MARVIN_KIND_DV) {
                CHECK_EQ_I(s->write_unit(s, fr, frame), MARVIN_OK);
            } else {
                for (int k = 0; k < 3; k++)
                    CHECK_EQ_I(s->write_video(s, yuyv, 720 * 576 * 2), MARVIN_OK);
            }
            CHECK_EQ_I(s->close(s), MARVIN_OK);
            CHECK(marvin_fs_size(path) > 0);
            CHECK_EQ_I(marvin_fs_remove(path), 0);
        }
        free(yuyv);
    }
    printf("OK: long non-ASCII output folder\n");
    free(fr);
    return 0;
}
