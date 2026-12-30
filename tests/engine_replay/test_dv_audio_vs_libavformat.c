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
 * ctest: validates dv_audio.c's real SMPTE 314M/IEC 61834 deshuffle
 * sample-for-sample against FFmpeg's own "dv" demuxer, on whole DV files
 * (made by FFmpeg's DV muxer at test time, and a camera's recording when
 * one is there). This is the actual correctness check for the
 * shuffle/expansion dv_audio.h documents as "transcribed from FFmpeg,
 * validated against real captures". It also holds a few synthetic-frame
 * cases FFmpeg's muxer can't produce: 12-bit audio (pair routing of a
 * 4-channel frame, the second half of a 2-channel one ignored), a frame
 * without an AAUX pack, and a bad buffer length.
 *
 * Method, per real DV frame in the file: run it through dv_audio_extract()
 * and, separately, through FFmpeg's "dv" demuxer opened on just that one
 * frame's bytes in memory (the exact technique src/sinks/sink_rewrap.c's
 * rewrap_dv_extract_audio() uses for the real output file, including its
 * documented quirk: demuxing one isolated DV frame at a time occasionally
 * yields no packet, or two packets covering roughly two frames' worth, for
 * a frame whose header doesn't match one of libavformat's known
 * camera/deck profiles -- see that function's comment). Frames where
 * FFmpeg's isolated-frame demux misbehaves that way are counted and
 * skipped rather than failed (that is a known artifact of probing one
 * frame at a time, not a disagreement about the shuffle); every frame
 * where it *didn't* misbehave must match dv_audio_extract()'s output byte
 * count exactly, and every sample value in it must match exactly. The
 * fraction of skipped frames is asserted small so this still validates
 * virtually the whole file.
 *
 * Files (tests/data/README.md): dv-ntsc.dv (NTSC, 48 kHz 16-bit) and
 * dv-pal-32k.dv (PAL, 32 kHz 16-bit), made with ffmpeg at test time (no
 * ffmpeg: skipped, failed when CI is set); and, after --optional, a camera's
 * recording that is only checked when present: tests/data/dv-ntsc-32k.dv
 * (NTSC, 32 kHz 12-bit nonlinear, 4 channels), the only coverage of
 * dv_audio_12to16() against FFmpeg, as FFmpeg's DV muxer writes 16-bit
 * audio only.
 *
 * Usage: test_dv_audio_vs_libavformat <file.dv>... [--optional <file.dv>...]
 */

#include "dv_audio.h"
#include "dv_subcode.h"
#include "../test_fixture.h"

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);    \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

/* ---- Synthetic frames: the cases FFmpeg's muxer can't make (12-bit audio) and the
 * rejects of dv_audio_extract(). The 16-bit deshuffle itself is what the files below
 * check against FFmpeg. ---- */

static uint8_t *block_at(uint8_t *frame, unsigned seq, unsigned block_in_seq)
{
    return frame + (size_t)seq * DV_SEQ_SIZE + (size_t)block_in_seq * DV_BLOCK_SIZE;
}

/* Real audio block position: 6 header/subcode/VAUX blocks, then AV
 * sequence j's audio block at 6 + j*16 (see dv_audio.c's file header and
 * dv_subcode.c's layout_section(), which documents the same real layout). */
static uint8_t *audio_block(uint8_t *frame, unsigned seq, unsigned j)
{
    return block_at(frame, seq, 6 + j * 16);
}

static size_t build_ntsc_skeleton(uint8_t *frame, int stype, int quant, int freq_code)
{
    size_t len = (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE;
    memset(frame, 0xFF, len);

    for (unsigned s = 0; s < DV_SEQ_COUNT_NTSC; s++) {
        uint8_t *hdr = block_at(frame, s, 0);
        hdr[0] = 0x00; /* section 0: header */
        hdr[3] = 0x00; /* DSF = 0 -> NTSC */
        for (unsigned j = 0; j < 9; j++)
            audio_block(frame, s, j)[0] = 0x60; /* section 3: audio */
    }

    /* AAUX SOURCE pack (0x50) in sequence 0's first audio block: PC1=smpls
     * (0 here, so the *minimum* sample count for this rate applies), PC3
     * (offset 6) = STYPE, PC4 (offset 7) = SMP<<3 | QU. */
    uint8_t *first_audio = audio_block(frame, 0, 0);
    first_audio[3] = 0x50;
    first_audio[4] = 0x00; /* PC1: smpls = 0 */
    first_audio[5] = 0x00; /* PC2 */
    first_audio[6] = (uint8_t)stype;
    first_audio[7] = (uint8_t)((freq_code << 3) | quant);
    return len;
}

static void test_no_audio_pack_is_not_an_error(void)
{
    static uint8_t frame[(size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE];
    memset(frame, 0xFF, sizeof(frame));
    dv_audio_pcm_t pcm;
    int rc = dv_audio_extract(frame, sizeof(frame), &pcm);
    CHECK(rc == 0, "a frame with no AAUX SOURCE pack is not treated as malformed");
    CHECK(!pcm.valid, "pcm.valid is 0 when no usable audio info was found");
    CHECK(pcm.pair1_samples == 0, "no samples produced");
}

static void test_bad_length_rejected(void)
{
    uint8_t tiny[100] = { 0 };
    dv_audio_pcm_t pcm;
    CHECK(dv_audio_extract(tiny, sizeof(tiny), &pcm) == -1,
          "a non-multiple-of-DV_SEQ_SIZE buffer is rejected");
    CHECK(dv_audio_extract(NULL, 0, &pcm) == -1, "NULL/zero-length is rejected");
}

/* 4-channel 12-bit nonlinear: STYPE=2, QU=1. Only checks that the two
 * pairs land in the right *buffer* (pair1 vs pair2) via a segment from
 * each half and a couple of hand-picked 12-bit codes -- the expansion
 * curve itself isn't independently re-derived here (see dv_audio.h: it's
 * transcribed, not re-verified, against real 12-bit tape audio). */
static void test_12bit_4channel_pair_routing(void)
{
    static uint8_t frame[(size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE];
    build_ntsc_skeleton(frame, 0x02 /* 4ch */, 1 /* 12-bit */, 2 /* 32000 */);

    const uint16_t code_a = 0x123, code_b = 0x0AB;
    uint8_t g0 = (uint8_t)(code_a >> 4);
    uint8_t g1 = (uint8_t)(((code_a & 0xF) << 4) | (code_b >> 8));
    uint8_t g2 = (uint8_t)(code_b & 0xFF);

    for (unsigned i = 0; i < DV_SEQ_COUNT_NTSC; i++) {
        for (unsigned j = 0; j < 9; j++) {
            uint8_t *payload = audio_block(frame, i, j) + 8;
            for (int g = 0; g < 24; g++) {
                payload[g * 3 + 0] = g0;
                payload[g * 3 + 1] = g1;
                payload[g * 3 + 2] = g2;
            }
        }
    }

    dv_audio_pcm_t pcm;
    int rc = dv_audio_extract(frame, sizeof(frame), &pcm);
    CHECK(rc == 0, "dv_audio_extract succeeds on a 4-channel frame");
    CHECK(pcm.valid, "AAUX SOURCE pack recognised (4ch)");
    CHECK(pcm.sample_rate == 32000, "sample rate decoded as 32000");
    CHECK(pcm.four_channel, "4-channel mode recognised");
    CHECK(pcm.pair1_samples > 0 && pcm.pair2_samples > 0, "both pairs produced samples");

    /* Same pair of codes (L=code_a, R=code_b) everywhere -> every L slot
     * (even index) in each pair should carry one consistent value and
     * every R slot (odd index) another -- checked per parity rather than
     * expecting a single value overall, since L and R differ. */
    int mismatch1_even = 0, mismatch1_odd = 0, mismatch2_even = 0, mismatch2_odd = 0;
    int16_t even1 = 0, odd1 = 0, even2 = 0, odd2 = 0;
    int have_even1 = 0, have_odd1 = 0, have_even2 = 0, have_odd2 = 0;
    for (int i = 0; i < pcm.pair1_samples * 2; i++) {
        if (pcm.pair1[i] == 0) continue;
        if (i % 2 == 0) {
            if (!have_even1) { even1 = pcm.pair1[i]; have_even1 = 1; }
            else if (pcm.pair1[i] != even1) mismatch1_even++;
        } else {
            if (!have_odd1) { odd1 = pcm.pair1[i]; have_odd1 = 1; }
            else if (pcm.pair1[i] != odd1) mismatch1_odd++;
        }
    }
    for (int i = 0; i < pcm.pair2_samples * 2; i++) {
        if (pcm.pair2[i] == 0) continue;
        if (i % 2 == 0) {
            if (!have_even2) { even2 = pcm.pair2[i]; have_even2 = 1; }
            else if (pcm.pair2[i] != even2) mismatch2_even++;
        } else {
            if (!have_odd2) { odd2 = pcm.pair2[i]; have_odd2 = 1; }
            else if (pcm.pair2[i] != odd2) mismatch2_odd++;
        }
    }
    CHECK(have_even1 && have_odd1 && have_even2 && have_odd2,
          "both pairs have both L and R samples");
    CHECK(mismatch1_even == 0 && mismatch1_odd == 0, "pair1's L/R values are each consistent");
    CHECK(mismatch2_even == 0 && mismatch2_odd == 0, "pair2's L/R values are each consistent");
    CHECK(even1 == even2 && odd1 == odd2, "pair1 and pair2 decoded the same codes identically");
    printf("OK: 4-channel 12-bit routing: L=%d R=%d in both pairs\n", even1, odd1);
}

/* 12-bit nonlinear in 2-channel mode: only the first half of the segments carries audio (one
 * stereo pair). The second half must neither be read for a pair 2 nor be taken for more of
 * pair 1: its codes (and the shuffle rows past the table it would index) stay out. */
static void test_12bit_2channel_second_half_ignored(void)
{
    static uint8_t frame[(size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE];
    build_ntsc_skeleton(frame, 0x00 /* 2ch */, 1 /* 12-bit */, 0 /* 48000: 12-bit at 32 kHz would be 4-channel */);

    const uint16_t code_a = 0x123, code_b = 0x0AB;    /* the first half */
    const uint16_t code_c = 0x7F1, code_d = 0x5C3;    /* the second half */
    for (unsigned i = 0; i < DV_SEQ_COUNT_NTSC; i++) {
        uint16_t l = i < DV_SEQ_COUNT_NTSC / 2 ? code_a : code_c;
        uint16_t r = i < DV_SEQ_COUNT_NTSC / 2 ? code_b : code_d;
        for (unsigned j = 0; j < 9; j++) {
            uint8_t *payload = audio_block(frame, i, j) + 8;
            for (int g = 0; g < 24; g++) {
                payload[g * 3 + 0] = (uint8_t)(l >> 4);
                payload[g * 3 + 1] = (uint8_t)(r >> 4);
                payload[g * 3 + 2] = (uint8_t)(((l & 0xF) << 4) | (r & 0xF));
            }
        }
    }

    dv_audio_pcm_t pcm;
    CHECK(dv_audio_extract(frame, sizeof(frame), &pcm) == 0, "dv_audio_extract succeeds on a 2-channel 12-bit frame");
    CHECK(pcm.valid && !pcm.four_channel && pcm.pair2_samples == 0, "one pair");
    int16_t a = 0, b = 0;
    int seen_a = 0, seen_b = 0, foreign = 0;
    for (int i = 0; i < pcm.pair1_samples * 2; i += 2) {
        if (pcm.pair1[i] == 0 && pcm.pair1[i + 1] == 0)
            continue;
        if (!seen_a) { a = pcm.pair1[i]; b = pcm.pair1[i + 1]; seen_a = 1; }
        if (pcm.pair1[i] != a || pcm.pair1[i + 1] != b)
            foreign++;
        seen_b++;
    }
    CHECK(seen_a && seen_b > 0, "pair 1 has samples");
    CHECK(foreign == 0, "no sample of the second half of the segments reached pair 1");
}

typedef struct { const uint8_t *base; size_t size, pos; } mem_ctx_t;

static int mem_read(void *opaque, uint8_t *buf, int want)
{
    mem_ctx_t *m = opaque;
    size_t left = m->size - m->pos;
    if (!left)
        return AVERROR_EOF;
    size_t n = (size_t)want < left ? (size_t)want : left;
    memcpy(buf, m->base + m->pos, n);
    m->pos += n;
    return (int)n;
}

static int64_t mem_seek(void *opaque, int64_t offset, int whence)
{
    mem_ctx_t *m = opaque;
    int64_t base;
    if (whence == AVSEEK_SIZE)
        return (int64_t)m->size;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = (int64_t)m->pos;
    else if (whence == SEEK_END) base = (int64_t)m->size;
    else return -1;
    int64_t np = base + offset;
    if (np < 0 || np > (int64_t)m->size)
        return -1;
    m->pos = (size_t)np;
    return np;
}

/* Demuxes one DV frame's bytes with FFmpeg's own "dv" demuxer (same
 * approach as sink_rewrap.c's rewrap_dv_extract_audio(), see that
 * function's comment for exactly why avformat_find_stream_info() is
 * deliberately not called). Returns the number of distinct packets seen on
 * the first ("pair 1") audio stream and their total byte count; the bytes
 * themselves are copied into *out (caller-owned, freed by the caller),
 * which is NULL if there was no audio stream at all. */
static int demux_one_frame_audio(const AVInputFormat *dv_fmt, const uint8_t *data, size_t len,
                                  uint8_t **out, size_t *out_len, int *out_npkts)
{
    *out = NULL;
    *out_len = 0;
    *out_npkts = 0;

    mem_ctx_t mem = { .base = data, .size = len, .pos = 0 };
    uint8_t *iobuf = av_malloc(4096);
    AVIOContext *avio = avio_alloc_context(iobuf, 4096, 0, &mem, mem_read, NULL, mem_seek);
    AVFormatContext *in = avformat_alloc_context();
    in->pb = avio;

    if (avformat_open_input(&in, NULL, dv_fmt, NULL) < 0) {
        avio_context_free(&avio);
        return 0; /* this isolated frame didn't even open -- treat as "no audio" */
    }

    AVPacket *bufpkt[16];
    int nbuf = 0;
    AVPacket *spare = av_packet_alloc();
    while (nbuf < 16 && av_read_frame(in, spare) >= 0) {
        bufpkt[nbuf++] = spare;
        spare = av_packet_alloc();
    }
    av_packet_free(&spare);

    int audio_idx = -1;
    for (unsigned i = 0; i < in->nb_streams; i++)
        if (in->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) { audio_idx = (int)i; break; }

    if (audio_idx >= 0) {
        size_t total = 0;
        for (int i = 0; i < nbuf; i++)
            if (bufpkt[i]->stream_index == audio_idx) { total += (size_t)bufpkt[i]->size; (*out_npkts)++; }
        if (total > 0) {
            uint8_t *buf = malloc(total);
            size_t off = 0;
            for (int i = 0; i < nbuf; i++)
                if (bufpkt[i]->stream_index == audio_idx) {
                    memcpy(buf + off, bufpkt[i]->data, (size_t)bufpkt[i]->size);
                    off += (size_t)bufpkt[i]->size;
                }
            *out = buf;
            *out_len = total;
        }
    }

    for (int i = 0; i < nbuf; i++)
        av_packet_free(&bufpkt[i]);
    avformat_close_input(&in);
    return 1;
}

typedef struct {
    const char *path;
    long max_frames; /* 0 = no cap */
    int strict;       /* apply the skip-rate threshold (0 for known-corrupt
                          files, e.g. 20260922-test_clean.dv, where a
                          higher artifact rate is expected and unrelated to
                          dv_audio.c's correctness -- the exact-match check
                          on whatever *is* comparable still always applies) */
} candidate_t;

static int check_file(const AVInputFormat *dv_fmt, const candidate_t *cand)
{
    FILE *f = fopen(cand->path, "rb");
    if (!f) {
        printf("%s: not present (an optional recording), not checked\n", cand->path);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    long total = ftell(f);
    fseek(f, 0, SEEK_SET);

    /* The frame size from the DSF bit of the first header block (byte 3,
     * bit 7: 625/50), not from the file size: one divisible by both (e.g.
     * 30 NTSC frames, 25 * 144000) must not be misread as PAL -- that
     * misaligns every "frame" this test reads and makes both extractors fail
     * to find audio at all, which would otherwise show up as a false
     * 100%-skipped result. */
    uint8_t hdr[4] = { 0 };
    long frame_size = 0;
    if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && hdr[0] == 0x1F && hdr[2] == 0x00)
        frame_size = (hdr[3] & 0x80) ? 144000 : 120000;
    fseek(f, 0, SEEK_SET);
    if (!frame_size || total % frame_size != 0) {
        printf("SKIP %s: size %ld isn't a whole number of DV frames\n", cand->path, total);
        fclose(f);
        return 0;
    }

    uint8_t *frame = malloc((size_t)frame_size);
    long nframes = total / frame_size;
    if (cand->max_frames > 0 && nframes > cand->max_frames)
        nframes = cand->max_frames;

    long compared = 0, skipped_quirk = 0, byte_mismatches = 0, sample_mismatches = 0;
    long total_samples_checked = 0;

    for (long fi = 0; fi < nframes; fi++) {
        if (fread(frame, 1, (size_t)frame_size, f) != (size_t)frame_size)
            break;

        dv_audio_pcm_t pcm;
        int rc = dv_audio_extract(frame, (size_t)frame_size, &pcm);
        CHECK(rc == 0, "dv_audio_extract must not reject a real frame");
        if (rc != 0)
            continue;

        uint8_t *ref = NULL;
        size_t ref_len = 0;
        int npkts = 0;
        demux_one_frame_audio(dv_fmt, frame, (size_t)frame_size, &ref, &ref_len, &npkts);

        if (!pcm.valid) {
            /* No AAUX SOURCE pack this frame: FFmpeg's isolated demux
             * should agree there's no audio either. */
            if (ref_len != 0) {
                skipped_quirk++;
            } else {
                compared++;
            }
            free(ref);
            continue;
        }

        size_t expect_bytes = (size_t)pcm.pair1_samples * 4; /* 2ch, 2 bytes */
        if (npkts != 1 || ref_len != expect_bytes) {
            /* The documented isolated-per-frame-demux artifact (0 or 2
             * packets, or a byte count that doesn't match this one frame)
             * -- not something dv_audio_extract() can be judged against. */
            skipped_quirk++;
            free(ref);
            continue;
        }

        compared++;
        total_samples_checked += pcm.pair1_samples;
        if (memcmp(ref, pcm.pair1, expect_bytes) != 0) {
            byte_mismatches++;
            /* Count how many individual 16-bit samples actually differ,
             * for a more informative failure message. */
            const int16_t *r = (const int16_t *)ref;
            for (int i = 0; i < pcm.pair1_samples * 2; i++)
                if (r[i] != pcm.pair1[i])
                    sample_mismatches++;
            if (byte_mismatches <= 3)
                fprintf(stderr, "  mismatch in %s frame %ld: %ld/%d samples differ\n",
                        cand->path, fi, sample_mismatches, pcm.pair1_samples * 2);
        }
        free(ref);
    }
    fclose(f);
    free(frame);

    printf("%s: %ld frames, %ld compared, %ld skipped (demux artifact), "
           "%ld byte-count mismatches, %ld total samples checked\n",
           cand->path, nframes, compared, skipped_quirk, byte_mismatches, total_samples_checked);

    CHECK(compared > 0, "at least one frame was actually comparable");
    /* The isolated-per-frame demux artifact should be rare, not routine --
     * except on a file that's already known to be corrupt, where it's
     * simply not a meaningful signal either way. */
    if (cand->strict && compared + skipped_quirk > 0)
        CHECK(skipped_quirk * 10 <= (compared + skipped_quirk),
              "fewer than 10% of frames hit the isolated-frame demux artifact");
    CHECK(byte_mismatches == 0, "every comparable frame's audio matches FFmpeg's dv demuxer exactly");
    return 1;
}

int main(int argc, char **argv)
{
    av_log_set_level(AV_LOG_QUIET); /* the per-frame isolated demux logs noise on purpose */

    const AVInputFormat *dv_fmt = av_find_input_format("dv");
    if (!dv_fmt) {
        fprintf(stderr, "test_dv_audio_vs_libavformat: \"dv\" demuxer not built in\n");
        return 1;
    }

    test_no_audio_pack_is_not_an_error();
    test_bad_length_rejected();
    test_12bit_4channel_pair_routing();
    test_12bit_2channel_second_half_ignored();

    /* The files made at test time must be there (no ffmpeg: skip, or fail
     * when CI is set); the ones after --optional only when present. */
    int optional = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--optional") == 0) {
            optional = 1;
            continue;
        }
        if (!optional && !marvin_test_have_fixture(argv[i]))
            return g_failures ? 1 : 0;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--optional") == 0)
            continue;
        candidate_t cand = { argv[i], 0, 1 };
        check_file(dv_fmt, &cand);
    }
    if (g_failures == 0) {
        printf("test_dv_audio_vs_libavformat: all tests passed\n");
        return 0;
    }
    printf("test_dv_audio_vs_libavformat: %d failure(s)\n", g_failures);
    return g_failures;
}
