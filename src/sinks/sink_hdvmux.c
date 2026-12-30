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
 * HDV (MPEG-2 transport stream) to MOV or MKV, written live, every GOP checked by decoding it,
 * damaged GOPs repaired (MARVIN_FMT_HDV_MOV, MARVIN_FMT_HDV_MKV). docs/reference/hdv.md ("MOV and MKV") has the
 * whole story; hdv_demux.h the three stages of the HDV pipeline, of which this file is the
 * third, the MPEG-2 output:
 *
 * Writer thread (write_unit): stage 1, hdv_demux_t: the transport stream cut into GOPs of
 * pictures (with the damage the packets show and the camera clock) and MP2 frames. GOPs go to
 * the decode thread's queue (on_gop()), audio frames to the muxer's queue (on_audio()).
 *
 * Decode thread (dec_main()): stage 2, hdv_decoder_t: every picture decoded; a GOP comes back
 * once all its frames are back. Then this file's part: gop_decide() passes a GOP through bit for
 * bit when it begins with an I picture, its temporal_references are 0..n-1, no packet of it
 * was lost or flagged, the camera clock shows no pictures missing in front of it, and the
 * decoder gave every picture back without concealing anything (hdv_pic_ok()). Otherwise its
 * decoded pictures (concealment and all) go into a repair (span_add(), span_close()), which an
 * encode worker (run_job()) encodes again as closed MPEG-2 GOPs of the source's size, rate,
 * aspect, field order and bit rate; each picture lands on the frame its PES PTS says, a frame
 * no picture landed on repeats a neighbour. The open GOP after a repair gives its leading B
 * frames to the repair and is made closed; the first GOP of a file (and one after a clock jump)
 * loses its leading B pictures, so a file always starts on an I frame. The decode thread also
 * writes the file (drain()), in order, waiting for a repair's result before anything after it.
 *
 * Timestamps are the file's own (frames and samples from 0); the camera clock only places
 * things: audio by its PTS through the GOP it belongs to (drain_audio()), silence (made once
 * with the MP2 encoder) where audio is missing or damaged, overlapping audio dropped.
 *
 * Counts (marvin_sink_status_t): frames_out, frames_error (re-encoded, or played with silenced
 * audio), frames_repeated; final_status gets them at close. Too much waiting in front of the
 * decoder, the encoders or the muxer: the sink fails (MARVIN_ERR_CODEC, reencode_behind) and the
 * capture ends.
 *
 * The third output, MARVIN_FMT_HDV_TS_REPAIR (m->fix), keeps the transport stream itself: the same check
 * and the same repairs, but no muxer and no timeline of its own. hdv_tsfix.h holds the packets as they
 * came; a GOP that is whole goes out as it came, a repair (and the GOP after it, where its leading B
 * pictures went into the repair) replaces the video packets, on the camera's clock, and the audio is
 * patched there too. Nothing is left out at the start or at a clock jump: what the tape has stays.
 *
 * Shared with a future HDV to H.264 / HEVC sink, and to move out of here then (hdv_demux.h):
 * the timeline (span_close()'s placement by PTS and repeats, the leading-B and clock-jump rules
 * of gop_decide()), the audio placement (drain_audio()) and the error counts (mark_error()).
 * What stays here: the passthrough / repair decision, the MPEG-2 encoder and the muxing.
 */

#include "marvin_sink.h"
#include "marvin_thread_boost.h"
#include "sinks_internal.h"
#include "hdv_demux.h"
#include "hdv_decode.h"
#include "hdv_tsfix.h"
#include "../core/marvin_log.h"
#include "../core/marvin_fs.h"
#include "../engine/marvin_stop.h"
#include "../engine/marvin_format_opts.h"

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/cpu.h>
#include <libavutil/channel_layout.h>
#include <libavutil/time.h>
#include <libavutil/timecode.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define NOPTS AV_NOPTS_VALUE
#define SPAN_MAX_SECONDS 2.0         /* a longer span is handed to a worker in parts */
#define PEND_LIMIT MARVIN_HDVMUX_PEND_LIMIT /* bytes waiting in front of the muxer: the repair is behind */
#define GQ_LIMIT MARVIN_HDVMUX_GQ_LIMIT     /* bytes waiting for the decode thread: the check is behind */
#define MAX_HELD_SECONDS 6.0         /* decoded frames waiting for an encoder: the repair is behind */
#define MAX_WORKERS 3

/* --------------------------------------------------------- the output -- */

typedef struct {
    uint8_t *data;
    int len;
    int64_t cam;          /* camera time of the frame, 90 kHz */
} aframe_t;


/* A decoded frame for a repair, and the camera time of its picture. */
typedef struct {
    AVFrame *f;
    int64_t pts;          /* NOPTS: none */
    int64_t slot;         /* the frame it must be in the span (NOPTS: by pts, else next) */
} sframe_t;

enum { ITEM_PASS, ITEM_SPAN };

typedef struct {
    sframe_t *in;         /* while the span is collected */
    int nin, capin;
    AVFrame **slots;      /* the frames to encode, one per output frame */
    int target;           /* frames to produce */
    int repeated;         /* of them, repeats of a neighbour (pictures lost) */
    hdv_seq_t seq;        /* the stream's values (the workers' own) */
    int gop_len;
    int no_b;             /* no B pictures: the stream has none */
    AVPacket **out;       /* the result, in decode order */
    int nout;
    int failed;
    int done;
} job_t;

/* The timecode a GOP header gives output frame `at`. */
typedef struct {
    int known, zero;      /* zero: 00:00:00:00, a camera that writes no timecode there */
    AVTimecode tc;
    int64_t at;
} gop_tc_t;

typedef struct item {
    int kind;
    int64_t out_start;    /* first frame */
    int frames;
    int64_t cam0;         /* camera time of out_start, NOPTS unknown */
    hdv_pics_t pics;          /* ITEM_PASS: the GOP */
    job_t job;            /* ITEM_SPAN */
    size_t bytes;
    /* transport stream (m->fix): its packets go up to end_pkt */
    int64_t end_pkt;
    int vpid, apid;
    int as_it_came;       /* ITEM_PASS: nothing of it is changed (pics is empty then) */
    int jump;             /* the camera clock jumped in front of it */
    gop_tc_t tc;          /* ITEM_SPAN: of the whole GOP before it, if there was one */
    struct item *next;
} item_t;

typedef struct {
    marvin_format_t format;
    marvin_sink_params_t params;
    char path[1200];

    /* ---- the writer thread (write_unit) */
    hdv_demux_t *dmx;          /* stage 1: transport stream -> GOPs, audio frames (hdv_demux.h) */

    hdv_tsfix_t *fix;          /* the transport stream output; NULL: MOV / MKV */
    int64_t first_pkt;         /* where its first GOP starts */

    /* ---- shared, under lock */
    pthread_mutex_t lock;
    pthread_cond_t dec_wake;   /* a GOP for the decode thread, a repair done, or the end */
    pthread_cond_t enc_wake;   /* a repair for the workers, or the end */
    hdv_gop_t *gq_head, *gq_tail;  /* GOPs waiting for the decode thread */
    size_t gq_bytes;
    item_t *jq[64];            /* repairs waiting for a worker */
    int jq_n;
    int frames_held;           /* decoded frames in repairs not yet encoded */
    int abort_;                /* stop now, write nothing more */
    int dec_done;              /* the decode thread hands out no more repairs */
    aframe_t *aq;              /* audio frames waiting for the muxer */
    int aq_n, aq_cap;
    int a_sr, a_ch, a_kbps;    /* the first audio frame's */
    int pmt_audio;             /* hdv_demux_pmt_audio(): does the stream say it has audio */
    uint64_t pend_shared;      /* pend_bytes, for get_status() */
    marvin_sink_status_t st;

    /* ---- the decode thread: decode, decide, mux */
    hdv_decoder_t *dec;        /* stage 2: every picture decoded (hdv_decode.h) */
    int gops_seen;
    int64_t last_cam_end;      /* camera time after the last frame given out */
    int prev_pass_ok;          /* the last item is a whole GOP on the same clock */
    item_t *span;              /* the repair being collected (not yet submitted) */
    int span_took_lead;
    int gop_len;               /* pictures in the first whole GOP: the re-encode's GOP length */
    int64_t frame_pos;         /* next output frame */
    double dur;                /* one frame in 90 kHz ticks */
    item_t *head, *tail;       /* the output queue */
    size_t pend_bytes;
    int64_t a_pos;             /* audio samples written */
    int audio_started;         /* a real audio frame is written */
    uint8_t *silence;
    int silence_len;
    AVCodecContext *adec;      /* PCM audio: decodes the MP2 frames (and the silence); else NULL */
    AVFrame *aframe;
    int tc_known;              /* the timecode of a frame `tc_back` frames after the file's first */
    int tc_h, tc_m, tc_s, tc_f, tc_drop;
    int64_t tc_back;
    int aux_stream;            /* AUX-V is there: the timecode and date come with a GOP */
    char rec_date[40];         /* "2008-02-16 16:03:54", AUX-V's; "" none */
    gop_tc_t hdr_tc;           /* transport stream: the last whole GOP's */
    int no_b;                  /* transport stream: its pictures are sent in display order */
    int64_t anchor_cam, anchor_out;  /* camera time <-> output frame */
    int anchor_valid;
    int64_t video_end;         /* output frames written */
    uint8_t *eflag;            /* per output frame, with error: EF_VIDEO re-encoded, EF_AUDIO audio silenced */
    size_t eflag_cap;
    AVFormatContext *fmt;
    AVStream *vst, *ast;
    int header_written, header_failed;
    int file_created;         /* avio_open() made (or truncated) the file: it is ours to remove */
    int fault_io;
    int any_written;

    /* threads */
    pthread_t dec_thr;
    int dec_started;
    pthread_t thr[MAX_WORKERS];
    int nthr;
    int enc_threads;

    uint64_t spans, pics_reencoded, pics_dropped, frames_silenced;
    uint64_t pend_limit;  /* PEND_LIMIT, or a test's */
    int test_delay_ms;    /* tests: each repair takes this much longer */
} hdvmux_t;

static void set_error(hdvmux_t *m, marvin_status_t err)
{
    pthread_mutex_lock(&m->lock);
    if (m->st.last_error == MARVIN_OK)
        m->st.last_error = err;
    pthread_cond_broadcast(&m->dec_wake);
    pthread_mutex_unlock(&m->lock);
}

static marvin_status_t get_error(hdvmux_t *m)
{
    pthread_mutex_lock(&m->lock);
    marvin_status_t e = m->st.last_error;
    pthread_mutex_unlock(&m->lock);
    return e;
}

/* The repair cannot keep up with the capture: the sink fails, the capture ends. */
static void behind(hdvmux_t *m, const char *what)
{
    pthread_mutex_lock(&m->lock);
    int first = m->st.last_error == MARVIN_OK;
    if (first) {
        m->st.reencode_behind = 1;
        m->st.last_error = MARVIN_ERR_CODEC;
    }
    pthread_cond_broadcast(&m->dec_wake);
    pthread_mutex_unlock(&m->lock);
    if (first)
        marvin_logf(MARVIN_LOG_ERROR, "sink_hdvmux: %s cannot keep up with the capture\n", what);
}

/* Something the file must have is missing: the sink fails on purpose (marvin_stop.h), the capture
 * ends with an error that says what. */
static void fail_on_purpose(hdvmux_t *m, int reason, const char *what)
{
    pthread_mutex_lock(&m->lock);
    int first = m->st.last_error == MARVIN_OK;
    if (first) {
        m->st.fail_reason = reason;
        m->st.last_error = MARVIN_ERR_CODEC;
    }
    pthread_cond_broadcast(&m->dec_wake);
    pthread_mutex_unlock(&m->lock);
    if (first)
        marvin_logf(MARVIN_LOG_ERROR, "sink_hdvmux: capture failed: %s\n", what);
}

/* ------------------------------------------------------------- workers -- */

static AVFrame *black_frame(const hdv_seq_t *si)
{
    AVFrame *f = av_frame_alloc();
    if (!f)
        return NULL;
    f->format = AV_PIX_FMT_YUV420P;
    f->width = si->width;
    f->height = si->height;
    if (av_frame_get_buffer(f, 0) < 0) {
        av_frame_free(&f);
        return NULL;
    }
    for (int y = 0; y < f->height; y++)
        memset(f->data[0] + (size_t)y * f->linesize[0], 16, f->width);
    for (int y = 0; y < f->height / 2; y++) {
        memset(f->data[1] + (size_t)y * f->linesize[1], 128, f->width / 2);
        memset(f->data[2] + (size_t)y * f->linesize[2], 128, f->width / 2);
    }
    return f;
}

static AVCodecContext *open_encoder(const hdvmux_t *m, const job_t *j)
{
    const hdv_seq_t *si = &j->seq;
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
    if (!c)
        return NULL;
    AVCodecContext *e = avcodec_alloc_context3(c);
    if (!e)
        return NULL;
    e->width = si->width;
    e->height = si->height;
    e->pix_fmt = AV_PIX_FMT_YUV420P;
    e->time_base = (AVRational){ si->fps_den, si->fps_num };
    e->framerate = (AVRational){ si->fps_num, si->fps_den };
    /* the display aspect of the sequence header: 16:9 (code 3), 4:3 (2) */
    AVRational dar = si->aspect_code == 3 ? (AVRational){ 16, 9 }
                     : si->aspect_code == 2 ? (AVRational){ 4, 3 }
                     : si->aspect_code == 4 ? (AVRational){ 221, 100 } : (AVRational){ 0, 1 };
    if (dar.num)
        av_reduce(&e->sample_aspect_ratio.num, &e->sample_aspect_ratio.den,
                  (int64_t)dar.num * si->height, (int64_t)dar.den * si->width, 1 << 16);
    else
        e->sample_aspect_ratio = (AVRational){ 1, 1 };
    int64_t br = si->bit_rate > 0 ? si->bit_rate : 25000000;
    e->bit_rate = br;
    e->rc_max_rate = br;
    e->rc_buffer_size = si->vbv_bits > 0 ? si->vbv_bits : 7340032;
    e->rc_initial_buffer_occupancy = e->rc_buffer_size * 3 / 4;
    e->gop_size = j->gop_len >= 6 && j->gop_len <= 18 ? j->gop_len : 15;
    e->max_b_frames = j->no_b ? 0 : 2;
    e->flags |= AV_CODEC_FLAG_CLOSED_GOP;
    if (!si->progressive_seq)
        e->flags |= AV_CODEC_FLAG_INTERLACED_DCT | AV_CODEC_FLAG_INTERLACED_ME;
    if (si->profile_level) {
        e->profile = (si->profile_level >> 4) & 7;
        e->level = si->profile_level & 0x0F;
    }
    e->color_primaries = AVCOL_PRI_BT709;
    e->color_trc = AVCOL_TRC_BT709;
    e->colorspace = AVCOL_SPC_BT709;
    e->color_range = AVCOL_RANGE_MPEG;
    e->field_order = si->progressive_seq ? AV_FIELD_PROGRESSIVE : si->tff ? AV_FIELD_TT : AV_FIELD_BB;
    e->thread_count = m->enc_threads;
    e->thread_type = FF_THREAD_SLICE;
    if (si->q_scale_type)
        e->qmax = 28;       /* the encoder's limit with the non-linear scale (default 31: it does not open) */
    AVDictionary *o = NULL;
    av_dict_set(&o, "sc_threshold", "1000000000", 0);   /* closed GOPs need it */
    av_dict_set_int(&o, "intra_dc_precision", si->intra_dc, 0);
    av_dict_set_int(&o, "non_linear_quant", si->q_scale_type, 0);
    av_dict_set_int(&o, "intra_vlc", si->intra_vlc, 0);
    av_dict_set_int(&o, "alternate_scan", si->alt_scan, 0);
    int rc = avcodec_open2(e, c, &o);
    av_dict_free(&o);
    if (rc < 0) {
        marvin_logf(MARVIN_LOG_ERROR, "sink_hdvmux: opening the MPEG-2 encoder failed (%s): %dx%d, %d/%d fps, "
                    "%lld bit/s, buffer %d, GOP %d, profile/level %02x, q scale %d, intra VLC %d, "
                    "alternate scan %d, DC precision %d\n", av_err2str(rc), e->width, e->height,
                    si->fps_num, si->fps_den, (long long)br, e->rc_buffer_size, e->gop_size,
                    (unsigned)si->profile_level, si->q_scale_type, si->intra_vlc, si->alt_scan, si->intra_dc);
        avcodec_free_context(&e);
    }
    return e;
}

/* Encodes one repair's frames (a worker thread); the decode thread decoded them. */
static void run_job(hdvmux_t *m, job_t *j)
{
    AVPacket *pkt = av_packet_alloc();
    AVCodecContext *e = open_encoder(m, j);
    j->out = calloc((size_t)j->target + 8, sizeof(*j->out));
    if (!pkt || !e || !j->out)
        goto fail;
    for (int k = 0; k <= j->target; k++) {
        if (k < j->target) {
            AVFrame *f = j->slots[k];
            if (f->format != AV_PIX_FMT_YUV420P || f->width != j->seq.width ||
                f->height != j->seq.height) {
                AVFrame *b = black_frame(&j->seq);   /* a different raster: never fed to it */
                if (!b)
                    goto fail;
                av_frame_free(&j->slots[k]);
                j->slots[k] = f = b;
            }
            f->pts = k;
            f->pict_type = AV_PICTURE_TYPE_NONE;
            f->flags &= ~(AV_FRAME_FLAG_KEY | AV_FRAME_FLAG_CORRUPT);
            f->decode_error_flags = 0;
            if (!j->seq.progressive_seq) {
                f->flags |= AV_FRAME_FLAG_INTERLACED;
                if (j->seq.tff)
                    f->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
                else
                    f->flags &= ~AV_FRAME_FLAG_TOP_FIELD_FIRST;
            }
            if (avcodec_send_frame(e, f) < 0)
                goto fail;
        } else if (avcodec_send_frame(e, NULL) < 0) {
            goto fail;
        }
        for (;;) {
            int rc = avcodec_receive_packet(e, pkt);
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
                break;
            if (rc < 0 || j->nout >= j->target + 8)
                goto fail;
            j->out[j->nout++] = av_packet_clone(pkt);
            av_packet_unref(pkt);
        }
    }
    if (j->nout == j->target)
        goto out;
fail:
    j->failed = 1;
out:
    avcodec_free_context(&e);
    av_packet_free(&pkt);
}

static void *worker_main(void *arg)
{
    hdvmux_t *m = arg;
    pthread_mutex_lock(&m->lock);
    for (;;) {
        while (!m->abort_ && !m->dec_done && m->jq_n == 0)
            pthread_cond_wait(&m->enc_wake, &m->lock);
        if (m->abort_ || m->jq_n == 0)
            break;            /* stopped, or the decode thread is done and nothing is left */
        item_t *it = m->jq[0];
        memmove(m->jq, m->jq + 1, (size_t)(--m->jq_n) * sizeof(m->jq[0]));
        pthread_mutex_unlock(&m->lock);
        if (m->test_delay_ms > 0)
            av_usleep((unsigned)m->test_delay_ms * 1000);
        run_job(m, &it->job);
        int held = it->job.target;
        for (int k = 0; k < it->job.target; k++)
            av_frame_free(&it->job.slots[k]);
        pthread_mutex_lock(&m->lock);
        m->frames_held -= held;
        it->job.done = 1;
        pthread_cond_broadcast(&m->dec_wake);
    }
    pthread_mutex_unlock(&m->lock);
    return NULL;
}

/* -------------------------------------------------------------- muxing -- */

static uint32_t hdv_tag(const hdv_seq_t *si)
{
    int rate = (int)lrint((double)si->fps_num / si->fps_den);
    if (si->width == 1440 && si->height == 1080) {
        if (!si->progressive_seq)
            return rate == 25 ? MKTAG('h', 'd', 'v', '3') : rate == 30 ? MKTAG('h', 'd', 'v', '2') : 0;
        return rate == 24 ? MKTAG('h', 'd', 'v', '6') : rate == 25 ? MKTAG('h', 'd', 'v', '7')
               : rate == 30 ? MKTAG('h', 'd', 'v', '8') : 0;
    }
    if (si->width == 1280 && si->height == 720 && si->progressive_seq) {
        switch (rate) {
        case 24: return MKTAG('h', 'd', 'v', '4');
        case 25: return MKTAG('h', 'd', 'v', '5');
        case 30: return MKTAG('h', 'd', 'v', '1');
        case 50: return MKTAG('h', 'd', 'v', 'a');
        case 60: return MKTAG('h', 'd', 'v', '9');
        }
    }
    return 0;
}

static int make_silence(hdvmux_t *m, int sr, int ch, int kbps)
{
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_MP2);
    AVCodecContext *e = c ? avcodec_alloc_context3(c) : NULL;
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    int ok = 0;
    if (!e || !f || !pkt)
        goto out;
    e->sample_rate = sr;
    e->sample_fmt = AV_SAMPLE_FMT_S16;
    e->bit_rate = (int64_t)kbps * 1000;
    av_channel_layout_default(&e->ch_layout, ch);
    if (avcodec_open2(e, c, NULL) < 0)
        goto out;
    f->nb_samples = e->frame_size;
    f->format = AV_SAMPLE_FMT_S16;
    f->sample_rate = sr;
    av_channel_layout_copy(&f->ch_layout, &e->ch_layout);
    if (av_frame_get_buffer(f, 0) < 0)
        goto out;
    av_samples_set_silence(f->data, 0, f->nb_samples, ch, AV_SAMPLE_FMT_S16);
    f->pts = 0;
    if (avcodec_send_frame(e, f) < 0)
        goto out;
    avcodec_send_frame(e, NULL);
    if (avcodec_receive_packet(e, pkt) == 0 && pkt->size > 0) {
        m->silence = malloc((size_t)pkt->size);
        if (m->silence) {
            memcpy(m->silence, pkt->data, (size_t)pkt->size);
            m->silence_len = pkt->size;
            ok = 1;
        }
    }
out:
    if (!ok)
        marvin_logf(MARVIN_LOG_WARN, "sink_hdvmux: no MP2 silence (encoder), gaps stay gaps\n");
    avcodec_free_context(&e);
    av_frame_free(&f);
    av_packet_free(&pkt);
    return ok;
}

/* The decoder for PCM audio: FFmpeg's fixed-point MP2 decoder, 16 bits out as the camera had in. */
static int open_audio_decoder(hdvmux_t *m)
{
    const AVCodec *c = avcodec_find_decoder_by_name("mp2");
    m->adec = c ? avcodec_alloc_context3(c) : NULL;
    m->aframe = av_frame_alloc();
    if (m->adec && m->aframe && avcodec_open2(m->adec, c, NULL) >= 0)
        return 0;
    marvin_logf(MARVIN_LOG_ERROR, "sink_hdvmux: the MP2 decoder does not open\n");
    return -1;
}

/* 0, -1 if the header could not be written, -2 if there is no MP2 encoder for the silence. */
static int write_header(hdvmux_t *m, const hdv_seq_t *si)
{
    AVStream *v = avformat_new_stream(m->fmt, NULL);
    if (!v)
        return -1;
    m->vst = v;
    AVCodecParameters *cp = v->codecpar;
    cp->codec_type = AVMEDIA_TYPE_VIDEO;
    cp->codec_id = AV_CODEC_ID_MPEG2VIDEO;
    cp->width = si->width;
    cp->height = si->height;
    cp->format = AV_PIX_FMT_YUV420P;
    cp->bit_rate = si->bit_rate;
    if (si->profile_level) {
        cp->profile = (si->profile_level >> 4) & 7;
        cp->level = si->profile_level & 0x0F;
    }
    /* what the engine read from the stream (sequence and picture coding extensions) */
    cp->field_order = !m->params.interlaced ? AV_FIELD_PROGRESSIVE
                      : m->params.top_field_first ? AV_FIELD_TT : AV_FIELD_BB;
    cp->color_primaries = AVCOL_PRI_BT709;
    cp->color_trc = AVCOL_TRC_BT709;
    cp->color_space = AVCOL_SPC_BT709;
    cp->color_range = AVCOL_RANGE_MPEG;
    int sn, sd;
    marvin_sink_sar_for(MARVIN_KIND_HDV, 1, m->params.aspect, si->width, si->height, &sn, &sd);
    cp->sample_aspect_ratio = (AVRational){ sn, sd };
    v->sample_aspect_ratio = (AVRational){ sn, sd };
    v->time_base = (AVRational){ si->fps_den, si->fps_num };
    v->avg_frame_rate = (AVRational){ si->fps_num, si->fps_den };
    v->r_frame_rate = v->avg_frame_rate;
    if (m->format == MARVIN_FMT_HDV_MOV) {
        cp->codec_tag = hdv_tag(si);
        /* else the muxer takes the XDCAM tag of the raster (xdv3 for 1440x1080i50) */
        m->fmt->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
    } else {
        cp->extradata = av_mallocz((size_t)si->hdr_len + AV_INPUT_BUFFER_PADDING_SIZE);
        if (cp->extradata) {
            memcpy(cp->extradata, si->hdr, (size_t)si->hdr_len);
            cp->extradata_size = si->hdr_len;
        }
    }
    pthread_mutex_lock(&m->lock);
    int sr = m->a_sr, ch = m->a_ch, kbps = m->a_kbps;
    pthread_mutex_unlock(&m->lock);
    if (sr > 0) {
        AVStream *a = avformat_new_stream(m->fmt, NULL);
        if (!a)
            return -1;
        m->ast = a;
        a->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        a->codecpar->codec_id = AV_CODEC_ID_MP2;
        a->codecpar->sample_rate = sr;
        a->codecpar->bit_rate = (int64_t)kbps * 1000;
        a->codecpar->frame_size = 1152;
        av_channel_layout_default(&a->codecpar->ch_layout, ch);
        a->time_base = (AVRational){ 1, sr };
        if (m->params.pcm_audio) {
            if (open_audio_decoder(m) != 0)
                return -1;
            a->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
            a->codecpar->format = AV_SAMPLE_FMT_S16;
            a->codecpar->bits_per_coded_sample = 16;
            a->codecpar->block_align = 2 * ch;
            a->codecpar->bit_rate = (int64_t)sr * 16 * ch;
            a->codecpar->frame_size = 0;
        }
        /* Without the silence a gap in the audio cannot be filled, and everything after it would
         * play early. We prefer to fail fast: no file is written. */
        if (!make_silence(m, sr, ch, kbps))
            return -2;
    }
    if (m->params.title[0])
        av_dict_set(&m->fmt->metadata, "title", m->params.title, 0);
    if (m->params.timecode_track &&
        (!m->tc_known || marvin_sink_set_timecode(v, m->tc_h, m->tc_m, m->tc_s, m->tc_f, m->tc_drop, m->tc_back) != 0))
        marvin_logf(MARVIN_LOG_INFO, "sink_hdvmux: no timecode at the start, the file gets none\n");
    /* the camera's local time, no zone known: not as creation_time, which is UTC. MOV: the "day" text,
     * Matroska: its tag for when something was recorded */
    if (m->rec_date[0])
        av_dict_set(&m->fmt->metadata, m->format == MARVIN_FMT_HDV_MOV ? "date" : "DATE_RECORDED", m->rec_date, 0);
    if (avformat_write_header(m->fmt, NULL) < 0)
        return -1;
    m->header_written = 1;
    return 0;
}

static void mux(hdvmux_t *m, AVPacket *pkt, AVStream *s, AVRational from)
{
    pkt->stream_index = s->index;
    av_packet_rescale_ts(pkt, from, s->time_base);
    if (av_interleaved_write_frame(m->fmt, pkt) < 0)
        set_error(m, MARVIN_ERR_IO);
    if (m->fmt->pb) {
        uint64_t b = (uint64_t)avio_tell(m->fmt->pb);
        pthread_mutex_lock(&m->lock);
        m->st.bytes_written = b;
        pthread_mutex_unlock(&m->lock);
    }
}

enum { EF_VIDEO = 1, EF_AUDIO = 2 };

/* Output frames [a, b) are "with error": EF_VIDEO re-encoded, EF_AUDIO their audio silenced. */
static void mark_error(hdvmux_t *m, int64_t a, int64_t b, int kind)
{
    if (a < 0)
        a = 0;
    if (b <= a)
        return;
    if ((size_t)b > m->eflag_cap) {
        size_t cap = m->eflag_cap ? m->eflag_cap : 4096;
        while (cap < (size_t)b)
            cap *= 2;
        uint8_t *e = realloc(m->eflag, cap);
        if (!e) {
            set_error(m, MARVIN_ERR_NOMEM);  /* the count would be wrong from here on */
            return;
        }
        memset(e + m->eflag_cap, 0, cap - m->eflag_cap);
        m->eflag = e;
        m->eflag_cap = cap;
    }
    uint64_t n = 0, nk = 0;
    for (int64_t i = a; i < b; i++) {
        n += !m->eflag[i];
        nk += !(m->eflag[i] & kind);
        m->eflag[i] |= (uint8_t)kind;
    }
    pthread_mutex_lock(&m->lock);
    m->st.frames_error += n;
    *(kind == EF_VIDEO ? &m->st.frames_error_video : &m->st.frames_error_audio) += nk;
    pthread_mutex_unlock(&m->lock);
}

/* PCM audio: pkt, one MP2 frame, becomes its 1152 samples, interleaved. 0; 1 if it does not decode
 * (silence then); -1 out of memory. */
static int audio_to_pcm(hdvmux_t *m, AVPacket *pkt)
{
    int ch = m->ast->codecpar->ch_layout.nb_channels;
    AVFrame *f = m->aframe;
    int ok = avcodec_send_packet(m->adec, pkt) >= 0 && avcodec_receive_frame(m->adec, f) >= 0 &&
             f->nb_samples == 1152 && f->ch_layout.nb_channels == ch &&
             (f->format == AV_SAMPLE_FMT_S16P || f->format == AV_SAMPLE_FMT_S16);
    av_packet_unref(pkt);
    if (av_new_packet(pkt, 1152 * 2 * ch) < 0) {
        av_frame_unref(f);
        return -1;
    }
    if (!ok)
        memset(pkt->data, 0, (size_t)pkt->size);
    else if (f->format == AV_SAMPLE_FMT_S16)
        memcpy(pkt->data, f->data[0], (size_t)pkt->size);
    else
        for (int c = 0; c < ch; c++)
            for (int i = 0; i < 1152; i++)
                memcpy(pkt->data + (i * ch + c) * 2, f->extended_data[c] + i * 2, 2);
    av_frame_unref(f);
    return ok ? 0 : 1;
}

/* One MP2 frame at a_pos. 1 if silence went out in its place (it did not decode to PCM). */
static int put_audio_frame(hdvmux_t *m, const uint8_t *d, int len, int sr)
{
    AVPacket *pkt = av_packet_alloc();
    int silenced = 0;
    if (pkt && av_new_packet(pkt, len) >= 0) {
        memcpy(pkt->data, d, (size_t)len);
        if (m->adec)
            silenced = audio_to_pcm(m, pkt);
    } else {
        silenced = -1;
    }
    if (silenced < 0) {
        /* a frame left out would make all later audio play early */
        av_packet_free(&pkt);
        set_error(m, MARVIN_ERR_NOMEM);
        return 0;
    }
    pkt->pts = pkt->dts = m->a_pos;
    pkt->duration = 1152;
    pkt->flags = AV_PKT_FLAG_KEY;
    mux(m, pkt, m->ast, (AVRational){ 1, sr });
    av_packet_free(&pkt);
    m->a_pos += 1152;
    return silenced;
}

/* The video frames that play with the samples from a0 to a_pos are "with error". */
static void mark_silenced(hdvmux_t *m, int64_t a0, int sr, const hdv_seq_t *si)
{
    double spf = (double)sr * si->fps_den / si->fps_num;    /* samples per video frame */
    int64_t f0 = (int64_t)floor(a0 / spf), f1 = (int64_t)ceil(m->a_pos / spf);
    if (f1 > m->video_end)
        f1 = m->video_end;
    int64_t before = 0;
    pthread_mutex_lock(&m->lock);
    before = (int64_t)m->st.frames_error;
    pthread_mutex_unlock(&m->lock);
    mark_error(m, f0, f1, EF_AUDIO);
    pthread_mutex_lock(&m->lock);
    m->frames_silenced += m->st.frames_error - (uint64_t)before;
    pthread_mutex_unlock(&m->lock);
}

/* n frames of silence where audio is missing. The video frames they play with are "with error",
 * unless n <= allow: at the very start and end of a file the camera's audio just begins or ends
 * a little after or before its video. */
static void put_silence(hdvmux_t *m, int n, int sr, int allow, const hdv_seq_t *si)
{
    if (n <= 0 || !m->silence)
        return;
    int64_t a0 = m->a_pos;
    for (int i = 0; i < n; i++)
        put_audio_frame(m, m->silence, m->silence_len, sr);
    pthread_mutex_lock(&m->lock);
    m->st.audio_padded_samples += (uint64_t)n * 1152;
    pthread_mutex_unlock(&m->lock);
    if (n > allow)
        mark_silenced(m, a0, sr, si);
}

/* Writes the queued audio frames up to camera time cam_end (all of them if final), each where it
 * falls on the video, silence where audio is missing. */
static void drain_audio(hdvmux_t *m, int64_t cam_end, int final, const hdv_seq_t *si)
{
    pthread_mutex_lock(&m->lock);
    int sr = m->a_sr;
    pthread_mutex_unlock(&m->lock);
    double fr_s = (double)si->fps_den / si->fps_num;
    int64_t video_end_samples = (int64_t)llround(m->video_end * fr_s * sr);
    for (;;) {
        pthread_mutex_lock(&m->lock);
        if (m->aq_n == 0 || (!final && cam_end != NOPTS && m->aq[0].cam >= cam_end)) {
            pthread_mutex_unlock(&m->lock);
            break;
        }
        aframe_t a = m->aq[0];
        memmove(m->aq, m->aq + 1, (size_t)(--m->aq_n) * sizeof(*m->aq));
        pthread_mutex_unlock(&m->lock);
        if (!m->ast || !sr) {
            free(a.data);
            continue;
        }
        int64_t t;
        if (m->anchor_valid)
            t = (int64_t)llround((m->anchor_out * fr_s + (a.cam - m->anchor_cam) / 90000.0) * sr);
        else
            t = m->a_pos;
        if (final && t >= video_end_samples) {
            free(a.data);
            continue;                /* past the end of the video */
        }
        int64_t d = t - m->a_pos;
        if (m->audio_started && llabs(d) > 2LL * sr)
            d = 0;                   /* a clock that makes no sense here: just go on */
        if (d < -576) {
            free(a.data);            /* before the video's start, or overlaps what is written */
            continue;
        }
        if (d >= 576)
            put_silence(m, (int)((d + 576) / 1152), sr, m->audio_started ? 0 : 2, si);
        int64_t a0 = m->a_pos;
        if (put_audio_frame(m, a.data, a.len, sr))
            mark_silenced(m, a0, sr, si);
        m->audio_started = 1;
        free(a.data);
    }
    /* the end: missing audio up to the end of the video is silence too (2 s at most) */
    if (final && m->ast && m->silence && m->audio_started && video_end_samples > m->a_pos &&
        video_end_samples - m->a_pos < 2LL * sr) {
        int n = (int)((video_end_samples - m->a_pos + 575) / 1152);
        if (m->a_pos + (int64_t)(n - 1) * 1152 + 576 >= video_end_samples)
            n--;                     /* not past it by more than half a frame */
        /* The stream ends with the audio behind the video (0.23 s seen at the end of a tape):
         * up to half a second is that, not an error. */
        put_silence(m, n, sr, sr / 2 / 1152, si);
    }
}

static void free_item(item_t *it)
{
    hdv_pics_free(&it->pics);
    for (int i = 0; i < it->job.nin; i++)
        av_frame_free(&it->job.in[i].f);
    free(it->job.in);
    if (it->job.slots)
        for (int k = 0; k < it->job.target; k++)
            av_frame_free(&it->job.slots[k]);
    free(it->job.slots);
    for (int i = 0; i < it->job.nout; i++)
        av_packet_free(&it->job.out[i]);
    free(it->job.out);
    free(it);
}

/* The GOP headers the encoder wrote count from 0: the tape's timecode instead (zeros where the camera
 * writes zeros). */
static void repair_timecode(const gop_tc_t *g, AVPacket *q, int64_t frame)
{
    for (int i = 0; i + 8 <= q->size && i < 512; i++) {
        uint8_t *d = q->data + i;
        if (d[0] || d[1] || d[2] != 1 || d[3] != 0xB8)
            continue;
        unsigned v = 1u << 12;          /* the marker bit */
        if (g->known && !g->zero) {
            int fps = g->tc.fps, drop = g->tc.flags & AV_TIMECODE_FLAG_DROPFRAME;
            int64_t day = 24LL * 3600 * fps, n = g->tc.start + frame - g->at;
            if (drop)
                day -= 24LL * 6 * 9 * 2 * (fps / 30);
            n = (n % day + day) % day;
            if (drop)
                n = av_timecode_adjust_ntsc_framenum2((int)n, fps);
            unsigned f = (unsigned)(n % fps), sec = (unsigned)(n / fps);
            v |= (drop ? 1u << 24 : 0) | (sec / 3600 % 24) << 19 | (sec / 60 % 60) << 13 | (sec % 60) << 6 | f;
        }
        d[4] = (uint8_t)(v >> 17);      /* 25 bits, then closed_gop, broken_link and 5 zeros */
        d[5] = (uint8_t)(v >> 9);
        d[6] = (uint8_t)(v >> 1);
        d[7] = (uint8_t)((v & 1) << 7 | (d[7] & 0x7F));
        return;
    }
}

/* An item into the transport stream: its packets as they came, or its pictures in their place. */
static void fix_item(hdvmux_t *m, item_t *it)
{
    if (!m->silence) {
        pthread_mutex_lock(&m->lock);
        int sr = m->a_sr, ch = m->a_ch, kbps = m->a_kbps;
        pthread_mutex_unlock(&m->lock);
        if (sr > 0 && make_silence(m, sr, ch, kbps) && hdv_tsfix_silence(m->fix, m->silence, (size_t)m->silence_len) < 0)
            set_error(m, MARVIN_ERR_NOMEM);
    }
    if (it->jump)
        hdv_tsfix_jump(m->fix);
    if (it->cam0 != NOPTS) {            /* (fix_silenced()) */
        m->anchor_cam = it->cam0;
        m->anchor_out = it->out_start;
        m->anchor_valid = 1;
    }
    int rc;
    if (it->out_start == 0 && hdv_tsfix_skip(m->fix, m->first_pkt, it->vpid, it->apid) < 0) {
        rc = -1;
    } else if (it->kind == ITEM_PASS && it->as_it_came) {
        rc = hdv_tsfix_pass(m->fix, it->end_pkt, it->vpid, it->apid);
    } else {
        int n = it->kind == ITEM_PASS ? it->pics.n : it->job.nout;
        hdv_tsfix_au_t *au = calloc((size_t)n + 1, sizeof(*au));
        /* without a time on the camera's clock: after what came before */
        int64_t cam0 = it->cam0 != NOPTS ? it->cam0 : m->anchor_valid ? m->anchor_cam +
                       (int64_t)llround((it->out_start - m->anchor_out) * m->dur) : 0;
        for (int i = 0; i < n && au; i++) {
            int64_t shown = i;
            if (it->kind == ITEM_PASS) {
                au[i].data = it->pics.p[i].data;
                au[i].len = it->pics.p[i].len;
                shown = it->pics.p[i].tr;
            } else {
                AVPacket *q = it->job.out[i];
                shown = q->pts;
                if (av_packet_make_writable(q) >= 0)
                    repair_timecode(it->tc.known ? &it->tc : &m->hdr_tc, q, it->out_start + shown);
                au[i].data = q->data;
                au[i].len = (size_t)q->size;
            }
            au[i].pts = cam0 + (int64_t)llround(shown * m->dur);
            au[i].dts = cam0 + (int64_t)llround((m->no_b ? i : i - 1) * m->dur);
        }
        rc = au ? hdv_tsfix_replace(m->fix, it->end_pkt, it->vpid, it->apid, au, n) : -1;
        free(au);
    }
    if (rc < 0)
        set_error(m, MARVIN_ERR_IO);
}

/* hdv_tsfix_cb_t: packets for the file. */
static int fix_write(void *user, const uint8_t *ts, size_t len)
{
    hdvmux_t *m = user;
    avio_write(m->fmt->pb, ts, (int)len);
    pthread_mutex_lock(&m->lock);
    m->st.bytes_written += len;
    pthread_mutex_unlock(&m->lock);
    return m->fmt->pb->error < 0 ? -1 : 0;
}

/* hdv_tsfix_cb_t: silence was put in. The frames it plays with are "with error". */
static void fix_silenced(void *user, int64_t pts, int n, int sr)
{
    hdvmux_t *m = user;
    if (!m->anchor_valid)
        return;
    int64_t d = (pts - m->anchor_cam) & ((1LL << 33) - 1);
    if (d >= 1LL << 32)
        d -= 1LL << 33;
    double at = m->anchor_out + d / m->dur;
    pthread_mutex_lock(&m->lock);
    m->st.audio_padded_samples += (uint64_t)n * 1152;
    uint64_t before = m->st.frames_error;
    pthread_mutex_unlock(&m->lock);
    mark_error(m, (int64_t)floor(at + 0.01), (int64_t)ceil(at + n * 1152.0 * 90000 / sr / m->dur - 0.01), EF_AUDIO);
    pthread_mutex_lock(&m->lock);
    m->frames_silenced += m->st.frames_error - before;
    pthread_mutex_unlock(&m->lock);
}

/* Writes the items at the head of the queue that are ready (final: waits for the repairs). */
static void drain(hdvmux_t *m, int final, const hdv_seq_t *si)
{
    while (m->head && get_error(m) == MARVIN_OK) {
        item_t *it = m->head;
        if (it->kind == ITEM_SPAN) {
            pthread_mutex_lock(&m->lock);
            if (final)
                while (!it->job.done && !m->abort_)
                    pthread_cond_wait(&m->dec_wake, &m->lock);
            int done = it->job.done;
            pthread_mutex_unlock(&m->lock);
            if (!done)
                return;
        }
        if (!m->header_written && !m->fix) {
            if (m->header_failed)
                return;
            /* AUX-V's timecode and date: a later GOP's where the first one's pack was lost */
            if (!final && m->aux_stream && (!m->tc_known || !m->rec_date[0]) && m->gops_seen < 5)
                return;
            /* wait for the audio's parameters a little, as a demuxer probes */
            double fr = (double)si->fps_num / si->fps_den;
            int64_t queued = m->frame_pos - it->out_start;
            pthread_mutex_lock(&m->lock);
            int have_audio = m->a_sr > 0, pmt_audio = m->pmt_audio;
            pthread_mutex_unlock(&m->lock);
            if (!have_audio && !final && queued < 2 * fr)
                return;
            /* 2 s of pictures and no usable audio frame, though the stream does not say it is
             * video-only: we prefer to fail fast rather than write the tape without sound (a
             * short capture that ends inside the 2 s keeps its pictures). */
            if (!have_audio && !final && pmt_audio != 0) {
                m->header_failed = 1;
                fail_on_purpose(m, MARVIN_SINK_FAIL_NO_AUDIO, "the HDV stream carries no audio "
                                "(none in the first 2 seconds)");
                return;
            }
            int hrc = write_header(m, si);
            if (hrc == -2) {
                m->header_failed = 1;
                fail_on_purpose(m, MARVIN_SINK_FAIL_AUDIO_ENCODER, "no MP2 encoder for the silence "
                                "that fills gaps in the audio");
                return;
            }
            if (hrc < 0) {
                m->header_failed = 1;
                set_error(m, MARVIN_ERR_IO);
                marvin_logf(MARVIN_LOG_ERROR, "sink_hdvmux: writing the file header failed\n");
                return;
            }
        }
        AVRational vtb = { si->fps_den, si->fps_num };
        if (m->fix && !(it->kind == ITEM_SPAN && it->job.failed)) {
            fix_item(m, it);
        } else if (it->kind == ITEM_PASS) {
            AVPacket *pkt = av_packet_alloc();
            for (int i = 0; i < it->pics.n && pkt; i++) {
                hdv_pic_t *p = &it->pics.p[i];
                if (av_new_packet(pkt, (int)p->len) < 0)
                    break;
                memcpy(pkt->data, p->data, p->len);
                pkt->pts = it->out_start + p->tr;
                pkt->dts = it->out_start + i - 1;
                pkt->duration = 1;
                pkt->flags = i == 0 ? AV_PKT_FLAG_KEY : 0;
                mux(m, pkt, m->vst, vtb);
                av_packet_unref(pkt);
            }
            av_packet_free(&pkt);
        } else if (!it->job.failed) {
            for (int i = 0; i < it->job.nout; i++) {
                AVPacket *q = it->job.out[i];
                q->pts += it->out_start;
                q->dts = it->out_start + i - 1;
                q->duration = 1;
                mux(m, q, m->vst, vtb);
            }
        } else {
            set_error(m, MARVIN_ERR_CODEC);
            marvin_logf(MARVIN_LOG_ERROR, "sink_hdvmux: %s: re-encoding damaged HDV pictures failed: the file ends "
                        "at frame %lld, %d frame(s) of the repair and everything after them are missing\n",
                        m->path, (long long)it->out_start, it->frames);
        }
        m->any_written = 1;
        m->video_end = it->out_start + it->frames;
        pthread_mutex_lock(&m->lock);
        m->st.frames_out += (uint64_t)it->frames;
        if (it->kind == ITEM_SPAN)
            m->st.frames_repeated += (uint64_t)it->job.repeated;
        pthread_mutex_unlock(&m->lock);
        if (it->kind == ITEM_SPAN)
            mark_error(m, it->out_start, it->out_start + it->frames, EF_VIDEO);

        /* audio up to the end of this item, through its clock */
        if (it->cam0 != NOPTS && !m->fix) {
            m->anchor_cam = it->cam0;
            m->anchor_out = it->out_start;
            m->anchor_valid = 1;
        }
        int64_t cam_end = NOPTS;
        if (m->anchor_valid)
            cam_end = m->anchor_cam + (int64_t)llround((m->video_end - m->anchor_out) * m->dur);
        if (!m->fix)
            drain_audio(m, cam_end, 0, si);

        m->head = it->next;
        if (!m->head)
            m->tail = NULL;
        m->pend_bytes -= it->bytes;
        pthread_mutex_lock(&m->lock);
        m->pend_shared = m->pend_bytes;
        pthread_mutex_unlock(&m->lock);
        free_item(it);
    }
}

static void enqueue(hdvmux_t *m, item_t *it)
{
    it->next = NULL;
    if (m->tail)
        m->tail->next = it;
    else
        m->head = it;
    m->tail = it;
    m->pend_bytes += it->bytes;
    pthread_mutex_lock(&m->lock);
    m->pend_shared = m->pend_bytes;
    pthread_mutex_unlock(&m->lock);
    if (m->pend_bytes > m->pend_limit)
        behind(m, "writing the file behind a repair");
}

/* --------------------------------------------------------------- spans -- */

static int sframe_push(job_t *j, AVFrame *f, int64_t pts, int64_t slot)
{
    if (j->nin == j->capin) {
        int cap = j->capin ? j->capin * 2 : 64;
        sframe_t *n = realloc(j->in, (size_t)cap * sizeof(*n));
        if (!n)
            return -1;
        j->in = n;
        j->capin = cap;
    }
    j->in[j->nin++] = (sframe_t){ f, pts, slot };
    return 0;
}

/* Ends the repair being collected and hands it to a worker. next_cam: the camera time at which the
 * next whole GOP's first frame is shown (NOPTS: none, or unknown). The leading B frames of that GOP,
 * if the span takes them, are in the span already with their slot relative to `target`. */
static void span_close(hdvmux_t *m, int64_t next_cam, const hdv_seq_t *si)
{
    item_t *it = m->span;
    if (!it)
        return;
    m->span = NULL;
    job_t *j = &it->job;
    double fps = (double)si->fps_num / si->fps_den;
    int npics = (int)it->bytes;   /* (the pictures, counted in bytes while collecting) */
    it->bytes = 0;
    int collected = j->nin;       /* frames counted in frames_held */

    /* where the span starts on the camera clock: where the file has got to, or (at the start
     * of a file) its earliest picture */
    int64_t origin = it->cam0;
    if (origin == NOPTS)
        for (int i = 0; i < j->nin; i++)
            if (j->in[i].slot == NOPTS && j->in[i].pts != NOPTS && (origin == NOPTS || j->in[i].pts < origin))
                origin = j->in[i].pts;
    /* its length: up to the next good GOP if the clock says so plausibly, else its pictures,
     * or up to its latest picture */
    int target = npics;
    if (origin != NOPTS && next_cam != NOPTS) {
        int64_t t = llround((next_cam - origin) / m->dur);
        if (t >= npics / 2 && t <= npics + (int64_t)ceil(fps))
            target = (int)t;
    } else if (origin != NOPTS) {
        int64_t last = NOPTS;
        for (int i = 0; i < j->nin; i++)
            if (j->in[i].slot == NOPTS && j->in[i].pts != NOPTS && (last == NOPTS || j->in[i].pts > last))
                last = j->in[i].pts;
        if (last != NOPTS) {
            int64_t t = llround((last - origin) / m->dur) + 1;
            if (t > target && t <= npics + (int64_t)ceil(fps))
                target = (int)t;
        }
    }
    int lead = 0;
    for (int i = 0; i < j->nin; i++)
        if (j->in[i].slot != NOPTS)
            lead++;
    int total = target + lead;

    /* each frame where its picture's time puts it; a frame without one after the one before */
    j->slots = calloc((size_t)total + 1, sizeof(*j->slots));
    if (!j->slots) {
        pthread_mutex_lock(&m->lock);
        j->failed = j->done = 1;
        pthread_mutex_unlock(&m->lock);
        total = 0;
    }
    int cursor = 0;
    for (int i = 0; i < j->nin && j->slots; i++) {
        int64_t s = j->in[i].slot;
        if (s != NOPTS)
            s += target;                      /* a leading B of the next GOP */
        else if (origin != NOPTS && j->in[i].pts != NOPTS) {
            s = llround((j->in[i].pts - origin) / m->dur);
            if (s < 0 || s >= target)
                s = NOPTS;
        }
        if (s == NOPTS)
            s = cursor;
        if (s >= 0 && s < total && !j->slots[s]) {
            j->slots[s] = j->in[i].f;
            j->in[i].f = NULL;
            cursor = (int)s + 1;
        }
        av_frame_free(&j->in[i].f);
    }
    free(j->in);
    j->in = NULL;
    j->nin = j->capin = 0;
    /* frames nothing landed on (pictures lost): the one before, or at the start the first */
    AVFrame *last = NULL;
    int repeated = 0, first = -1;
    for (int k = 0; k < total; k++) {
        if (j->slots[k]) {
            last = j->slots[k];
            if (first < 0)
                first = k;
        } else if (last) {
            j->slots[k] = av_frame_clone(last);
            repeated++;
        }
    }
    for (int k = 0; k < first; k++) {
        j->slots[k] = av_frame_clone(j->slots[first]);
        repeated++;
    }
    for (int k = 0; k < total; k++) {
        if (!j->slots[k]) {
            j->slots[k] = black_frame(si);    /* nothing decoded at all */
            repeated++;
            if (!j->slots[k]) {
                pthread_mutex_lock(&m->lock);
                j->failed = 1;
                pthread_mutex_unlock(&m->lock);
                for (int q = 0; q < total; q++)
                    av_frame_free(&j->slots[q]);
                total = 0;
                break;
            }
        }
    }
    j->target = total;
    j->repeated = repeated;
    j->seq = *si;
    j->gop_len = m->gop_len;
    j->no_b = m->no_b;
    it->tc = m->hdr_tc;
    it->out_start = m->frame_pos;
    it->frames = total;
    it->cam0 = origin;
    m->frame_pos += total;
    m->last_cam_end = origin != NOPTS ? origin + (int64_t)llround(total * m->dur) : NOPTS;
    m->spans++;
    m->pics_reencoded += (uint64_t)npics + (uint64_t)lead;
    marvin_logf(MARVIN_LOG_INFO, "sink_hdvmux: re-encoding %d picture(s) as %d frame(s) at frame %lld "
                "(%d repeated for lost pictures)\n", npics + lead, total, (long long)it->out_start,
                repeated);
    enqueue(m, it);
    pthread_mutex_lock(&m->lock);
    m->frames_held -= collected;  /* they are the job's slots now (or gone) */
    if (j->done) {
        /* nothing to encode */
    } else if (m->jq_n < (int)(sizeof(m->jq) / sizeof(m->jq[0]))) {
        m->jq[m->jq_n++] = it;
        m->frames_held += total;
        pthread_cond_signal(&m->enc_wake);
    } else {
        j->failed = j->done = 1;
    }
    int held = m->frames_held;
    pthread_mutex_unlock(&m->lock);
    if (held > MAX_HELD_SECONDS * (double)si->fps_num / si->fps_den)
        behind(m, "repairing damaged pictures");
}

/* The packets of g, and of what is in front of it, belong to it. */
static void item_packets(item_t *it, const hdv_gop_t *g)
{
    it->end_pkt = g->end_pkt;
    it->vpid = g->vpid;
    it->apid = g->apid;
}

static item_t *span_new(hdvmux_t *m)
{
    item_t *it = calloc(1, sizeof(*it));
    if (!it)
        return NULL;
    it->kind = ITEM_SPAN;
    it->cam0 = m->last_cam_end;   /* where it starts on the camera clock (NOPTS: unknown yet) */
    return it;
}

/* Moves the decoded frames of g into the open span. drop_lead: its leading B pictures have no
 * reference here (the first GOP of a file): left out. */
static void span_add(hdvmux_t *m, hdv_gop_t *g, int drop_lead)
{
    job_t *j = &m->span->job;
    hdv_pics_t *p = &g->pics;
    item_packets(m->span, g);
    int lead = drop_lead && p->n && p->p[0].type == 1 ? p->p[0].tr : 0;
    int64_t end = NOPTS;
    int added = 0;
    for (int i = 0; i < p->n; i++) {
        if (i > 0 && p->p[i].type == 3 && p->p[i].tr < lead) {
            av_frame_free(&g->frames[i]);
            continue;
        }
        if (g->frames[i]) {
            if (sframe_push(j, g->frames[i], p->p[i].pts, NOPTS) == 0) {
                g->frames[i] = NULL;
                added++;
            } else
                av_frame_free(&g->frames[i]);
        }
        m->span->bytes++;             /* pictures, until span_close() */
        if (p->p[i].pts != NOPTS && (end == NOPTS || p->p[i].pts + (int64_t)llround(m->dur) > end))
            end = p->p[i].pts + (int64_t)llround(m->dur);
    }
    /* where the camera clock has got to: the latest picture's time, else the pictures counted */
    if (end != NOPTS && (m->last_cam_end == NOPTS || end > m->last_cam_end))
        m->last_cam_end = end;
    else if (m->last_cam_end != NOPTS)
        m->last_cam_end += (int64_t)llround(p->n * m->dur);
    pthread_mutex_lock(&m->lock);
    m->frames_held += added;
    pthread_mutex_unlock(&m->lock);
}

/* --------------------------------------------------------------- GOPs --- */

/* Drops the leading B pictures of a GOP (first `lead` in display order) and makes it closed. */
static void gop_drop_lead(hdv_pics_t *g, int lead)
{
    int w = 0;
    for (int i = 0; i < g->n; i++) {
        hdv_pic_t *p = &g->p[i];
        if (p->type == 3 && p->tr < lead && i > 0) {
            free(p->data);
            continue;
        }
        p->tr -= lead;
        uint8_t *h = p->data + p->pic_off;
        h[4] = (uint8_t)(p->tr >> 2);
        h[5] = (uint8_t)((h[5] & 0x3F) | ((p->tr & 3) << 6));
        if (p->gop_off >= 0)
            p->data[p->gop_off + 7] = (uint8_t)((p->data[p->gop_off + 7] | 0x40) & ~0x20);
        g->p[w++] = *p;
    }
    g->n = w;
}

/* The timecode for the timecode track, of the first good GOP: AUX-V's, else the GOP header's; both are
 * that of the GOP's first picture in display order, of which `drop` are left out. The GOP goes to
 * frame_pos. Zeros in every header are what a camera without timecode there writes
 * (hdv_gop_time_nonzero()). And the recording date. */
static void take_timecode(hdvmux_t *m, const hdv_gop_t *g, const hdv_pic_t *p, int drop)
{
    const hdv_auxv_t *x = g->has_aux ? &g->aux : NULL;
    if (!m->rec_date[0] && x && x->date_valid && x->time_valid)
        snprintf(m->rec_date, sizeof(m->rec_date), "%04d-%02d-%02d %02d:%02d:%02d", x->year % 10000, x->month % 100,
                 x->day % 100, x->hour % 100, x->minute % 100, x->second % 100);
    if (m->tc_known)
        return;
    if (x && x->tc_valid) {
        m->tc_drop = x->drop_frame;
        m->tc_h = x->hours;
        m->tc_m = x->minutes;
        m->tc_s = x->seconds;
        m->tc_f = x->frames;
        m->tc_known = 1;
    } else if (p->gop_off >= 0 && (size_t)p->gop_off + 8 <= p->len) {
        const uint8_t *t = p->data + p->gop_off + 4;
        m->tc_drop = t[0] >> 7;
        m->tc_h = (t[0] >> 2) & 31;
        m->tc_m = (t[0] & 3) << 4 | t[1] >> 4;
        m->tc_s = (t[1] & 7) << 3 | t[2] >> 5;
        m->tc_f = (t[2] & 31) << 1 | t[3] >> 7;
        m->tc_known = m->tc_h || m->tc_m || m->tc_s || m->tc_f;
    }
    m->tc_back = m->frame_pos - drop;
}

/* Transport stream: the timecode in the GOP header of a whole GOP whose first picture in display
 * order is frame `at`, to go on with in the headers of a repair (repair_timecode()). */
static void header_timecode(hdvmux_t *m, const hdv_pic_t *p, int64_t at, const hdv_seq_t *si)
{
    if (p->gop_off < 0 || (size_t)p->gop_off + 8 > p->len)
        return;
    const uint8_t *t = p->data + p->gop_off + 4;
    int hh = (t[0] >> 2) & 31, mm = (t[0] & 3) << 4 | t[1] >> 4, ss = (t[1] & 7) << 3 | t[2] >> 5,
        ff = (t[2] & 31) << 1 | t[3] >> 7;
    AVRational rate = { si->fps_num, si->fps_den };
    m->hdr_tc.zero = !(hh || mm || ss || ff);
    m->hdr_tc.known = hh < 24 && mm < 60 && ss < 60 &&
                      av_timecode_init_from_components(&m->hdr_tc.tc, rate, (t[0] >> 7) && si->fps_den == 1001 ?
                                                       AV_TIMECODE_FLAG_DROPFRAME : 0, hh, mm, ss, ff, NULL) >= 0;
    m->hdr_tc.at = at;
}

/* A GOP whose frames are all back from the decoder: passed through, or repaired. */
static void gop_decide(hdvmux_t *m, hdv_gop_t *g)
{
    hdv_pics_t *gp = &g->pics;
    const hdv_seq_t *si = &g->seq;
    m->dur = 90000.0 * si->fps_den / si->fps_num;
    double fps = (double)si->fps_num / si->fps_den;
    int first_of_file = m->gops_seen++ == 0;
    if (first_of_file)
        m->first_pkt = gp->p[0].pkt;
    m->aux_stream |= g->aux_stream;

    /* whole? an I picture first, temporal_references 0..n-1, decodable in this order, no
     * packet lost */
    int valid = si->valid && gp->p[0].type == 1;
    unsigned char seen[HDV_MAX_GOP_PICS + 1];
    memset(seen, 0, sizeof(seen));
    for (int i = 0; i < gp->n && valid; i++) {
        const hdv_pic_t *p = &gp->p[i];
        /* (the end of a capture may cut the last GOP: pictures after these are missing, no damage) */
        int cut = m->fix && g->last && p->tr >= gp->n && p->tr <= HDV_MAX_GOP_PICS;
        if (p->damaged || p->type < 1 || p->type > 3 || (p->tr >= gp->n && !cut) || seen[p->tr] ||
            p->tr < i - 1 || (i > 0 && p->type == 1))
            valid = 0;
        else
            seen[p->tr] = 1;
    }
    int lead = valid ? gp->p[0].tr : 0;
    if (valid && !m->gop_len)
        m->gop_len = gp->n;
    int closed = gp->p[0].gop_off >= 0 && gp->p[0].closed_gop;
    int64_t cam = valid && gp->p[0].pts != NOPTS ? gp->p[0].pts - (int64_t)llround(lead * m->dur) : NOPTS;

    /* the clock against where the file has got to: pictures missing in front (a dropout that
     * took whole GOPs), or a jump (another recording; normally a new file anyway) */
    int gap = 0, jump = 0;
    if (valid && cam != NOPTS && m->last_cam_end != NOPTS) {
        double d = (cam - m->last_cam_end) / m->dur;
        if (d > 0.5 && d <= fps + 0.5)
            gap = !m->span;   /* an open span takes up the gap (frames repeated) anyway */
        else if (d > fps + 0.5 || d < -0.5)
            jump = 1;
    }
    /* the leading B pictures refer to a picture this file does not have: they will be left out,
     * and the decoder (which had nothing before them, or another recording) is not asked about them */
    int no_ref = first_of_file || jump;
    if (m->fix && gp->p[0].pts != NOPTS && gp->p[0].dts != NOPTS && valid && gp->p[0].tr == 0 && gp->n > 1)
        m->no_b = ((gp->p[0].pts - gp->p[0].dts) & ((1LL << 33) - 1)) == 0;

    /* what the decoder says: every picture back, none concealed */
    int dec_bad = g->dec_error;
    for (int i = 0; i < gp->n && !dec_bad; i++) {
        int skip = no_ref && i > 0 && gp->p[i].type == 3 && gp->p[0].type == 1 && gp->p[i].tr < gp->p[0].tr;
        if (!skip && !hdv_pic_ok(g, i))
            dec_bad = 1;
    }

    /* A repair handed over in parts ended right in front of this GOP: the leading B pictures refer to
     * its last picture, so they are a repair of their own. */
    if (valid && !no_ref && !gap && !dec_bad && !m->prev_pass_ok && !m->span && lead > 0 && !closed) {
        if (!(m->span = span_new(m))) {
            set_error(m, MARVIN_ERR_NOMEM);
            return;
        }
        item_packets(m->span, g);
        m->span->end_pkt = gp->p[0].pkt;    /* (it has no packets of its own) */
    }

    {
        /* the --debug log: each GOP, its pictures in decode order (type, temporal_reference,
         * ! damaged, ? no PTS, - not decoded) */
        char t[HDV_MAX_GOP_PICS * 7 + 1];
        size_t tl = 0;
        for (int i = 0; i < gp->n && tl + 8 < sizeof(t); i++)
            tl += (size_t)snprintf(t + tl, sizeof(t) - tl, " %c%d%s%s%s", " IPB????"[gp->p[i].type & 7],
                                   gp->p[i].tr, gp->p[i].damaged ? "!" : "",
                                   gp->p[i].pts == NOPTS ? "?" : "", g->frames[i] ? "" : "-");
        t[tl] = 0;
        marvin_logf(MARVIN_LOG_DEBUG, "sink_hdvmux: GOP %d at frame %lld:%s%s%s%s%s%s\n", m->gops_seen,
                    (long long)m->frame_pos, t, valid ? "" : " (damaged)", dec_bad ? " (decoder)" : "",
                    gap ? " (pictures missing before)" : "", jump ? " (clock jump)" : "",
                    closed ? " (closed)" : "");
    }

    if (!valid || gap || dec_bad) {
        if (!m->span) {
            m->span = span_new(m);
            if (!m->span) {
                set_error(m, MARVIN_ERR_NOMEM);
                return;
            }
        }
        span_add(m, g, no_ref);
        m->prev_pass_ok = 0;
        /* a long run of damage goes to the workers in parts */
        if ((int64_t)m->span->bytes >= (int64_t)(SPAN_MAX_SECONDS * fps))
            span_close(m, NOPTS, si);
        return;
    }

    int drop = 0;
    if (m->span) {
        if (!jump && lead > 0 && !closed) {
            /* the leading B frames go into the repair: they refer to its last picture */
            for (int i = 1; i < gp->n; i++)
                if (gp->p[i].type == 3 && gp->p[i].tr < lead && g->frames[i]) {
                    if (sframe_push(&m->span->job, g->frames[i], gp->p[i].pts, gp->p[i].tr) == 0) {
                        g->frames[i] = NULL;
                        pthread_mutex_lock(&m->lock);
                        m->frames_held++;
                        pthread_mutex_unlock(&m->lock);
                    }
                }
            span_close(m, cam, si);
            drop = lead;
            m->span_took_lead = 1;
        } else {
            span_close(m, jump ? NOPTS : cam, si);
            if (lead > 0 && !closed)
                drop = lead;
        }
    } else if (no_ref && lead > 0 && !closed && !m->fix) {
        drop = lead;
    }
    if (drop) {
        gop_drop_lead(gp, drop);
        if (!m->span_took_lead)
            m->pics_dropped += (uint64_t)drop;
    }
    m->span_took_lead = 0;
    take_timecode(m, g, &gp->p[0], drop);

    item_t *it = calloc(1, sizeof(*it));
    if (!it) {
        set_error(m, MARVIN_ERR_NOMEM);
        return;
    }
    it->kind = ITEM_PASS;
    it->pics = *gp;
    memset(gp, 0, sizeof(*gp));
    it->frames = it->pics.n;
    it->out_start = m->frame_pos;
    it->cam0 = cam != NOPTS ? cam + (int64_t)llround(drop * m->dur) : NOPTS;
    it->bytes = hdv_pics_bytes(&it->pics);
    if (m->fix) {
        item_packets(it, g);
        it->jump = jump;
        it->as_it_came = !drop && it->pics.p[0].pes_start && g->end_exact;
        header_timecode(m, &it->pics.p[0], it->out_start - drop, si);
        if (it->as_it_came)
            hdv_pics_free(&it->pics);   /* hdv_tsfix has the packets */
    }
    m->frame_pos += it->frames;
    m->last_cam_end = it->cam0 != NOPTS ? it->cam0 + (int64_t)llround(it->frames * m->dur) : NOPTS;
    m->prev_pass_ok = 1;
    enqueue(m, it);
}

/* ------------------------------------------------------- decode thread -- */

/* Decides the GOPs the decoder has given back all frames of, and writes what is ready. */
static void decide_ready(hdvmux_t *m)
{
    hdv_gop_t *g;
    while ((g = hdv_decoder_ready(m->dec)) != NULL) {
        gop_decide(m, g);
        drain(m, 0, &g->seq);
        hdv_gop_free(g);
    }
}

/* The decode thread: decodes every GOP (the check), decides, hands repairs to the workers and
 * writes the file in order. */
static void *dec_main(void *arg)
{
    hdvmux_t *m = arg;
    hdv_seq_t last_seq;
    memset(&last_seq, 0, sizeof(last_seq));
    int ended = 0;
    item_t *blocked = NULL;
    while (!ended) {
        pthread_mutex_lock(&m->lock);
        while (!m->gq_head && !m->abort_ && m->st.last_error == MARVIN_OK) {
            /* a repair done (the item at the head may be ready now) also wakes it */
            int ready = m->head && m->head != blocked && m->head->kind == ITEM_SPAN && m->head->job.done;
            if (ready)
                break;
            pthread_cond_wait(&m->dec_wake, &m->lock);
        }
        hdv_gop_t *g = m->gq_head;
        if (g) {
            m->gq_head = g->next;
            if (!m->gq_head)
                m->gq_tail = NULL;
            m->gq_bytes -= g->bytes;
        }
        int stop = m->abort_ || m->st.last_error != MARVIN_OK;
        pthread_mutex_unlock(&m->lock);
        if (stop) {
            hdv_gop_free(g);
            break;
        }
        if (!g) {
            if (last_seq.valid)
                drain(m, 0, &last_seq);
            blocked = m->head;    /* still there: it waits for something else (the header) */
            continue;
        }
        blocked = NULL;
        if (g->eof) {
            /* the end: the decoder's last frames, the last GOP, the last repair, everything out */
            if (m->dec) {
                hdv_decoder_flush(m->dec);
                decide_ready(m);
            }
            if (last_seq.valid) {
                span_close(m, NOPTS, &last_seq);
                pthread_mutex_lock(&m->lock);
                m->dec_done = 1;
                pthread_cond_broadcast(&m->enc_wake);
                pthread_mutex_unlock(&m->lock);
                drain(m, 1, &last_seq);
                if (get_error(m) == MARVIN_OK && !m->fix)
                    drain_audio(m, NOPTS, 1, &last_seq);
                if (get_error(m) == MARVIN_OK && m->fix && hdv_tsfix_finish(m->fix) < 0)
                    set_error(m, MARVIN_ERR_IO);
            }
            hdv_gop_free(g);
            ended = 1;
            break;
        }
        last_seq = g->seq;
        if (!m->dec && !(m->dec = hdv_decoder_create(2))) {
            marvin_logf(MARVIN_LOG_ERROR, "sink_hdvmux: the MPEG-2 decoder does not open\n");
            set_error(m, MARVIN_ERR_CODEC);
            hdv_gop_free(g);
            break;
        }
        hdv_decoder_feed(m->dec, g);
        decide_ready(m);
        drain(m, 0, &last_seq);
    }
    pthread_mutex_lock(&m->lock);
    m->dec_done = 1;
    pthread_cond_broadcast(&m->enc_wake);
    pthread_mutex_unlock(&m->lock);
    return NULL;
}

/* ------------------------------------- writer thread: what stage 1 gives -- */

/* A GOP (or the end marker) for the decode thread. */
static void queue_gop(hdvmux_t *m, hdv_gop_t *g)
{
    pthread_mutex_lock(&m->lock);
    if (m->gq_tail)
        m->gq_tail->next = g;
    else
        m->gq_head = g;
    m->gq_tail = g;
    m->gq_bytes += g->bytes;
    size_t waiting = m->gq_bytes;
    pthread_cond_signal(&m->dec_wake);
    pthread_mutex_unlock(&m->lock);
    if (waiting > GQ_LIMIT)
        behind(m, "checking the HDV pictures (decoding)");
}

static void on_gop(void *user, hdv_gop_t *g)
{
    g->next = NULL;
    queue_gop(user, g);
}

/* An audio frame for the muxer (the decode thread). The first one sets the stream's parameters;
 * a frame of other parameters is left out. */
static void on_audio(void *user, const uint8_t *d, int len, int64_t cam, int sr, int ch, int kbps)
{
    hdvmux_t *m = user;
    uint8_t *c = m->fix ? NULL : malloc((size_t)len);     /* (hdv_tsfix takes care of the audio) */
    if (!c && !m->fix)
        return;
    if (c)
        memcpy(c, d, (size_t)len);
    pthread_mutex_lock(&m->lock);
    if (!m->a_sr) {
        m->a_sr = sr;
        m->a_ch = ch;
        m->a_kbps = kbps;
    }
    if (c && sr == m->a_sr && ch == m->a_ch && m->aq_n == m->aq_cap) {
        int cap = m->aq_cap ? m->aq_cap * 2 : 64;
        aframe_t *q = realloc(m->aq, (size_t)cap * sizeof(*q));
        if (q) {
            m->aq = q;
            m->aq_cap = cap;
        }
    }
    if (c && sr == m->a_sr && ch == m->a_ch && m->aq_n < m->aq_cap) {
        m->aq[m->aq_n++] = (aframe_t){ c, len, cam };
        c = NULL;
    }
    pthread_mutex_unlock(&m->lock);
    free(c);
}

static void on_error(void *user, marvin_status_t err)
{
    set_error(user, err);
}

/* --------------------------------------------------------------- sink --- */

static marvin_status_t hdvmux_open(marvin_sink_t *s, const char *path, const marvin_sink_params_t *params)
{
    hdvmux_t *m = s->priv;
    m->params = *params;
    if (strlen(path) >= sizeof(m->path))
        return MARVIN_ERR_ARG;
    snprintf(m->path, sizeof(m->path), "%s", path);
    /* MOV: no movflags (fragmenting), so the moov index is written only at close (about 11 GB
     * an hour of HDV). A capture that ends uncleanly (kill, power loss, pulled drive, ENOSPC at
     * the trailer) leaves an mdat that no player can open; MKV stays readable. */
    const char *muxer = m->format == MARVIN_FMT_HDV_MOV ? "mov" : "matroska";
    if (m->format == MARVIN_FMT_HDV_TS_REPAIR)
        m->fmt = avformat_alloc_context();      /* no muxer: only its file is used */
    else
        avformat_alloc_output_context2(&m->fmt, NULL, muxer, path);
    if (!m->fmt)
        return MARVIN_ERR_CODEC;
    int rc;
    uint64_t budget = marvin_sink_fault_budget();
    if (budget != UINT64_MAX) {
        rc = marvin_sink_fault_avio_open(&m->fmt->pb, path, budget);
        m->fault_io = rc >= 0;
    } else {
        rc = avio_open(&m->fmt->pb, path, AVIO_FLAG_WRITE);
    }
    if (rc < 0)
        return MARVIN_ERR_IO;
    m->file_created = 1;
    if (m->format == MARVIN_FMT_HDV_TS_REPAIR) {
        hdv_tsfix_cb_t fcb = { fix_write, fix_silenced, m };
        if (!(m->fix = hdv_tsfix_create(&fcb)))
            return MARVIN_ERR_NOMEM;
    }
    hdv_demux_cb_t cb = { on_gop, on_audio, on_error, m };
    m->dmx = hdv_demux_create(&cb, params->interlaced ? params->top_field_first != 0 : -1);
    if (!m->dmx)
        return MARVIN_ERR_NOMEM;

    /* the decode thread (it decodes every GOP with 2 slice threads), and the encoders: about
     * one per two further cores, each with slice threads of its own */
    int cpus = av_cpu_count();
    m->nthr = cpus >= 8 ? 3 : cpus >= 4 ? 2 : 1;
    m->enc_threads = cpus / m->nthr > 1 ? cpus / m->nthr : 1;
    if (marvin_thread_create_normal(&m->dec_thr, dec_main, m) != 0)
        return MARVIN_ERR_NOMEM;
    m->dec_started = 1;
    for (int i = 0; i < m->nthr; i++) {
        if (marvin_thread_create_normal(&m->thr[i], worker_main, m) != 0) {
            m->nthr = i;
            break;
        }
    }
    if (m->nthr == 0)
        return MARVIN_ERR_NOMEM;
    return MARVIN_OK;
}

static marvin_status_t hdvmux_write_unit(marvin_sink_t *s, const uint8_t *data, size_t len)
{
    hdvmux_t *m = s->priv;
    marvin_status_t e = get_error(m);
    if (e != MARVIN_OK)
        return e;
    if (m->fix && hdv_tsfix_push(m->fix, data, len) < 0) {
        set_error(m, MARVIN_ERR_NOMEM);
        return MARVIN_ERR_NOMEM;
    }
    hdv_demux_feed(m->dmx, data, len);
    int pmt_audio = hdv_demux_pmt_audio(m->dmx);
    pthread_mutex_lock(&m->lock);
    m->pmt_audio = pmt_audio;
    m->st.units_written++;
    e = m->st.last_error;
    pthread_mutex_unlock(&m->lock);
    return e;
}

static void stop_threads(hdvmux_t *m, int abort_now)
{
    pthread_mutex_lock(&m->lock);
    if (abort_now)
        m->abort_ = 1;
    pthread_cond_broadcast(&m->dec_wake);
    pthread_cond_broadcast(&m->enc_wake);
    pthread_mutex_unlock(&m->lock);
    if (m->dec_started)
        pthread_join(m->dec_thr, NULL);
    m->dec_started = 0;
    pthread_mutex_lock(&m->lock);
    m->dec_done = 1;
    if (abort_now || m->st.last_error != MARVIN_OK)
        m->abort_ = 1;
    pthread_cond_broadcast(&m->enc_wake);
    pthread_mutex_unlock(&m->lock);
    for (int i = 0; i < m->nthr; i++)
        pthread_join(m->thr[i], NULL);
    m->nthr = 0;
}

static marvin_status_t hdvmux_close(marvin_sink_t *s)
{
    hdvmux_t *m = s->priv;
    if (m->fmt && get_error(m) == MARVIN_OK && m->dec_started) {
        /* the end of the stream: the last PES, picture and GOP, then the decode thread writes
         * everything out and ends */
        hdv_demux_flush(m->dmx);
        hdv_gop_t *eof = calloc(1, sizeof(*eof));
        if (eof) {
            eof->eof = 1;
            queue_gop(m, eof);
            stop_threads(m, 0);
        } else {
            set_error(m, MARVIN_ERR_NOMEM);
            stop_threads(m, 1);
        }
    } else {
        stop_threads(m, 1);
    }

    if (m->fmt) {
        int whole = m->header_written && av_write_trailer(m->fmt) >= 0;
        if (m->header_written && !whole)
            set_error(m, MARVIN_ERR_IO);
        /* the size with the trailer (the MOV moov, the MKV cues) and the tail still buffered */
        if (m->fmt->pb) {
            avio_flush(m->fmt->pb);
            uint64_t b = (uint64_t)avio_tell(m->fmt->pb);
            pthread_mutex_lock(&m->lock);
            if (b > m->st.bytes_written)
                m->st.bytes_written = b;
            pthread_mutex_unlock(&m->lock);
        }
        if (m->fault_io) {
            if (marvin_sink_fault_avio_close(&m->fmt->pb) < 0) {
                set_error(m, MARVIN_ERR_IO);
                whole = 0;
            }
        } else if (m->fmt->pb && avio_closep(&m->fmt->pb) < 0) {
            set_error(m, MARVIN_ERR_IO);
            whole = 0;
        }
        avformat_free_context(m->fmt);
        if (m->format == MARVIN_FMT_HDV_MOV && m->any_written && whole) {
            /* so that VLC can seek in it; without it the file is still whole. Also after an error that
             * ended the capture early (a repair that failed): the file is good up to there. */
            long long added = mov_add_rap_group(m->path);
            if (added > 0)
                m->st.bytes_written += (uint64_t)added;
            else if (added < 0)
                marvin_logf(MARVIN_LOG_WARN, "sink_hdvmux: %s: could not add the random access points, "
                                       "seeking may be slow in some players\n", m->path);
        }
        if (!m->any_written && m->file_created) {
            marvin_logf(MARVIN_LOG_WARN, "sink_hdvmux: no HDV pictures captured, leaving no output file\n");
            marvin_fs_remove(m->path);
        }
    }
    if (m->spans || m->frames_silenced)
        marvin_logf(MARVIN_LOG_INFO, "sink_hdvmux: %s: %llu repair(s), %llu picture(s) re-encoded, "
                               "%llu frame(s) repeated for lost pictures, %llu frame(s) with audio "
                               "silenced, %llu leading B picture(s) without their reference dropped\n",
                    m->path, (unsigned long long)m->spans, (unsigned long long)m->pics_reencoded,
                    (unsigned long long)m->st.frames_repeated, (unsigned long long)m->frames_silenced,
                    (unsigned long long)m->pics_dropped);
    marvin_status_t rc = m->st.last_error;
    if (s->final_status)
        *s->final_status = m->st;
    while (m->head) {
        item_t *it = m->head;
        m->head = it->next;
        free_item(it);
    }
    if (m->span)
        free_item(m->span);
    while (m->gq_head) {
        hdv_gop_t *g = m->gq_head;
        m->gq_head = g->next;
        hdv_gop_free(g);
    }
    hdv_decoder_free(m->dec);
    hdv_demux_free(m->dmx);
    hdv_tsfix_free(m->fix);
    for (int i = 0; i < m->aq_n; i++)
        free(m->aq[i].data);
    free(m->aq);
    free(m->eflag);
    free(m->silence);
    avcodec_free_context(&m->adec);
    av_frame_free(&m->aframe);
    pthread_mutex_destroy(&m->lock);
    pthread_cond_destroy(&m->dec_wake);
    pthread_cond_destroy(&m->enc_wake);
    free(m);
    free(s);
    return rc;
}

static void hdvmux_get_status(marvin_sink_t *s, marvin_sink_status_t *out)
{
    hdvmux_t *m = s->priv;
    pthread_mutex_lock(&m->lock);
    *out = m->st;
    /* the frames of repairs not encoded yet too, at about HDV's size of a frame */
    out->bytes_queued = (uint64_t)m->gq_bytes + m->pend_shared + (uint64_t)(m->frames_held > 0 ? m->frames_held : 0) * 100000;
    pthread_mutex_unlock(&m->lock);
}

marvin_sink_t *sink_hdvmux_create(marvin_format_t format)
{
    if (!marvin_fmt_hdv_repairs(format))
        return NULL;
    marvin_sink_t *s = calloc(1, sizeof(*s));
    hdvmux_t *m = calloc(1, sizeof(*m));
    if (!s || !m) {
        free(s);
        free(m);
        return NULL;
    }
    m->format = format;
    m->last_cam_end = NOPTS;
    m->dur = 3600;
    m->pend_limit = PEND_LIMIT;
    m->pmt_audio = -1;
    pthread_mutex_init(&m->lock, NULL);
    pthread_cond_init(&m->dec_wake, NULL);
    pthread_cond_init(&m->enc_wake, NULL);
    s->priv = m;
    s->open = hdvmux_open;
    s->write_unit = hdvmux_write_unit;
    s->close = hdvmux_close;
    s->get_status = hdvmux_get_status;
    s->supports_title = format != MARVIN_FMT_HDV_TS_REPAIR;  /* (there the session puts it into the stream) */
    return s;
}

void sink_hdvmux_test_set(marvin_sink_t *s, uint64_t pend_limit, int worker_delay_ms)
{
    hdvmux_t *m = s->priv;
    m->pend_limit = pend_limit;
    m->test_delay_ms = worker_delay_ms;
}
