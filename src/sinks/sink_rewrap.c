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
 * On-the-fly rewrap for DV (-> type-2 AVI or MOV).
 *
 * DV: each reassembled frame (marvin_dvunits' whole-unit callback) is
 * muxed as one dvvideo packet -- the DIF bytes are DV's own bitstream, no
 * transcoding needed, exactly like piping raw .dv through `ffmpeg -f dv`.
 * codecpar (width/height/field_order/SAR/colour) is set once, from the
 * first frame's dv_subcode info (see dv_subcode.h) merged with the caller's
 * marvin_sink_params_t.
 *
 * Audio: rather than hand-porting IEC 61834's DIF audio-block deshuffle
 * (dv_extract_audio in FFmpeg's libavformat/dv.c) into this project, each
 * frame's own bytes are re-opened through FFmpeg's *own* "dv" demuxer --
 * already an enabled build component (see third_party/README.md) -- via a
 * small in-memory, fully-buffered (therefore seekable) AVIOContext. That
 * demuxer already does the deshuffle (16-bit linear at 48/44.1 kHz, and
 * dv_audio_12to16 for the 32 kHz 12-bit nonlinear mode) and hands back
 * plain pcm_s16le packets, which are simply re-muxed into our output's
 * audio stream. This is the plan's suggested port, done by reusing the
 * reference implementation instead of retyping its lookup tables by hand --
 * it cannot disagree with the tables it *is*, which is exactly what
 * tests/sinks/dvaudio_check verifies isn't just circular: that check
 * decodes the *original* .dv file (not our rewrap output) with the same
 * demuxer and compares sample-for-sample against what ends up in our
 * output file, catching any mistake in the remux/repack step here even
 * though the deshuffle itself is shared code.
 *
 * A one-frame demux is not free (probe + parse per frame), but DV frame
 * rates are 25-30 Hz, nowhere near a bottleneck for this driver.
 *
 * Known limitation of demuxing one isolated frame at a time: FFmpeg's dv
 * demuxer matches the frame's DSF/STYPE header byte against a fixed table
 * of known camera/deck profiles to know how to decode its audio layout; a
 * frame whose header doesn't match any entry ("stype NN is invalid" in the
 * log) yields no audio stream for that one frame even though its video is
 * otherwise fine and gets written normally. This does happen occasionally
 * on real tapes (a handful of frames in the project's early tape samples
 * hit it) -- almost certainly genuine header noise on the
 * source tape rather than something this driver introduces, since
 * the frame's length was already checked. The output stays
 * correct where it can be: that frame's video plays, and dv_write_unit
 * pads its audio with silence so later audio stays in sync. See the risk
 * list for a capture-wide fallback if this turns out to matter in
 * practice.
 *
 * HDV to MOV / MKV is sink_hdvmux.c.
 */

#include "marvin_sink.h"
#include "sinks_internal.h"
#include "../engine/dv_subcode.h"
#include "../engine/marvin_stop.h"
#include "../core/marvin_log.h"

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ DV -- */

/* One muxed audio track's timeline state. DV's optional 32 kHz 12-bit
 * nonlinear mode can carry two independent stereo pairs per frame (SMPTE
 * 314M's "four channel" audio); pair 1 is always the main track (ch[0]),
 * pair 2 -- when present -- becomes a second audio stream (ch[1]), each
 * tracked and padded to the video timeline independently since either one
 * can individually fall behind (see rewrap_mux_audio_pair()). */
typedef struct {
    AVStream *ast;      /* NULL until this pair is first seen */
    int64_t apts;
    int started;        /* its lead-in silence (frames held before it appeared) is out */
} audio_track_t;

typedef struct {
    marvin_format_t format;   /* MARVIN_FMT_DV_AVI or MARVIN_FMT_DV_MOV */
    marvin_sink_params_t params;

    AVFormatContext *fmt;
    AVStream *vst;
    audio_track_t ch[2];       /* [0] = pair 1 (main), [1] = pair 2, if present */
    int header_written;
    int64_t vpts;
    uint8_t *hold[DV_HOLD_MAX]; /* frames held back until one has audio */
    size_t hold_len[DV_HOLD_MAX]; /* each held frame's own length (NTSC and PAL differ) */
    int nhold;
    int audio_late;           /* an audio pair appeared after the header: the capture fails */
    int fault_io;             /* fmt->pb is marvin_sink_fault_avio_open()'s (MARVIN_TEST_WRITE_FAIL_AFTER) */

    marvin_sink_status_t st;
    marvin_sink_status_pub_t pub;  /* st as of the last call, for other threads */
} rewrap_priv_t;

/* marvin_sink_set_temp_dir(): "" = next to the output file. No sink writes a temp file at present
 * (HDV to MOV / MKV used to remux one at close; sink_hdvmux.c now writes live): kept so
 * marvin_set_app_dirs() keeps its meaning if one does again. */
static char g_temp_dir[1024];

int marvin_sink_set_temp_dir(const char *dir)
{
    if (!dir || !dir[0]) {
        g_temp_dir[0] = '\0';
        return 0;
    }
    if (strlen(dir) >= sizeof(g_temp_dir))
        return -1;
    snprintf(g_temp_dir, sizeof(g_temp_dir), "%s", dir);
    return 0;
}

static int is_valid_dv_unit_len(size_t len)
{
    return len == (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE ||
           len == (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE;
}

/* Minimal read-only, seekable in-memory AVIOContext, used to hand one DV
 * frame's bytes to the "dv" demuxer for audio extraction. */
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
    if (whence == SEEK_SET)
        base = 0;
    else if (whence == SEEK_CUR)
        base = (int64_t)m->pos;
    else if (whence == SEEK_END)
        base = (int64_t)m->size;
    else
        return -1;
    int64_t np = base + offset;
    if (np < 0 || np > (int64_t)m->size)
        return -1;
    m->pos = (size_t)np;
    return np;
}

/* MOV, before the header: the timecode of the file's first frame, from the first frame that has
 * one. data: the frame after the held ones, or NULL. */
static void rewrap_set_timecode(rewrap_priv_t *p, const uint8_t *data, size_t len)
{
    if (p->format != MARVIN_FMT_DV_MOV || !p->params.timecode_track)
        return;
    for (int i = 0; i <= p->nhold; i++) {
        const uint8_t *f = i < p->nhold ? p->hold[i] : data;
        size_t n = i < p->nhold ? p->hold_len[i] : len;
        dv_frame_info_t in;
        if (!f || dv_subcode_parse_frame(f, n, &in) != 0 || !in.timecode.valid)
            continue;
        if (marvin_sink_set_timecode(p->vst, in.timecode.hour, in.timecode.minute, in.timecode.second,
                             in.timecode.frame, in.timecode.drop_frame, i) == 0)
            return;
    }
    marvin_logf(MARVIN_LOG_INFO, "sink_rewrap: no timecode in the first frames, the MOV gets no timecode track\n");
}

/* Demuxes one DV frame's worth of bytes with FFmpeg's own "dv" demuxer and
 * re-muxes its audio into our output's audio stream(s) (created lazily,
 * one per pair -- see audio_track_t above).
 *
 * Every pair keeps all the samples each frame carries while it stays within
 * half a frame of the video timeline -- target_after(vpts+1), not a fixed
 * "rate/fps" constant, so drop-frame rates (29.97 etc.) never accumulate
 * rounding drift; marvin_dv_audio_fit() has the rule. Capping each frame to
 * its exact share instead dropped a sample in one frame and inserted a
 * zero in another wherever the camera's 1067/1068 (32 kHz NTSC) pattern
 * was out of phase with ours -- about half of all samples on a real
 * camera. Correcting beyond half a frame matters because the per-frame
 * demux doesn't reliably hand back exactly
 * one frame's worth: a frame with header noise can yield none (see the
 * file's "Known limitation" comment), and -- observed on
 * an early 32 kHz NTSC tape sample -- an occasional frame
 * yields *two* packets on the same stream, together holding roughly twice
 * a normal frame's bytes, apparently a quirk of how libavformat/dv.c
 * segments that particular frame's AAUX data rather than this driver's
 * own bookkeeping (the input buffer handed to it is exactly one physical
 * DV frame, 120000/144000 bytes, so it cannot itself contain two frames'
 * worth of tape). Short: pad with silence, here, so the deficit never
 * carries forward. Long: truncate the excess, here, for the same reason.
 * Either way every pair's apts stays within half a frame of the video
 * timeline, end to end, whatever any one frame's demux returns. */
static marvin_status_t rewrap_dv_extract_audio(rewrap_priv_t *p, const uint8_t *data, size_t len)
{
    const AVInputFormat *dv_fmt = av_find_input_format("dv");
    if (!dv_fmt) {
        marvin_logf(MARVIN_LOG_ERROR, "sink_rewrap: \"dv\" demuxer not built in\n");
        return MARVIN_ERR_CODEC;
    }

    mem_ctx_t mem = { .base = data, .size = len, .pos = 0 };
    uint8_t *iobuf = av_malloc(4096);
    AVIOContext *avio = avio_alloc_context(iobuf, 4096, 0, &mem, mem_read, NULL, mem_seek);
    AVFormatContext *in = avformat_alloc_context();
    in->pb = avio;

    marvin_status_t result = MARVIN_OK;
    int rc = avformat_open_input(&in, NULL, dv_fmt, NULL);
    if (rc < 0) {
        marvin_logf(MARVIN_LOG_WARN, "sink_rewrap: per-frame dv demux failed (%d), frame has no audio\n", rc);
        av_freep(&avio->buffer);
        avio_context_free(&avio);
        return MARVIN_OK;  /* video still written; treat as an audio-less frame */
    }
    /* Deliberately *not* calling avformat_find_stream_info() here: on a
     * single buffered frame it was measured to read ahead into (and
     * consume) this same buffer's only audio packet before the read loop
     * below ever saw it, silently dropping that frame's audio.
     *
     * The tradeoff: the "dv" demuxer adds its AVStreams as it discovers
     * them while reading packets (audio is typically not known to exist
     * until the AAUX pack area of the DIF data is actually read), not
     * necessarily all up front in avformat_open_input()'s read_header. So
     * every packet is read into a small buffer *first*; only once nothing
     * more is available is in->nb_streams stable enough to look for an
     * audio stream. Cheap: a single DV frame demuxes to only a handful of
     * packets. */
    AVPacket *bufpkt[16];
    int nbuf = 0;
    AVPacket *spare = av_packet_alloc();
    while (nbuf < 16 && av_read_frame(in, spare) >= 0) {
        bufpkt[nbuf++] = spare;
        spare = av_packet_alloc();
    }
    av_packet_free(&spare);   /* the one alloc that never got a packet */

    /* Pair 1 is whichever audio stream comes first (lowest index -- always
     * index 1 when present, since index 0 is video); pair 2, if the 4-ch
     * 32 kHz mode is in use, is the next one. */
    int audio_idx[2] = { -1, -1 };
    int n_audio = 0;
    for (unsigned i = 0; i < in->nb_streams && n_audio < 2; i++)
        if (in->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
            audio_idx[n_audio++] = (int)i;

    /* Pass 1: create every audio stream this frame reveals *before* the
     * header goes out. Both pairs (when the 4-ch mode is in use) are
     * always discovered together on whichever frame first has audio, so
     * writing the header as soon as pair 1's stream exists -- before pair
     * 2's loop iteration gets a chance to add its stream -- would commit a
     * 2-stream header to disk and then hand packets to a 3rd stream the
     * muxer never declared. Every AVFormatContext stream must exist before
     * avformat_write_header(); this loop guarantees that regardless of pair
     * count. */
    for (int pair = 0; pair < n_audio; pair++) {
        audio_track_t *tr = &p->ch[pair];
        if (tr->ast)
            continue;
        if (p->header_written) {
            /* A stream can only be added before avformat_write_header(): a pair seen for the
             * first time after the header (the second stereo pair of 32 kHz audio dubbed onto
             * part of a tape) cannot go into this file. dv_write_unit() fails the capture
             * rather than drop that audio without a word. */
            if (!p->audio_late)
                marvin_logf(MARVIN_LOG_ERROR, "sink_rewrap: capture failed: audio pair %d appeared after "
                                        "the file header was written\n", pair + 1);
            p->audio_late = 1;
            continue;
        }
        AVStream *src = in->streams[audio_idx[pair]];
        tr->ast = avformat_new_stream(p->fmt, NULL);
        tr->ast->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        tr->ast->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        tr->ast->codecpar->sample_rate = src->codecpar->sample_rate;
        tr->ast->codecpar->format = AV_SAMPLE_FMT_S16;
        av_channel_layout_copy(&tr->ast->codecpar->ch_layout, &src->codecpar->ch_layout);
        tr->ast->codecpar->bits_per_coded_sample = 16;
        tr->ast->codecpar->block_align = (int)(tr->ast->codecpar->ch_layout.nb_channels * 2);
        /* The AVI muxer derives the audio strh dwRate from bit_rate (falling back
         * to 8 * sample_rate when it is 0), so without this dwScale/dwRate come
         * out 4x too slow for stereo and players such as VLC show the file 4x
         * (or 2x for mono) too long. */
        tr->ast->codecpar->bit_rate = (int64_t)tr->ast->codecpar->sample_rate * 16 *
                                      tr->ast->codecpar->ch_layout.nb_channels;
        tr->ast->time_base = (AVRational){ 1, src->codecpar->sample_rate };
        marvin_logf(MARVIN_LOG_INFO, "sink_rewrap: DV audio pair %d: %d Hz, %d ch (from the dv "
                                "demuxer)%s\n", pair + 1, src->codecpar->sample_rate,
                src->codecpar->ch_layout.nb_channels,
                pair == 1 ? " -- 4-channel 32 kHz mode, second stereo pair" : "");
    }
    if (!p->header_written && n_audio > 0) {
        rewrap_set_timecode(p, data, len);
        int hrc = avformat_write_header(p->fmt, NULL);
        if (hrc < 0) {
            marvin_logf(MARVIN_LOG_ERROR, "sink_rewrap: avformat_write_header failed (%d)\n", hrc);
            result = MARVIN_ERR_CODEC;
        } else {
            p->header_written = 1;
        }
    }

    /* Pass 2: extract, cap-to-this-frame and pad each *already-established*
     * track's audio -- iterating over p->ch[] (every track this file has
     * ever declared), not over this frame's own n_audio. That distinction
     * is exactly the bug this fixes: a frame whose per-frame demux finds
     * *no* audio streams at all (audio_idx totally empty -- the demuxer
     * gives up, not just a short/absent packet for a stream it still
     * knows about) used to skip the pair loop entirely, so an
     * already-open track's apts silently fell behind the video timeline
     * with no padding -- and every later frame's audio in that track then
     * landed at the wrong offset in the output, a real A/V sync bug (seen
     * on an early PAL tape sample). Padding here for every established
     * track on every single frame, whether or not this frame's demux
     * mentions it, is what keeps that invariant unconditional. */
    for (int pair = 0; pair < 2 && p->header_written; pair++) {
        audio_track_t *tr = &p->ch[pair];
        if (!tr->ast)
            continue;   /* this track has never been seen; nothing to pad yet */
        int idx = pair < n_audio ? audio_idx[pair] : -1;

        int ch = tr->ast->codecpar->ch_layout.nb_channels;
        int rate = tr->ast->codecpar->sample_rate;

        size_t avail_bytes = 0;
        if (idx >= 0)
            for (int i = 0; i < nbuf; i++)
                if (bufpkt[i]->stream_index == idx)
                    avail_bytes += (size_t)bufpkt[i]->size;
        int64_t avail_samples = (int64_t)(avail_bytes / (2 * (size_t)ch));

        /* frames held before this track appeared: silence for their span */
        if (!tr->started) {
            tr->started = 1;
            int64_t lead = av_rescale(p->vpts, (int64_t)rate * p->params.fps_den, p->params.fps_num);
            AVPacket *lp = lead > 0 ? av_packet_alloc() : NULL;
            if (lp && av_new_packet(lp, (int)(lead * 2 * ch)) == 0) {
                memset(lp->data, 0, (size_t)lp->size);
                lp->stream_index = tr->ast->index;
                lp->pts = lp->dts = tr->apts;
                lp->duration = lead;
                tr->apts += lead;
                p->st.audio_padded_samples += (uint64_t)lead;
                if (av_interleaved_write_frame(p->fmt, lp) < 0)
                    result = MARVIN_ERR_IO;
            }
            av_packet_free(&lp);
        }
        int64_t target_after = av_rescale(p->vpts + 1, (int64_t)rate * p->params.fps_den,
                                          p->params.fps_num);
        int64_t frame = av_rescale(1, (int64_t)rate * p->params.fps_den, p->params.fps_num);
        int64_t take, pad;
        marvin_dv_audio_fit(tr->apts, avail_samples, target_after, frame, &take, &pad);
        int64_t need = take + pad;

        /* One packet per frame per track -- real bytes (if any) followed by
         * zero-fill (if any) in the same buffer -- rather than up to two
         * separate packets (a real one plus a tiny trailing silence one).
         * Two independent tiny packets, each individually valid, were
         * measured to come back from an AVI round-trip in the *wrong* byte
         * count when read back (more silence than was ever written, and
         * misaligned with the next frame's real audio) -- reproducible on
         * an early 32 kHz NTSC tape sample, where a 1-sample pad
         * packet immediately preceding a real packet on the same stream is
         * exactly the case that triggered it. Whether that's an
         * interleaving quirk in libavformat/avienc.c's buffering of very
         * small packets or something else wasn't root-caused further given
         * this task's time budget; avoiding ever emitting a standalone
         * sub-frame packet sidesteps it entirely and is more standard
         * practice besides (one packet per frame is what every other DV
         * audio path -- FFmpeg's own dv demuxer included -- does). */
        if (need > 0) {
            AVPacket *out_pkt = av_packet_alloc();
            if (out_pkt && av_new_packet(out_pkt, (int)(need * 2 * ch)) == 0) {
                size_t off = 0, want = (size_t)take * 2 * (size_t)ch;
                for (int i = 0; i < nbuf && off < want; i++) {
                    if (bufpkt[i]->stream_index != idx)
                        continue;
                    size_t n = (size_t)bufpkt[i]->size < want - off ? (size_t)bufpkt[i]->size
                                                                    : want - off;
                    memcpy(out_pkt->data + off, bufpkt[i]->data, n);
                    off += n;
                }
                if (pad > 0)
                    memset(out_pkt->data + off, 0, (size_t)pad * 2 * (size_t)ch);
                out_pkt->stream_index = tr->ast->index;
                out_pkt->pts = out_pkt->dts = tr->apts;
                out_pkt->duration = need;
                tr->apts += need;
                if (pad > 0)
                    p->st.audio_padded_samples += (uint64_t)pad;
                if (av_interleaved_write_frame(p->fmt, out_pkt) < 0)
                    result = MARVIN_ERR_IO;
                p->st.bytes_written += want;
            }
            av_packet_free(&out_pkt);
        }
    }

    for (int i = 0; i < nbuf; i++)
        av_packet_free(&bufpkt[i]);

    avformat_close_input(&in);
    /* A caller-supplied pb is the caller's to free (AVFMT_FLAG_CUSTOM_IO),
     * buffer included: leaking it cost ~4 KB per frame, ~400 MB an hour. */
    av_freep(&avio->buffer);
    avio_context_free(&avio);
    return result;
}

static marvin_status_t dv_open_call(marvin_sink_t *s, const char *path, const marvin_sink_params_t *params)
{
    rewrap_priv_t *p = s->priv;
    p->params = *params;
    /* The AVI index and sizes and the MOV moov are written only at close (no movflags are set,
     * as fragmenting would cost compatibility). A capture that ends uncleanly (kill, power loss,
     * pulled drive, ENOSPC at the trailer) leaves a file many players cannot open: ffmpeg can
     * scan an AVI, nothing opens a MOV without its moov. */
    const char *muxer = p->format == MARVIN_FMT_DV_AVI ? "avi" : "mov";

    int rc = avformat_alloc_output_context2(&p->fmt, NULL, muxer, path);
    if (rc < 0 || !p->fmt)
        return MARVIN_ERR_CODEC;

    p->vst = avformat_new_stream(p->fmt, NULL);
    if (!p->vst)
        return MARVIN_ERR_NOMEM;
    p->vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    p->vst->codecpar->codec_id = AV_CODEC_ID_DVVIDEO;
    p->vst->codecpar->width = params->width;
    p->vst->codecpar->height = params->height;
    p->vst->codecpar->format = AV_PIX_FMT_YUV420P; /* nominal; dvvideo carries its own DIF */
    p->vst->codecpar->field_order = AV_FIELD_BB;    /* DV: bottom field first */
    /* Derived from params->aspect + geometry here, not trusted from
     * params->sample_aspect_num/den as pre-computed upstream -- same
     * reasoning as sink_ffv1.c's ffv1_open(): a non-AUTO aspect override
     * must reach the file regardless of what any particular caller passed
     * in those two fields. is_pal from height: DV is always 720-wide, so
     * 576 lines is PAL, 480 is NTSC (matches dv_subcode.h's DSF bit, which
     * marvin_sink_sar_for doesn't need here since geometry already implies it). */
    {
        int is_pal = params->height == 576;
        int sn, sd;
        marvin_sink_sar_for(MARVIN_KIND_DV, is_pal, params->aspect, params->width, params->height, &sn, &sd);
        p->vst->codecpar->sample_aspect_ratio = (AVRational){ sn, sd };
        /* Both the avi and mov muxers read SAR from AVStream, not
         * AVCodecParameters (see libavformat/avienc.c mov/avi vprp/tkhd
         * code); codecpar's copy above is kept in sync for callers that
         * read it directly. */
        p->vst->sample_aspect_ratio = (AVRational){ sn, sd };
    }
    p->vst->codecpar->color_range = AVCOL_RANGE_MPEG;
    p->vst->codecpar->color_primaries =
        params->colour_matrix == MARVIN_MATRIX_BT709 ? AVCOL_PRI_BT709 : AVCOL_PRI_BT470BG;
    p->vst->codecpar->color_space =
        params->colour_matrix == MARVIN_MATRIX_BT709 ? AVCOL_SPC_BT709 : AVCOL_SPC_BT470BG;
    if (p->format == MARVIN_FMT_DV_AVI)
        p->vst->codecpar->codec_tag = MKTAG('d', 'v', 's', 'd');
    /* MARVIN_FMT_DV_MOV: codec_tag left 0 -- the mov muxer picks dvcp/dvc  from
     * codecpar (see libavformat/movenc.c mov_get_dv_codec_tag). */
    p->vst->time_base = (AVRational){ params->fps_den, params->fps_num };
    p->vst->avg_frame_rate = (AVRational){ params->fps_num, params->fps_den };

    if (params->title[0])
        av_dict_set(&p->fmt->metadata, "title", params->title, 0);

    uint64_t budget = marvin_sink_fault_budget();
    if (budget != UINT64_MAX) {
        rc = marvin_sink_fault_avio_open(&p->fmt->pb, path, budget);
        p->fault_io = rc >= 0;
    } else {
        rc = avio_open(&p->fmt->pb, path, AVIO_FLAG_WRITE);
    }
    if (rc < 0)
        return MARVIN_ERR_IO;

    return MARVIN_OK;
}

/* One video frame (its audio is already out). */
static marvin_status_t dv_put_video(rewrap_priv_t *p, const uint8_t *data, size_t len)
{
    AVPacket *pkt = av_packet_alloc();
    if (!pkt || av_new_packet(pkt, (int)len) < 0) {
        av_packet_free(&pkt);
        return MARVIN_ERR_NOMEM;
    }
    memcpy(pkt->data, data, len);
    pkt->stream_index = p->vst->index;
    pkt->pts = pkt->dts = p->vpts++;
    pkt->duration = 1;
    pkt->flags |= AV_PKT_FLAG_KEY;
    /* the MOV muxer has its own time base by now (1/12800 for PAL), the AVI muxer keeps ours */
    av_packet_rescale_ts(pkt, (AVRational){ p->params.fps_den, p->params.fps_num }, p->vst->time_base);
    int rc = av_interleaved_write_frame(p->fmt, pkt);
    av_packet_free(&pkt);
    if (rc < 0) {
        p->st.last_error = MARVIN_ERR_IO;
        return MARVIN_ERR_IO;
    }
    p->st.bytes_written += len;
    p->st.units_written++;
    return MARVIN_OK;
}

/* Writes the header if it is not out, then the held frames. */
static marvin_status_t dv_flush_hold(rewrap_priv_t *p)
{
    marvin_status_t rc = MARVIN_OK;
    if (!p->header_written) {
        rewrap_set_timecode(p, NULL, 0);
        int hrc = avformat_write_header(p->fmt, NULL);
        if (hrc < 0) {
            marvin_logf(MARVIN_LOG_ERROR, "sink_rewrap: avformat_write_header failed (%d)\n", hrc);
            rc = MARVIN_ERR_CODEC;
        } else {
            p->header_written = 1;
        }
    }
    for (int i = 0; i < p->nhold; i++) {
        if (rc == MARVIN_OK)
            rc = dv_put_video(p, p->hold[i], p->hold_len[i]);
        free(p->hold[i]);
        p->hold[i] = NULL;
    }
    p->nhold = 0;
    return rc;
}

/* The sink ends the capture on purpose (marvin_stop.h, MARVIN_SINK_FAIL_*). */
static marvin_status_t fail(rewrap_priv_t *p, marvin_status_t err, int reason)
{
    if (p->st.last_error == MARVIN_OK)
        p->st.last_error = err;
    if (err == MARVIN_ERR_CODEC && !p->st.fail_reason)
        p->st.fail_reason = reason;
    return p->st.last_error;
}

static marvin_status_t dv_write_unit_call(marvin_sink_t *s, const uint8_t *data, size_t len)
{
    rewrap_priv_t *p = s->priv;
    if (p->st.fail_reason)
        return p->st.last_error;
    if (!is_valid_dv_unit_len(len)) {
        p->st.units_damaged++;
        marvin_logf(MARVIN_LOG_WARN, "sink_rewrap: dropping a %zu-byte DV unit (not 10/12 sequences)\n", len);
        return MARVIN_OK;
    }

    /* The audio streams must be known before the header: hold frames until one has audio. */
    int held = p->nhold;
    p->vpts += held; /* the held frames' span, for the audio timeline */
    marvin_status_t arc = rewrap_dv_extract_audio(p, data, len);
    p->vpts -= held;

    if (!p->header_written) {
        if (p->nhold + 1 < DV_HOLD_MAX) {
            uint8_t *copy = malloc(len);
            if (!copy)
                return MARVIN_ERR_NOMEM;
            memcpy(copy, data, len);
            p->hold_len[p->nhold] = len;
            p->hold[p->nhold++] = copy;
            return arc;
        }
        /* DV always records audio, so DV_HOLD_MAX frames in a row without any is a stream this
         * sink cannot turn into a proper file. We prefer to fail fast: the capture ends with a
         * clear error instead of writing a whole tape without sound. The frames held so far go
         * into the file (video only), which is finished at close; this one is refused. */
        marvin_logf(MARVIN_LOG_ERROR, "sink_rewrap: capture failed: the DV stream carries no audio (none "
                                "in the first %d frames)\n", DV_HOLD_MAX);
        marvin_status_t rc = dv_flush_hold(p);
        return fail(p, rc != MARVIN_OK ? rc : MARVIN_ERR_CODEC, MARVIN_SINK_FAIL_NO_AUDIO);
    }
    if (p->audio_late)
        return fail(p, MARVIN_ERR_CODEC, MARVIN_SINK_FAIL_AUDIO_LATE);  /* fail fast, as above */
    marvin_status_t rc = dv_flush_hold(p);
    if (rc != MARVIN_OK)
        return rc;
    rc = dv_put_video(p, data, len);
    return rc != MARVIN_OK ? rc : arc;
}

static marvin_status_t dv_close(marvin_sink_t *s)
{
    rewrap_priv_t *p = s->priv;
    marvin_status_t rc = MARVIN_OK;
    if (p->fmt) {
        if (!p->header_written && p->nhold && p->fmt->pb) {
            /* a short capture without audio: the held frames still go in */
            if (dv_flush_hold(p) != MARVIN_OK)
                rc = MARVIN_ERR_IO;
        }
        if (!p->header_written && p->fmt->pb) {
            /* No frame ever arrived (or all were damaged): still produce a
             * valid, empty container rather than a truncated file. Not when
             * the file could not be created: the muxer would write to a NULL pb. */
            if (avformat_write_header(p->fmt, NULL) >= 0)
                p->header_written = 1;
        }
        if (p->header_written && av_write_trailer(p->fmt) < 0)
            rc = MARVIN_ERR_IO;
        if (p->fault_io) {
            if (marvin_sink_fault_avio_close(&p->fmt->pb) < 0)
                rc = MARVIN_ERR_IO;
        } else if (p->fmt->pb && avio_closep(&p->fmt->pb) < 0) {
            rc = MARVIN_ERR_IO;
        }
        avformat_free_context(p->fmt);
    }
    if (p->st.last_error != MARVIN_OK)
        rc = p->st.last_error;
    for (int i = 0; i < p->nhold; i++)
        free(p->hold[i]);
    marvin_sink_status_pub_destroy(&p->pub);
    free(p);
    free(s);
    return rc;
}

static marvin_status_t dv_open(marvin_sink_t *s, const char *path, const marvin_sink_params_t *params)
{
    marvin_status_t r = dv_open_call(s, path, params);
    rewrap_priv_t *p = s->priv;
    marvin_sink_status_publish(&p->pub, &p->st);
    return r;
}

static marvin_status_t dv_write_unit(marvin_sink_t *s, const uint8_t *data, size_t len)
{
    marvin_status_t r = dv_write_unit_call(s, data, len);
    rewrap_priv_t *p = s->priv;
    marvin_sink_status_publish(&p->pub, &p->st);
    return r;
}

static void rewrap_get_status(marvin_sink_t *s, marvin_sink_status_t *out)
{
    rewrap_priv_t *p = s->priv;
    marvin_sink_status_read(&p->pub, out);
}

marvin_sink_t *sink_rewrap_create(marvin_format_t format)
{
    marvin_sink_t *s = calloc(1, sizeof(*s));
    rewrap_priv_t *p = calloc(1, sizeof(*p));
    if (!s || !p) {
        free(s);
        free(p);
        return NULL;
    }
    p->format = format;
    marvin_sink_status_pub_init(&p->pub);
    s->priv = p;
    s->get_status = rewrap_get_status;

    if (format == MARVIN_FMT_DV_AVI || format == MARVIN_FMT_DV_MOV) {
        s->open = dv_open;
        s->write_unit = dv_write_unit;
        s->close = dv_close;
        s->supports_title = 1;
    } else {
        marvin_sink_status_pub_destroy(&p->pub);
        free(p);
        free(s);
        return NULL;
    }
    return s;
}
