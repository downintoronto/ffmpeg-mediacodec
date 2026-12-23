/*
 * Android MediaCodec decoder
 *
 * Copyright (c) 2015-2016 Matthieu Bouron <matthieu.bouron stupeflix.com>
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <string.h>
#include <sys/types.h>

#include "libavutil/avassert.h"
#include "libavutil/avstring.h"
#include "libavutil/common.h"
#include "libavutil/fifo.h"
#include "libavutil/hwcontext_mediacodec.h"
#include "libavutil/mem.h"
#include "libavutil/log.h"
#include "libavutil/pixfmt.h"
#include "libavutil/thread.h"
#include "libavutil/time.h"
#include "libavutil/timestamp.h"
#include "libavutil/channel_layout.h"

#include "avcodec.h"
#include "decode.h"
#include "jni.h"

#include "mediacodec.h"
#include "mediacodec_surface.h"
#include "mediacodec_sw_buffer.h"
#include "mediacodec_wrapper.h"
#include "mediacodecdec_common.h"

/**
 * OMX.k3.video.decoder.avc, OMX.NVIDIA.* OMX.SEC.avc.dec and OMX.google
 * codec workarounds used in various place are taken from the Gstreamer
 * project.
 *
 * Gstreamer references:
 * https://cgit.freedesktop.org/gstreamer/gst-plugins-bad/tree/sys/androidmedia/
 *
 * Gstreamer copyright notice:
 *
 * Copyright (C) 2012, Collabora Ltd.
 *   Author: Sebastian Dröge <sebastian.droege@collabora.co.uk>
 *
 * Copyright (C) 2012, Rafaël Carré <funman@videolanorg>
 *
 * Copyright (C) 2015, Sebastian Dröge <sebastian@centricular.com>
 *
 * Copyright (C) 2014-2015, Collabora Ltd.
 *   Author: Matthieu Bouron <matthieu.bouron@gcollabora.com>
 *
 * Copyright (C) 2015, Edward Hervey
 *   Author: Edward Hervey <bilboed@gmail.com>
 *
 * Copyright (C) 2015, Matthew Waters <matthew@centricular.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation
 * version 2.1 of the License.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301 USA
 *
 */

#define INPUT_DEQUEUE_TIMEOUT_US 8000
#define OUTPUT_DEQUEUE_TIMEOUT_US 8000
#define OUTPUT_DEQUEUE_BLOCK_TIMEOUT_US 1000000
/* Number of blocking timeouts in a row after which a draining codec is given up */
#define DRAIN_MAX_TIMEOUTS 10
/* The same for a codec that neither takes input nor returns output, 10 seconds */
#define IDLE_MAX_TIMEOUTS (10 * 1000000 / OUTPUT_DEQUEUE_TIMEOUT_US)

enum {
    ENCODING_PCM_16BIT        = 0x00000002,
    ENCODING_PCM_8BIT         = 0x00000003,
    ENCODING_PCM_FLOAT        = 0x00000004,
    ENCODING_PCM_24BIT_PACKED = 0x00000015,
    ENCODING_PCM_32BIT        = 0x00000016,
};

static const struct {

    int pcm_format;
    enum AVSampleFormat sample_format;

} sample_formats[] = {

    { ENCODING_PCM_16BIT,        AV_SAMPLE_FMT_S16 },
    { ENCODING_PCM_8BIT,         AV_SAMPLE_FMT_U8  },
    { ENCODING_PCM_FLOAT,        AV_SAMPLE_FMT_FLT },
    { ENCODING_PCM_32BIT,        AV_SAMPLE_FMT_S32 },
    { 0 }
};

static enum AVSampleFormat mcdec_map_pcm_format(AVCodecContext *avctx,
                                               MediaCodecDecContext *s,
                                               int pcm_format)
{
    enum AVSampleFormat ret = AV_SAMPLE_FMT_NONE;

    for (int i = 0; i < FF_ARRAY_ELEMS(sample_formats); i++) {
        if (sample_formats[i].pcm_format == pcm_format) {
            return sample_formats[i].sample_format;
        }
    }

    av_log(avctx, AV_LOG_ERROR, "Output sample format 0x%x (value=%d) is not supported\n",
           pcm_format, pcm_format);

    return ret;
}

enum
{
    CHANNEL_OUT_FRONT_LEFT                 = 0x4,
    CHANNEL_OUT_FRONT_RIGHT                = 0x8,
    CHANNEL_OUT_FRONT_CENTER               = 0x10,
    CHANNEL_OUT_LOW_FREQUENCY              = 0x20,
    CHANNEL_OUT_BACK_LEFT                  = 0x40,
    CHANNEL_OUT_BACK_RIGHT                 = 0x80,
    CHANNEL_OUT_FRONT_LEFT_OF_CENTER       = 0x100,
    CHANNEL_OUT_FRONT_RIGHT_OF_CENTER      = 0x200,
    CHANNEL_OUT_BACK_CENTER                = 0x400,
    CHANNEL_OUT_SIDE_LEFT                  = 0x800,
    CHANNEL_OUT_SIDE_RIGHT                 = 0x1000,
    CHANNEL_OUT_TOP_CENTER                 = 0x2000,
    CHANNEL_OUT_TOP_FRONT_LEFT             = 0x4000,
    CHANNEL_OUT_TOP_FRONT_CENTER           = 0x8000,
    CHANNEL_OUT_TOP_FRONT_RIGHT            = 0x10000,
    CHANNEL_OUT_TOP_BACK_LEFT              = 0x20000,
    CHANNEL_OUT_TOP_BACK_CENTER            = 0x40000,
    CHANNEL_OUT_TOP_BACK_RIGHT             = 0x80000,
};

static const struct {

    int mask;
    uint64_t layout;

} channel_masks[] = {
    { CHANNEL_OUT_FRONT_LEFT,            AV_CH_FRONT_LEFT },
    { CHANNEL_OUT_FRONT_RIGHT,           AV_CH_FRONT_RIGHT },
    { CHANNEL_OUT_FRONT_CENTER,          AV_CH_FRONT_CENTER },
    { CHANNEL_OUT_LOW_FREQUENCY,         AV_CH_LOW_FREQUENCY },
    { CHANNEL_OUT_BACK_LEFT,             AV_CH_BACK_LEFT },
    { CHANNEL_OUT_BACK_RIGHT,            AV_CH_BACK_RIGHT },
    { CHANNEL_OUT_FRONT_LEFT_OF_CENTER,  AV_CH_FRONT_LEFT_OF_CENTER },
    { CHANNEL_OUT_FRONT_RIGHT_OF_CENTER, AV_CH_FRONT_RIGHT_OF_CENTER },
    { CHANNEL_OUT_BACK_CENTER,           AV_CH_BACK_CENTER },
    { CHANNEL_OUT_SIDE_LEFT,             AV_CH_SIDE_LEFT },
    { CHANNEL_OUT_SIDE_RIGHT,            AV_CH_SIDE_RIGHT },
    { CHANNEL_OUT_TOP_CENTER,            AV_CH_TOP_CENTER },
    { CHANNEL_OUT_TOP_FRONT_LEFT,        AV_CH_TOP_FRONT_LEFT },
    { CHANNEL_OUT_TOP_FRONT_CENTER,      AV_CH_TOP_FRONT_CENTER },
    { CHANNEL_OUT_TOP_FRONT_RIGHT,       AV_CH_TOP_FRONT_RIGHT },
    { CHANNEL_OUT_TOP_BACK_LEFT,         AV_CH_TOP_BACK_LEFT },
    { CHANNEL_OUT_TOP_BACK_CENTER,       AV_CH_TOP_BACK_CENTER },
    { CHANNEL_OUT_TOP_BACK_RIGHT,        AV_CH_TOP_BACK_RIGHT },
};

static uint64_t mcdec_map_channel_mask(AVCodecContext *avctx,
                                       int channel_mask)
{
    uint64_t channel_layout = 0;

    for (int i = 0; i < FF_ARRAY_ELEMS(channel_masks); i++) {
        if (channel_mask & channel_masks[i].mask)
            channel_layout |= channel_masks[i].layout;
    }

    return channel_layout;
}

enum {
    COLOR_FormatYUV420Planar                              = 0x13,
    COLOR_FormatYUV420SemiPlanar                          = 0x15,
    COLOR_FormatYCbYCr                                    = 0x19,
    COLOR_FormatYUVP010                                   = 0x36,
    COLOR_FormatAndroidOpaque                             = 0x7F000789,
    COLOR_QCOM_FormatYUV420SemiPlanar                     = 0x7fa30c00,
    COLOR_QCOM_FormatYUV420SemiPlanar32m                  = 0x7fa30c04,
    COLOR_QCOM_FormatYUV420PackedSemiPlanar64x32Tile2m8ka = 0x7fa30c03,
    COLOR_TI_FormatYUV420PackedSemiPlanar                 = 0x7f000100,
    COLOR_TI_FormatYUV420PackedSemiPlanarInterlaced       = 0x7f000001,
};

static const struct {

    int color_format;
    enum AVPixelFormat pix_fmt;

} color_formats[] = {

    { COLOR_FormatYUV420Planar,                              AV_PIX_FMT_YUV420P },
    { COLOR_FormatYUV420SemiPlanar,                          AV_PIX_FMT_NV12    },
    { COLOR_QCOM_FormatYUV420SemiPlanar,                     AV_PIX_FMT_NV12    },
    { COLOR_QCOM_FormatYUV420SemiPlanar32m,                  AV_PIX_FMT_NV12    },
    { COLOR_QCOM_FormatYUV420PackedSemiPlanar64x32Tile2m8ka, AV_PIX_FMT_NV12    },
    { COLOR_TI_FormatYUV420PackedSemiPlanar,                 AV_PIX_FMT_NV12    },
    { COLOR_TI_FormatYUV420PackedSemiPlanarInterlaced,       AV_PIX_FMT_NV12    },
    { COLOR_FormatYUVP010,                                   AV_PIX_FMT_P010    },
    { 0 }
};

static enum AVPixelFormat mcdec_map_color_format(AVCodecContext *avctx,
                                                 MediaCodecDecContext *s,
                                                 int color_format)
{
    int i;
    enum AVPixelFormat ret = AV_PIX_FMT_NONE;

    if (s->surface) {
        return AV_PIX_FMT_MEDIACODEC;
    }

    if (!strcmp(s->codec_name, "OMX.k3.video.decoder.avc") && color_format == COLOR_FormatYCbYCr) {
        s->color_format = color_format = COLOR_TI_FormatYUV420PackedSemiPlanar;
    }

    for (i = 0; i < FF_ARRAY_ELEMS(color_formats); i++) {
        if (color_formats[i].color_format == color_format) {
            return color_formats[i].pix_fmt;
        }
    }

    av_log(avctx, AV_LOG_ERROR, "Output color format 0x%x (value=%d) is not supported\n",
        color_format, color_format);

    return ret;
}

/* Asynchronous mode. The codec announces its buffers on a thread of its own,
 * and they wait here until the decoder asks for them.
 *
 * This is about speed: when polled, MediaCodec copies every picture into a
 * buffer of its own first. For P010 that takes several times as long as decoding
 * (90 instead of 370 fps for 2968x2160 on a Snapdragon 8 Gen 3). */
typedef struct MediaCodecDecOutput {
    int32_t index;
    FFAMediaCodecBufferInfo info;
    /* Set for a change of the output format, which has no buffer */
    FFAMediaFormat *format;
} MediaCodecDecOutput;

/* A packet that may have to be decoded again */
typedef struct KeptPacket {
    AVBufferRef *buf;
    const uint8_t *data;
    size_t size;
    int64_t pts;
    uint32_t flags;
    bool key;
} KeptPacket;

/* Zero-copy. A decoder renders into a window, and the window of an encoder only
 * exists after the encoder was opened, usually with the first decoded frame. So
 * the decoder starts with a placeholder, and moves to the real window when a
 * consumer attaches it. That needs some care:
 *
 * - Pictures that are on their way while the window changes are lost. No call
 *   reports that, rendering them has no effect. So flush the codec before, and
 *   decode everything again after it, from packets that are kept until then.
 * - The caller may hold frames already. Their buffers are gone after the flush,
 *   so each gets the buffer of the same picture from the second time, which is
 *   recognized by its timestamp. Pictures of frames that no longer exist are
 *   dropped. All others are new.
 * - The consumer attaches its window on its own thread, and the decoder may even
 *   be closed by then, after a very short stream. So the packets are sent again
 *   by whoever waits for the codec, be it the decoder or the consumer.
 *
 * MediaCodec runs the callbacks on the thread that also carries out our calls. So
 * never call the codec from a callback, nor with the mutex locked that the
 * callbacks need, or both sides wait for each other. */
typedef struct MediaCodecDecQueue {
    AVMutex mutex;
    AVCond cond;
    AVFifo *input;      ///< int32_t
    AVFifo *output;     ///< MediaCodecDecOutput
    bool failed;
    /* The codec reported an error. It turns down every call from then on, and its
     * buffers are freed when it is stopped. */
    bool stopped;

    /* The rest is for zero-copy */
    bool zero_copy;
    /* Held while a packet is sent, and during the switch. Locked before mutex. */
    AVMutex switch_lock;
    bool attached;
    int serial;                 ///< of the buffer indexes, changes with every flush
    AVFifo *kept;               ///< KeptPacket, until a window is attached
    bool refeed;                ///< input buffers are for the kept packets first
    AVFifo *unused;             ///< int32_t, output buffers of frames that are gone
    bool match;                 ///< output up to last_pts is there for the second time
    bool unordered;             ///< timestamps are missing or not increasing
    bool eos;                   ///< the end came along with a picture of an old frame
    int64_t last_pts;           ///< of the last picture that left the queue
    MediaCodecBuffer **waiting; ///< frames in use until a window is attached
    int nb_waiting;
    unsigned waiting_size;
    /* The picture that left the queue last, until it becomes a frame */
    bool popped;
    int64_t popped_pts;
    ssize_t popped_index;
} MediaCodecDecQueue;

/* Special indexes of dequeueOutputBuffer(), the same in Java and in the NDK,
 * and our own below */
enum {
    INFO_TRY_AGAIN_LATER       = -1,
    INFO_OUTPUT_FORMAT_CHANGED = -2,
    INFO_CODEC_FAILED          = -10000,
    INFO_END_OF_STREAM         = -10001,
};

static void queue_put(MediaCodecDecQueue *q, AVFifo *fifo, const void *event)
{
    ff_mutex_lock(&q->mutex);
    if (av_fifo_write(fifo, event, 1) < 0)
        q->failed = true;
    ff_cond_broadcast(&q->cond);
    ff_mutex_unlock(&q->mutex);
}

static void queue_fail(MediaCodecDecQueue *q)
{
    ff_mutex_lock(&q->mutex);
    q->failed = true;
    ff_cond_broadcast(&q->cond);
    ff_mutex_unlock(&q->mutex);
}

static void queue_on_input(FFAMediaCodec *codec, void *userdata, int32_t index)
{
    MediaCodecDecQueue *q = userdata;
    queue_put(q, q->input, &index);
}

/* Find the frame that a picture belongs to after the switch, with the mutex
 * locked. Returns false if the picture is a new one. */
static bool queue_match_output(MediaCodecDecQueue *q, int32_t index,
                               const FFAMediaCodecBufferInfo *info)
{
    if (!q->match || !info->size)
        return false;
    if (info->presentationTimeUs > q->last_pts) {
        q->match = false;
        return false;
    }

    if (q->popped && q->popped_index < 0 && q->popped_pts == info->presentationTimeUs) {
        q->popped_index = index;
        return true;
    }
    for (int i = 0; i < q->nb_waiting; i++) {
        MediaCodecBuffer *buffer = q->waiting[i];
        if (buffer->index < 0 && buffer->pts == info->presentationTimeUs) {
            buffer->index = index;
            q->waiting[i] = q->waiting[--q->nb_waiting];
            return true;
        }
    }

    if (av_fifo_write(q->unused, &index, 1) < 0)
        q->failed = true;
    return true;
}

static void queue_on_output(FFAMediaCodec *codec, void *userdata, int32_t index,
                            FFAMediaCodecBufferInfo *info)
{
    MediaCodecDecQueue *q = userdata;
    bool matched;

    ff_mutex_lock(&q->mutex);
    matched = queue_match_output(q, index, info);
    if (matched) {
        if (info->flags & ff_AMediaCodec_getBufferFlagEndOfStream(codec))
            q->eos = true;
        ff_cond_broadcast(&q->cond);
    }
    ff_mutex_unlock(&q->mutex);

    if (!matched)
        queue_put(q, q->output, &(MediaCodecDecOutput){ .index = index, .info = *info });
}

static void queue_on_format(FFAMediaCodec *codec, void *userdata, FFAMediaFormat *format)
{
    MediaCodecDecQueue *q = userdata;
    queue_put(q, q->output, &(MediaCodecDecOutput){ .format = format });
}

static void queue_on_error(FFAMediaCodec *codec, void *userdata, int error, const char *detail)
{
    MediaCodecDecQueue *q = userdata;
    bool attached;

    /* Once the pictures go into the window of somebody else, this also happens if
     * they close it because they need no more of them. Whoever does need another
     * one gets an error from the decoder. */
    ff_mutex_lock(&q->mutex);
    attached   = q->attached;
    q->stopped = true;
    ff_mutex_unlock(&q->mutex);

    if (attached)
        av_log(codec, AV_LOG_VERBOSE, "The codec has stopped, its window may be closed\n");
    else
        av_log(codec, AV_LOG_ERROR, "Codec error: %s, %s\n", av_err2str(error), detail);
    queue_fail(q);
}

static void kept_drop(MediaCodecDecQueue *q, size_t nb)
{
    KeptPacket pkt;

    while (nb-- > 0 && av_fifo_read(q->kept, &pkt, 1) >= 0)
        av_buffer_unref(&pkt.buf);
}

/* Drop the kept packets that nothing depends on any more: those before the last
 * keyframe that still comes before all pictures that are in use or yet to come.
 * Pictures after a keyframe, in the order of display, can be decoded from it. */
static void kept_prune(MediaCodecDecQueue *q)
{
    int64_t needed = q->last_pts;
    size_t start = 0;
    KeptPacket pkt;

    if (q->last_pts == INT64_MIN)
        return;
    for (int i = 0; i < q->nb_waiting; i++)
        needed = FFMIN(needed, q->waiting[i]->pts);

    for (size_t i = 0; av_fifo_peek(q->kept, &pkt, 1, i) >= 0; i++)
        if (pkt.key && pkt.pts <= needed)
            start = i;
    kept_drop(q, start);
}

/* Not every keyframe of H.264 is an IDR picture, and a decoder may not be able to
 * start with the others. */
static bool is_start_picture(AVCodecContext *avctx, const AVPacket *pkt)
{
    if (!(pkt->flags & AV_PKT_FLAG_KEY))
        return false;
    if (avctx->codec_id != AV_CODEC_ID_H264)
        return true;

    for (int i = 0; i + 3 < pkt->size; i++)
        if (!pkt->data[i] && !pkt->data[i + 1] && pkt->data[i + 2] == 1) {
            const int type = pkt->data[i + 3] & 0x1f;
            if (type == 1 || type == 5)
                return type == 5;
        }

    return false;
}

static int keep_packet(MediaCodecDecQueue *q, const AVPacket *pkt, const uint8_t *data,
                       size_t size, int64_t pts, uint32_t flags, bool key)
{
    KeptPacket kept = { .data = data, .size = size, .pts = pts, .flags = flags, .key = key };
    int ret;

    if (size) {
        kept.buf = pkt->buf ? av_buffer_ref(pkt->buf) : av_buffer_alloc(size);
        if (!kept.buf)
            return AVERROR(ENOMEM);
        if (!pkt->buf) {
            memcpy(kept.buf->data, data, size);
            kept.data = kept.buf->data;
        }
    }

    ff_mutex_lock(&q->mutex);
    ret = av_fifo_write(q->kept, &kept, 1);
    if (ret >= 0)
        kept_prune(q);
    ff_mutex_unlock(&q->mutex);
    if (ret < 0)
        av_buffer_unref(&kept.buf);

    return ret;
}

static void waiting_remove(MediaCodecDecQueue *q, const MediaCodecBuffer *buffer)
{
    for (int i = 0; i < q->nb_waiting; i++)
        if (q->waiting[i] == buffer) {
            q->waiting[i] = q->waiting[--q->nb_waiting];
            return;
        }
}

/* Forget all buffers, which a flush takes back. The last format still applies
 * to what comes after it, and the codec does not announce it again.
 * To be called with the mutex locked. */
static void queue_reset(MediaCodecDecQueue *q)
{
    MediaCodecDecOutput output, last = { 0 };

    q->serial++;
    q->eos = false;
    av_fifo_reset2(q->input);
    av_fifo_reset2(q->unused);
    while (av_fifo_read(q->output, &output, 1) >= 0) {
        if (!output.format)
            continue;
        if (last.format)
            ff_AMediaFormat_delete(last.format);
        last = output;
    }
    if (last.format)
        av_fifo_write(q->output, &last, 1);
}

static void queue_free(MediaCodecDecQueue **pq)
{
    MediaCodecDecQueue *q = *pq;
    MediaCodecDecOutput output;

    if (!q)
        return;

    while (q->output && av_fifo_read(q->output, &output, 1) >= 0)
        if (output.format)
            ff_AMediaFormat_delete(output.format);
    if (q->kept)
        kept_drop(q, SIZE_MAX);
    av_fifo_freep2(&q->input);
    av_fifo_freep2(&q->output);
    av_fifo_freep2(&q->kept);
    av_fifo_freep2(&q->unused);
    av_freep(&q->waiting);
    ff_cond_destroy(&q->cond);
    ff_mutex_destroy(&q->switch_lock);
    ff_mutex_destroy(&q->mutex);
    av_freep(pq);
}

static int queue_init(MediaCodecDecContext *s)
{
    static const FFAMediaCodecOnAsyncNotifyCallback callbacks = {
        .onAsyncInputAvailable  = queue_on_input,
        .onAsyncOutputAvailable = queue_on_output,
        .onAsyncFormatChanged   = queue_on_format,
        .onAsyncError           = queue_on_error,
    };
    MediaCodecDecQueue *q = av_mallocz(sizeof(*q));
    int ret;

    if (!q)
        return AVERROR(ENOMEM);

    ff_mutex_init(&q->mutex, NULL);
    ff_mutex_init(&q->switch_lock, NULL);
    ff_cond_init(&q->cond, NULL);
    q->input  = av_fifo_alloc2(16, sizeof(int32_t), AV_FIFO_FLAG_AUTO_GROW);
    q->output = av_fifo_alloc2(16, sizeof(MediaCodecDecOutput), AV_FIFO_FLAG_AUTO_GROW);
    q->kept   = av_fifo_alloc2(32, sizeof(KeptPacket), AV_FIFO_FLAG_AUTO_GROW);
    q->unused = av_fifo_alloc2(16, sizeof(int32_t), AV_FIFO_FLAG_AUTO_GROW);
    q->zero_copy = s->zero_copy;
    q->last_pts  = INT64_MIN;

    ret = q->input && q->output && q->kept && q->unused ?
          ff_AMediaCodec_setAsyncNotifyCallback(s->codec, &callbacks, q) : AVERROR(ENOMEM);
    if (ret < 0)
        queue_free(&q);
    s->queue = q;

    return ret;
}

/* Wait until one of the queues has something, or the codec has failed */
static void queue_wait(MediaCodecDecQueue *q, bool input, bool output, int64_t timeout_us)
{
    const int64_t end = av_gettime() + timeout_us;
    const struct timespec ts = { .tv_sec = end / 1000000, .tv_nsec = end % 1000000 * 1000 };

    while (!q->failed && !(input  && av_fifo_can_read(q->input)) &&
                         !(output && av_fifo_can_read(q->output)))
        if (timeout_us <= 0 || ff_cond_timedwait(&q->cond, &q->mutex, &ts))
            break;
}

/* What is left to do after the switch: send the kept packets again, and give back
 * the pictures of frames that are gone. To be called with switch_lock locked. */
static void queue_work(MediaCodecDecContext *s)
{
    MediaCodecDecQueue *q = s->queue;

    while (1) {
        KeptPacket pkt;
        uint8_t *data;
        size_t size = 0;
        int32_t index = 0;
        bool unused, stopped, refeed = false;
        int ret = AVERROR_EXTERNAL;

        ff_mutex_lock(&q->mutex);
        unused  = av_fifo_read(q->unused, &index, 1) >= 0;
        stopped = q->stopped;
        if (!unused && q->refeed && !q->failed && av_fifo_can_read(q->input)) {
            refeed = av_fifo_read(q->kept, &pkt, 1) >= 0;
            if (refeed)
                av_fifo_read(q->input, &index, 1);
        }
        if (!av_fifo_can_read(q->kept))
            q->refeed = false;
        ff_mutex_unlock(&q->mutex);

        if (unused) {
            if (!stopped)
                ff_AMediaCodec_releaseOutputBuffer(s->codec, index, 0);
            continue;
        }
        if (!refeed)
            return;

        data = ff_AMediaCodec_getInputBuffer(s->codec, index, &size);
        if (data && size >= pkt.size) {
            if (pkt.size)
                memcpy(data, pkt.data, pkt.size);
            ret = ff_AMediaCodec_queueInputBuffer(s->codec, index, 0, pkt.size, pkt.pts, pkt.flags);
        }
        av_buffer_unref(&pkt.buf);
        if (ret < 0) {
            av_log(s->codec, AV_LOG_ERROR, "Failed to send a packet to %s again\n", s->codec_name);
            queue_fail(q);
            return;
        }
    }
}

static ssize_t queue_take_input(MediaCodecDecContext *s, int64_t timeout_us)
{
    MediaCodecDecQueue *q = s->queue;
    int32_t index = INFO_TRY_AGAIN_LATER;

    ff_mutex_lock(&q->mutex);
    if (!q->refeed)
        queue_wait(q, true, false, timeout_us);
    if (q->failed)
        index = INFO_CODEC_FAILED;
    else if (!q->refeed && av_fifo_read(q->input, &index, 1) >= 0)
        s->idle_timeouts = 0;
    s->input_serial = q->serial;
    ff_mutex_unlock(&q->mutex);

    return index;
}

ssize_t ff_mediacodec_dec_dequeue_input(MediaCodecDecContext *s, int64_t timeout_us)
{
    if (!s->queue)
        return ff_AMediaCodec_dequeueInputBuffer(s->codec, timeout_us);

    if (s->zero_copy) {
        ff_mutex_lock(&s->queue->switch_lock);
        queue_work(s);
        ff_mutex_unlock(&s->queue->switch_lock);
    }

    return queue_take_input(s, timeout_us);
}

/* Like dequeueOutputBuffer(). Sets format along with INFO_OUTPUT_FORMAT_CHANGED. */
static ssize_t mediacodec_dec_dequeue_output(MediaCodecDecContext *s, FFAMediaCodecBufferInfo *info,
                                             FFAMediaFormat **format, int64_t timeout_us)
{
    MediaCodecDecQueue *q = s->queue;
    MediaCodecDecOutput output = { .index = INFO_TRY_AGAIN_LATER };
    ssize_t index;

    if (!q) {
        index = ff_AMediaCodec_dequeueOutputBuffer(s->codec, info, timeout_us);
        if (ff_AMediaCodec_infoOutputFormatChanged(s->codec, index))
            *format = ff_AMediaCodec_getOutputFormat(s->codec);
        return index;
    }

    while (1) {
        if (q->zero_copy) {
            ff_mutex_lock(&q->switch_lock);
            queue_work(s);
            ff_mutex_unlock(&q->switch_lock);
        }
        ff_mutex_lock(&q->mutex);
        /* Do not keep the caller from sending more input, unless there is none */
        queue_wait(q, !s->draining || q->refeed, true, timeout_us);
        if (!q->refeed || q->failed || !av_fifo_can_read(q->input) || av_fifo_can_read(q->output))
            break;
        ff_mutex_unlock(&q->mutex);
    }
    if (av_fifo_read(q->output, &output, 1) < 0) {
        if (q->failed) {
            output.index = INFO_CODEC_FAILED;
        } else if (q->eos) {
            output.index = INFO_END_OF_STREAM;
            q->eos = false;
        }
    } else if (q->zero_copy && !output.format && output.info.size) {
        const int64_t pts = output.info.presentationTimeUs;

        q->unordered   |= pts <= q->last_pts;
        q->last_pts     = FFMAX(q->last_pts, pts);
        q->popped       = true;
        q->popped_pts   = pts;
        q->popped_index = output.index;
    }
    ff_mutex_unlock(&q->mutex);

    if (output.format) {
        *format = output.format;
        return INFO_OUTPUT_FORMAT_CHANGED;
    }
    *info = output.info;

    return output.index;
}

/* The generic code has taken everything from the last packet, but that is rarely the one that
 * this frame comes from. */
static void set_packet_props(const AVCodecContext *avctx, const MediaCodecDecContext *s,
                             const FFAMediaCodecBufferInfo *info, AVFrame *frame)
{
    const int nb_sent = FFMIN(s->nb_sent, FF_ARRAY_ELEMS(s->sent));

    frame->pts = info->presentationTimeUs;
    if (avctx->pkt_timebase.num && avctx->pkt_timebase.den)
        frame->pts = av_rescale_q(frame->pts, AV_TIME_BASE_Q, avctx->pkt_timebase);
    if (avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        frame->duration = 0;
        frame->flags   &= ~AV_FRAME_FLAG_DISCARD;
    }

    for (int i = 0; i < nb_sent; i++) {
        const int n = (s->nb_sent - 1 - i) % FF_ARRAY_ELEMS(s->sent);   // the newest first
        if (s->sent[n].pts != info->presentationTimeUs)
            continue;
        if (s->sent[n].made_up)
            frame->pts = AV_NOPTS_VALUE;
        if (avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
            frame->duration = s->sent[n].duration;
            if (s->sent[n].discard)
                frame->flags |= AV_FRAME_FLAG_DISCARD;
        }
        break;
    }
}

static void ff_mediacodec_dec_ref(MediaCodecDecContext *s)
{
    atomic_fetch_add(&s->refcount, 1);
}

static void ff_mediacodec_dec_unref(MediaCodecDecContext *s)
{
    if (!s)
        return;

    if (atomic_fetch_sub(&s->refcount, 1) == 1) {
        if (s->codec) {
            ff_AMediaCodec_delete(s->codec);
            s->codec = NULL;
        }
        /* The codec's thread is gone now */
        queue_free(&s->queue);

        if (s->format) {
            ff_AMediaFormat_delete(s->format);
            s->format = NULL;
        }

        if (s->surface) {
            ff_mediacodec_surface_unref(s->surface, NULL);
            s->surface = NULL;
        }

        av_freep(&s->codec_name);
        av_freep(&s);
    }
}

static void mediacodec_buffer_release(void *opaque, uint8_t *data)
{
    AVMediaCodecBuffer *buffer = opaque;
    MediaCodecDecContext *ctx = buffer->ctx;
    MediaCodecDecQueue *q = ctx->queue;
    int released = atomic_load(&buffer->released);

    if (ctx->zero_copy) {
        ssize_t index;

        /* Locked, so that the index cannot become invalid in between */
        ff_mutex_lock(&q->switch_lock);
        ff_mutex_lock(&q->mutex);
        waiting_remove(q, buffer);
        /* The window that the consumer closed at the end, for example */
        index = q->stopped ? -1 : buffer->index;
        ff_mutex_unlock(&q->mutex);
        if (!released && buffer->serial == atomic_load(&ctx->serial)) {
            if (index >= 0)
                ff_AMediaCodec_releaseOutputBuffer(ctx->codec, index, 0);
            atomic_fetch_sub(&ctx->hw_buffer_count, 1);
        }
        ff_mutex_unlock(&q->switch_lock);
    } else if (!released && (ctx->delay_flush || buffer->serial == atomic_load(&ctx->serial))) {
        atomic_fetch_sub(&ctx->hw_buffer_count, 1);
        av_log(ctx->codec, AV_LOG_DEBUG,
               "Releasing output buffer %zd (%p) ts=%"PRId64" on free() [%d pending]\n",
               buffer->index, buffer, buffer->pts, atomic_load(&ctx->hw_buffer_count));
        ff_AMediaCodec_releaseOutputBuffer(ctx->codec, buffer->index, 0);
    }

    ff_mediacodec_dec_unref(ctx);
    av_freep(&buffer);
}

static int zero_copy_attach(AVHWFramesContext *frames, void *native_window)
{
    MediaCodecDecContext *s = frames->user_opaque;
    MediaCodecDecQueue *q = s->queue;
    int ret = 0;

    /* The consumer is about to close its window. The codec fails as soon as it
     * notices, so leave it alone from now on. */
    if (!native_window) {
        ff_mutex_lock(&q->switch_lock);
        ff_mutex_lock(&q->mutex);
        if (q->attached)
            q->stopped = true;
        ff_cond_broadcast(&q->cond);
        ff_mutex_unlock(&q->mutex);
        ff_mutex_unlock(&q->switch_lock);
        return 0;
    }

    ff_mutex_lock(&q->switch_lock);

    ff_mutex_lock(&q->mutex);
    if (q->attached) {
        ret = AVERROR(EBUSY);
    } else if (q->unordered) {
        av_log(frames, AV_LOG_ERROR, "Zero-copy needs increasing timestamps\n");
        ret = AVERROR(ENOSYS);
    }
    ff_mutex_unlock(&q->mutex);
    if (ret < 0)
        goto end;

    ret = ff_AMediaCodec_flush(s->codec);
    if (ret >= 0) {
        ff_mutex_lock(&q->mutex);
        queue_reset(q);
        kept_prune(q);
        for (int i = 0; i < q->nb_waiting; i++)
            q->waiting[i]->index = -1;
        q->popped_index = -1;
        q->match    = q->last_pts != INT64_MIN;
        q->refeed   = av_fifo_can_read(q->kept) > 0;
        q->attached = true;
        av_log(frames, AV_LOG_VERBOSE, "Moving to the window of the consumer, with %d frame(s) "
               "in use and %zu packet(s) to decode again\n", q->nb_waiting, av_fifo_can_read(q->kept));
        ff_mutex_unlock(&q->mutex);

        ret = ff_AMediaCodec_setOutputSurface(s->codec, native_window);
    }
    if (ret >= 0)
        ret = ff_AMediaCodec_start(s->codec);
    if (ret < 0) {
        av_log(frames, AV_LOG_ERROR, "Cannot render into the window of the consumer\n");
        queue_fail(q);
        ret = AVERROR_EXTERNAL;
        goto end;
    }
    ff_mediacodec_surface_replace(s->surface, native_window);

end:
    ff_mutex_unlock(&q->switch_lock);
    return ret;
}

static int zero_copy_render(AVHWFramesContext *frames, const AVFrame *frame, int64_t timestamp)
{
    MediaCodecBuffer *buffer = (MediaCodecBuffer *)frame->data[3];
    MediaCodecDecContext *s = buffer->ctx;
    MediaCodecDecQueue *q = s->queue;
    ssize_t index;
    bool stopped;
    int ret;

    if (atomic_fetch_add(&buffer->released, 1))
        return AVERROR(EEXIST);
    if (buffer->serial != atomic_load(&s->serial))
        return AVERROR(ENOENT);

    /* Wait for the picture if it is being decoded again, for up to 10 seconds */
    for (int timeouts = 0; ; ) {
        const int64_t end = av_gettime() + 100000;
        const struct timespec ts = { .tv_sec = end / 1000000, .tv_nsec = end % 1000000 * 1000 };

        ff_mutex_lock(&q->switch_lock);
        queue_work(s);
        ff_mutex_unlock(&q->switch_lock);

        ff_mutex_lock(&q->mutex);
        if (buffer->index >= 0 || !q->attached || q->failed || q->stopped || timeouts >= 100)
            break;
        if (!(q->refeed && av_fifo_can_read(q->input)) && !av_fifo_can_read(q->unused) &&
            ff_cond_timedwait(&q->cond, &q->mutex, &ts))
            timeouts++;
        ff_mutex_unlock(&q->mutex);
    }
    stopped = q->stopped;
    index   = q->attached && !stopped ? buffer->index : -1;
    waiting_remove(q, buffer);
    ff_mutex_unlock(&q->mutex);

    if (index >= 0) {
        ret = ff_AMediaCodec_releaseOutputBufferAtTime(s->codec, index, timestamp);
    } else if (stopped) {
        av_log(frames, AV_LOG_ERROR, "The decoder has stopped\n");
        ret = AVERROR_EXTERNAL;
    } else {
        av_log(frames, AV_LOG_ERROR, "The decoder did not deliver the picture at %"PRId64" us\n",
               buffer->pts);
        ret = AVERROR_EXTERNAL;
    }
    /* Not before the picture is rendered: without frames in use, the decoder
     * stops the codec when it is closed, which happens on another thread. */
    atomic_fetch_sub(&s->hw_buffer_count, 1);

    return ret;
}

static void zero_copy_uninit_frames_ctx(AVHWFramesContext *frames)
{
    ff_mediacodec_dec_unref(frames->user_opaque);
}

/* The frames context refers to the decoder's shared context, so do not store it
 * in there, or neither would ever be freed. */
static int zero_copy_init_frames_ctx(AVCodecContext *avctx, MediaCodecDecContext *s)
{
    AVBufferRef *device = NULL, *ref;
    AVHWFramesContext *frames = avctx->hw_frames_ctx ?
                                (AVHWFramesContext *)avctx->hw_frames_ctx->data : NULL;
    AVMediaCodecFramesContext *hwctx;
    int ret;

    if (frames && frames->width == avctx->width && frames->height == avctx->height)
        return 0;

    ret = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_MEDIACODEC, NULL, NULL, 0);
    if (ret < 0)
        return ret;
    ref = av_hwframe_ctx_alloc(device);
    av_buffer_unref(&device);
    if (!ref)
        return AVERROR(ENOMEM);

    ff_mediacodec_dec_ref(s);
    frames = (AVHWFramesContext *)ref->data;
    frames->free        = zero_copy_uninit_frames_ctx;
    frames->user_opaque = s;
    frames->format      = AV_PIX_FMT_MEDIACODEC;
    frames->sw_format   = avctx->bits_per_raw_sample > 8 ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
    frames->width       = avctx->width;
    frames->height      = avctx->height;
    hwctx = frames->hwctx;
    hwctx->attach = zero_copy_attach;
    hwctx->render = zero_copy_render;
    hwctx->buffer_width  = s->width;
    hwctx->buffer_height = s->height;
    hwctx->crop_left     = s->crop_left;
    hwctx->crop_top      = s->crop_top;

    ret = av_hwframe_ctx_init(ref);
    if (ret < 0) {
        av_buffer_unref(&ref);
        return ret;
    }
    av_buffer_unref(&avctx->hw_frames_ctx);
    avctx->hw_frames_ctx = ref;

    return 0;
}

/* Give the frame the picture that left the queue last. The window may have been
 * attached since then, so its buffer is not necessarily the one from back then. */
static int zero_copy_register(MediaCodecDecQueue *q, MediaCodecBuffer *buffer)
{
    MediaCodecBuffer **waiting;

    ff_mutex_lock(&q->mutex);
    buffer->index = q->popped_index;
    q->popped = false;
    waiting = av_fast_realloc(q->waiting, &q->waiting_size,
                              (q->nb_waiting + 1) * sizeof(*waiting));
    if (waiting) {
        q->waiting = waiting;
        if (!q->attached || buffer->index < 0)
            waiting[q->nb_waiting++] = buffer;
    }
    ff_mutex_unlock(&q->mutex);

    return waiting ? 0 : AVERROR(ENOMEM);
}

static int mediacodec_wrap_hw_buffer(AVCodecContext *avctx,
                                  MediaCodecDecContext *s,
                                  ssize_t index,
                                  FFAMediaCodecBufferInfo *info,
                                  AVFrame *frame)
{
    int ret = 0;
    int status = 0;
    AVMediaCodecBuffer *buffer = NULL;

    frame->buf[0] = NULL;
    if (s->zero_copy) {
        ret = zero_copy_init_frames_ctx(avctx, s);
        if (ret >= 0)
            ret = ff_decode_frame_props(avctx, frame);
        if (ret < 0)
            goto fail;
        frame->hw_frames_ctx = av_buffer_ref(avctx->hw_frames_ctx);
        if (!frame->hw_frames_ctx) {
            ret = AVERROR(ENOMEM);
            goto fail;
        }
    }
    frame->width = avctx->width;
    frame->height = avctx->height;
    frame->format = avctx->pix_fmt;
    frame->sample_aspect_ratio = avctx->sample_aspect_ratio;

    set_packet_props(avctx, s, info, frame);
    frame->pkt_dts = AV_NOPTS_VALUE;
    frame->color_range = avctx->color_range;
    frame->color_primaries = avctx->color_primaries;
    frame->color_trc = avctx->color_trc;
    frame->colorspace = avctx->colorspace;

    buffer = av_mallocz(sizeof(AVMediaCodecBuffer));
    if (!buffer) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    atomic_init(&buffer->released, 0);

    frame->buf[0] = av_buffer_create(NULL,
                                     0,
                                     mediacodec_buffer_release,
                                     buffer,
                                     AV_BUFFER_FLAG_READONLY);

    if (!frame->buf[0]) {
        ret = AVERROR(ENOMEM);
        goto fail;

    }

    buffer->ctx = s;
    buffer->serial = atomic_load(&s->serial);
    ff_mediacodec_dec_ref(s);

    buffer->index = index;
    buffer->pts = info->presentationTimeUs;

    frame->data[3] = (uint8_t *)buffer;

    atomic_fetch_add(&s->hw_buffer_count, 1);
    if (s->zero_copy) {
        ret = zero_copy_register(s->queue, buffer);
        if (ret < 0) {
            av_frame_unref(frame);
            return ret;
        }
    }
    av_log(avctx, AV_LOG_DEBUG,
            "Wrapping output buffer %zd (%p) ts=%"PRId64" [%d pending]\n",
            buffer->index, buffer, buffer->pts, atomic_load(&s->hw_buffer_count));

    return 0;
fail:
    av_freep(&buffer);
    status = ff_AMediaCodec_releaseOutputBuffer(s->codec, index, 0);
    if (status < 0) {
        av_log(avctx, AV_LOG_ERROR, "Failed to release output buffer\n");
        ret = AVERROR_EXTERNAL;
    }

    return ret;
}

static int mediacodec_wrap_sw_audio_buffer(AVCodecContext *avctx,
                                           MediaCodecDecContext *s,
                                           uint8_t *data,
                                           size_t size,
                                           ssize_t index,
                                           FFAMediaCodecBufferInfo *info,
                                           AVFrame *frame)
{
    int ret = 0;
    int status = 0;
    const int sample_size = av_get_bytes_per_sample(avctx->sample_fmt);
    if (!sample_size) {
        av_log(avctx, AV_LOG_ERROR, "Could not get bytes per sample\n");
        ret = AVERROR(ENOSYS);
        goto done;
    }

    if (info->size % (sample_size * avctx->ch_layout.nb_channels)) {
        av_log(avctx, AV_LOG_ERROR, "input is not a multiple of channels * sample_size\n");
        ret = AVERROR(EINVAL);
        goto done;
    }

    frame->format = avctx->sample_fmt;
    frame->sample_rate = avctx->sample_rate;
    frame->nb_samples = info->size / (sample_size * avctx->ch_layout.nb_channels);

    ret = av_channel_layout_copy(&frame->ch_layout, &avctx->ch_layout);
    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "Could not copy channel layout\n");
        goto done;
    }

    /* MediaCodec buffers needs to be copied to our own refcounted buffers
     * because the flush command invalidates all input and output buffers.
     */
    ret = ff_get_buffer(avctx, frame, 0);
    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "Could not allocate buffer\n");
        goto done;
    }

    /* Override frame->pts as ff_get_buffer will override its value based
     * on the last avpacket received which is not in sync with the frame:
     *   * N avpackets can be pushed before 1 frame is actually returned
     *   * 0-sized avpackets are pushed to flush remaining frames at EOS */
    set_packet_props(avctx, s, info, frame);
    frame->pkt_dts = AV_NOPTS_VALUE;
    frame->flags |= AV_FRAME_FLAG_KEY;

    av_log(avctx, AV_LOG_TRACE,
           "Frame: format=%d channels=%d sample_rate=%d nb_samples=%d",
           avctx->sample_fmt, avctx->ch_layout.nb_channels, avctx->sample_rate, frame->nb_samples);

    memcpy(frame->data[0], data, info->size);

    ret = 0;
done:
    status = ff_AMediaCodec_releaseOutputBuffer(s->codec, index, 0);
    if (status < 0) {
        av_log(avctx, AV_LOG_ERROR, "Failed to release output buffer\n");
        ret = AVERROR_EXTERNAL;
    }

    return ret;
}

static int mediacodec_wrap_sw_video_buffer(AVCodecContext *avctx,
                                           MediaCodecDecContext *s,
                                           uint8_t *data,
                                           size_t size,
                                           ssize_t index,
                                           FFAMediaCodecBufferInfo *info,
                                           AVFrame *frame)
{
    int ret = 0;
    int status = 0;

    frame->width = avctx->width;
    frame->height = avctx->height;
    frame->format = avctx->pix_fmt;

    /* MediaCodec buffers needs to be copied to our own refcounted buffers
     * because the flush command invalidates all input and output buffers.
     */
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0) {
        av_log(avctx, AV_LOG_ERROR, "Could not allocate buffer\n");
        goto done;
    }

    /* Override frame->pkt_pts as ff_get_buffer will override its value based
     * on the last avpacket received which is not in sync with the frame:
     *   * N avpackets can be pushed before 1 frame is actually returned
     *   * 0-sized avpackets are pushed to flush remaining frames at EOS */
    set_packet_props(avctx, s, info, frame);
    frame->pkt_dts = AV_NOPTS_VALUE;

    av_log(avctx, AV_LOG_TRACE,
            "Frame: width=%d stride=%d height=%d slice-height=%d "
            "crop-top=%d crop-bottom=%d crop-left=%d crop-right=%d encoder=%s "
            "destination linesizes=%d,%d,%d\n" ,
            avctx->width, s->stride, avctx->height, s->slice_height,
            s->crop_top, s->crop_bottom, s->crop_left, s->crop_right, s->codec_name,
            frame->linesize[0], frame->linesize[1], frame->linesize[2]);

    switch (s->color_format) {
    case COLOR_FormatYUV420Planar:
        ff_mediacodec_sw_buffer_copy_yuv420_planar(avctx, s, data, size, info, frame);
        break;
    case COLOR_FormatYUV420SemiPlanar:
    case COLOR_QCOM_FormatYUV420SemiPlanar:
    case COLOR_QCOM_FormatYUV420SemiPlanar32m:
        ff_mediacodec_sw_buffer_copy_yuv420_semi_planar(avctx, s, data, size, info, frame);
        break;
    case COLOR_TI_FormatYUV420PackedSemiPlanar:
    case COLOR_TI_FormatYUV420PackedSemiPlanarInterlaced:
        ff_mediacodec_sw_buffer_copy_yuv420_packed_semi_planar(avctx, s, data, size, info, frame);
        break;
    case COLOR_QCOM_FormatYUV420PackedSemiPlanar64x32Tile2m8ka:
        ff_mediacodec_sw_buffer_copy_yuv420_packed_semi_planar_64x32Tile2m8ka(avctx, s, data, size, info, frame);
        break;
    case COLOR_FormatYUVP010:
        ret = ff_mediacodec_sw_buffer_copy_p010(avctx, s, data, size, info, frame);
        if (ret < 0)
            goto done;
        break;
    default:
        av_log(avctx, AV_LOG_ERROR, "Unsupported color format 0x%x (value=%d)\n",
            s->color_format, s->color_format);
        ret = AVERROR(EINVAL);
        goto done;
    }

    ret = 0;
done:
    status = ff_AMediaCodec_releaseOutputBuffer(s->codec, index, 0);
    if (status < 0) {
        av_log(avctx, AV_LOG_ERROR, "Failed to release output buffer\n");
        ret = AVERROR_EXTERNAL;
    }

    return ret;
}

static int mediacodec_wrap_sw_buffer(AVCodecContext *avctx,
                                     MediaCodecDecContext *s,
                                     uint8_t *data,
                                     size_t size,
                                     ssize_t index,
                                     FFAMediaCodecBufferInfo *info,
                                     AVFrame *frame)
{
    if (avctx->codec_type == AVMEDIA_TYPE_AUDIO)
        return mediacodec_wrap_sw_audio_buffer(avctx, s, data, size, index, info, frame);
    else if (avctx->codec_type == AVMEDIA_TYPE_VIDEO)
        return mediacodec_wrap_sw_video_buffer(avctx, s, data, size, index, info, frame);
    else
        av_assert0(0);
}

#define AMEDIAFORMAT_GET_INT32(name, key, mandatory) do {                              \
    int32_t value = 0;                                                                 \
    if (ff_AMediaFormat_getInt32(s->format, key, &value)) {                            \
        (name) = value;                                                                \
    } else if (mandatory) {                                                            \
        av_log(avctx, AV_LOG_ERROR, "Could not get %s from format %s\n", key, format); \
        ret = AVERROR_EXTERNAL;                                                        \
        goto fail;                                                                     \
    } else {                                                                           \
        (name) = 0;                                                                    \
    }                                                                                  \
} while (0)                                                                            \

/* Without a color description in the stream, MediaCodec does not say so but
 * reports a guess based on the resolution. Several AVCodecContext values also
 * share one MediaFormat value. So keep what the stream says, and only replace
 * it if the codec reports something that contradicts it. */
#define UPDATE_COLOR(field, type, name, value) do {                             \
    int current = ff_AMediaFormat ## type ## _from_ ## name(avctx->field);      \
    if (value && current && value != current &&                                 \
        ff_AMediaFormat ## type ## _to_ ## name(value))                         \
        avctx->field = ff_AMediaFormat ## type ## _to_ ## name(value);          \
} while (0)

static void mediacodec_dec_update_color(AVCodecContext *avctx, int range,
                                        int standard, int transfer)
{
    UPDATE_COLOR(color_range,     ColorRange,    AVColorRange,     range);
    UPDATE_COLOR(colorspace,      ColorStandard, AVColorSpace,     standard);
    UPDATE_COLOR(color_primaries, ColorStandard, AVColorPrimaries, standard);
    UPDATE_COLOR(color_trc,       ColorTransfer, AVColorTransfer,  transfer);
}

static int mediacodec_dec_parse_video_format(AVCodecContext *avctx, MediaCodecDecContext *s)
{
    int ret = 0;
    int width = 0;
    int height = 0;
    int color_range = 0;
    int color_standard = 0;
    int color_transfer = 0;
    char *format = NULL;

    if (!s->format) {
        av_log(avctx, AV_LOG_ERROR, "Output MediaFormat is not set\n");
        return AVERROR(EINVAL);
    }

    format = ff_AMediaFormat_toString(s->format);
    if (!format) {
        return AVERROR_EXTERNAL;
    }
    av_log(avctx, AV_LOG_DEBUG, "Parsing MediaFormat %s\n", format);

    /* Mandatory fields */
    AMEDIAFORMAT_GET_INT32(s->width,  "width", 1);
    AMEDIAFORMAT_GET_INT32(s->height, "height", 1);

    AMEDIAFORMAT_GET_INT32(s->stride, "stride", 0);
    s->stride = s->stride > 0 ? s->stride : s->width;

    AMEDIAFORMAT_GET_INT32(s->slice_height, "slice-height", 0);

    if (strstr(s->codec_name, "OMX.Nvidia.") && s->slice_height == 0) {
        s->slice_height = FFALIGN(s->height, 16);
    } else if (strstr(s->codec_name, "OMX.SEC.avc.dec")) {
        s->slice_height = avctx->height;
        s->stride = avctx->width;
    } else if (strstr(s->codec_name, "OMX.MTK.VIDEO.DECODER.MPEG2")) {
        s->slice_height = s->height;
    } else if (s->slice_height == 0) {
        s->slice_height = s->height;
    }

    AMEDIAFORMAT_GET_INT32(s->color_format, "color-format", 1);
    avctx->pix_fmt = mcdec_map_color_format(avctx, s, s->color_format);
    if (avctx->pix_fmt == AV_PIX_FMT_NONE) {
        av_log(avctx, AV_LOG_ERROR, "Output color format is not supported\n");
        ret = AVERROR(EINVAL);
        goto fail;
    }

    if (s->color_format == COLOR_FormatYUVP010)
        s->stride = FFMAX(s->stride, s->width * 2);

    /* Until the codec signals a format change, the output format is the one
     * set up by configure(), before the codec has seen any input. Its crop
     * rectangle, display size and color description do not describe the
     * stream, so keep the values set by the caller. The fields above
     * describe the configured output buffers and always apply.
     */
    if (!s->has_output_format) {
        av_freep(&format);
        return 0;
    }

    if (s->p010 && !s->surface && s->color_format != COLOR_FormatYUVP010) {
        av_log(avctx, AV_LOG_WARNING, "%s does not output P010 (color format 0x%x), "
               "the video is reduced to 8 bits\n", s->codec_name, s->color_format);
        avctx->bits_per_raw_sample = 8;
        s->p010 = false;
    }

    /* Optional fields */
    AMEDIAFORMAT_GET_INT32(s->crop_top,    "crop-top",    0);
    AMEDIAFORMAT_GET_INT32(s->crop_bottom, "crop-bottom", 0);
    AMEDIAFORMAT_GET_INT32(s->crop_left,   "crop-left",   0);
    AMEDIAFORMAT_GET_INT32(s->crop_right,  "crop-right",  0);

    // Try "crop" for NDK
    if (!(s->crop_right && s->crop_bottom) && s->use_ndk_codec)
        ff_AMediaFormat_getRect(s->format, "crop", &s->crop_left, &s->crop_top, &s->crop_right, &s->crop_bottom);

    if (s->crop_right && s->crop_bottom) {
        width = s->crop_right + 1 - s->crop_left;
        height = s->crop_bottom + 1 - s->crop_top;
    } else {
        /* TODO: NDK MediaFormat should try getRect() first.
         * Try crop-width/crop-height, it works on NVIDIA Shield.
         */
        AMEDIAFORMAT_GET_INT32(width,  "crop-width",  0);
        AMEDIAFORMAT_GET_INT32(height, "crop-height", 0);
    }
    if (!width || !height) {
        width = s->width;
        height = s->height;
    }

    AMEDIAFORMAT_GET_INT32(s->display_width,  "display-width",  0);
    AMEDIAFORMAT_GET_INT32(s->display_height, "display-height", 0);

    if (s->display_width && s->display_height) {
        AVRational sar = av_div_q(
            (AVRational){ s->display_width, s->display_height },
            (AVRational){ width, height });
        ff_set_sar(avctx, sar);
    }

    AMEDIAFORMAT_GET_INT32(color_range,    "color-range",    0);
    AMEDIAFORMAT_GET_INT32(color_standard, "color-standard", 0);
    AMEDIAFORMAT_GET_INT32(color_transfer, "color-transfer", 0);
    mediacodec_dec_update_color(avctx, color_range, color_standard, color_transfer);

    av_log(avctx, AV_LOG_INFO,
        "Output crop parameters top=%d bottom=%d left=%d right=%d, "
        "resulting dimensions width=%d height=%d\n",
        s->crop_top, s->crop_bottom, s->crop_left, s->crop_right,
        width, height);

    av_freep(&format);
    return ff_set_dimensions(avctx, width, height);
fail:
    av_freep(&format);
    return ret;
}

static int mediacodec_dec_parse_audio_format(AVCodecContext *avctx, MediaCodecDecContext *s)
{
    int ret = 0;
    int sample_rate = 0;
    int channel_count = 0;
    int channel_mask = 0;
    int pcm_encoding = 0;
    char *format = NULL;

    if (!s->format) {
        av_log(avctx, AV_LOG_ERROR, "Output MediaFormat is not set\n");
        return AVERROR(EINVAL);
    }

    format = ff_AMediaFormat_toString(s->format);
    if (!format) {
        return AVERROR_EXTERNAL;
    }
    av_log(avctx, AV_LOG_DEBUG, "Parsing MediaFormat %s\n", format);

    /* Mandatory fields */
    AMEDIAFORMAT_GET_INT32(channel_count, "channel-count", 1);
    AMEDIAFORMAT_GET_INT32(sample_rate,   "sample-rate",   1);

    AMEDIAFORMAT_GET_INT32(pcm_encoding, "pcm-encoding", 0);
    if (pcm_encoding)
        avctx->sample_fmt  = mcdec_map_pcm_format(avctx, s, pcm_encoding);
    else
        avctx->sample_fmt = AV_SAMPLE_FMT_S16;

    avctx->sample_rate = sample_rate;

    AMEDIAFORMAT_GET_INT32(channel_mask, "channel-mask", 0);
    if (channel_mask)
        av_channel_layout_from_mask(&avctx->ch_layout, mcdec_map_channel_mask(avctx, channel_mask));
    else
        av_channel_layout_default(&avctx->ch_layout, channel_count);

    av_log(avctx, AV_LOG_INFO,
        "Output parameters channel-count=%d channel-layout=%x sample-rate=%d\n",
        channel_count, channel_mask, sample_rate);

fail:
    av_freep(&format);
    return ret;
}

static int mediacodec_dec_parse_format(AVCodecContext *avctx, MediaCodecDecContext *s)
{
    if (avctx->codec_type == AVMEDIA_TYPE_AUDIO)
        return mediacodec_dec_parse_audio_format(avctx, s);
    else if (avctx->codec_type == AVMEDIA_TYPE_VIDEO)
        return mediacodec_dec_parse_video_format(avctx, s);
    else
        av_assert0(0);
}

static int mediacodec_dec_flush_codec(AVCodecContext *avctx, MediaCodecDecContext *s)
{
    FFAMediaCodec *codec = s->codec;
    MediaCodecDecQueue *q = s->queue;
    int status;

    if (s->zero_copy) {
        /* A flush takes the pictures of all frames that are in use. Wait until
         * they are rendered, which other threads take care of in ffmpeg. */
        for (int i = 0; i < 2000 && atomic_load(&s->hw_buffer_count) > 0; i++)
            av_usleep(5000);
        if (atomic_load(&s->hw_buffer_count) > 0)
            av_log(avctx, AV_LOG_WARNING, "Flushing with %d frame(s) in use, which cannot "
                   "be rendered any more\n", atomic_load(&s->hw_buffer_count));
        ff_mutex_lock(&q->switch_lock);
    }

    s->output_buffer_count = 0;

    s->draining = 0;
    s->flushing = 0;
    s->eos = 0;
    atomic_fetch_add(&s->serial, 1);
    atomic_init(&s->hw_buffer_count, 0);
    s->current_input_buffer = -1;

    status = ff_AMediaCodec_flush(codec);
    if (status < 0)
        av_log(avctx, AV_LOG_ERROR, "Failed to flush codec\n");

    if (q && status >= 0) {
        ff_mutex_lock(&q->mutex);
        queue_reset(q);
        kept_drop(q, SIZE_MAX);
        q->refeed = q->match = q->popped = q->unordered = false;
        q->last_pts   = INT64_MIN;
        q->nb_waiting = 0;
        ff_mutex_unlock(&q->mutex);

        /* In asynchronous mode the codec stays idle until it is started again */
        status = ff_AMediaCodec_start(codec);
        if (status < 0)
            av_log(avctx, AV_LOG_ERROR, "Failed to resume codec after flushing\n");
    }

    if (s->zero_copy)
        ff_mutex_unlock(&q->switch_lock);

    return status < 0 ? AVERROR_EXTERNAL : 0;
}

static int mediacodec_dec_get_video_codec(AVCodecContext *avctx, MediaCodecDecContext *s,
                                          const char *mime, FFAMediaFormat *format)
{
    int profile;

    enum AVPixelFormat pix_fmt;
    static const enum AVPixelFormat pix_fmts[] = {
        AV_PIX_FMT_MEDIACODEC,
        AV_PIX_FMT_NONE,
    };

    pix_fmt = ff_get_format(avctx, pix_fmts);
    if (pix_fmt == AV_PIX_FMT_MEDIACODEC) {
        AVMediaCodecContext *user_ctx = avctx->hwaccel_context;

        if (avctx->hw_device_ctx) {
            AVHWDeviceContext *device_ctx = (AVHWDeviceContext*)(avctx->hw_device_ctx->data);
            if (device_ctx->type == AV_HWDEVICE_TYPE_MEDIACODEC) {
                if (device_ctx->hwctx) {
                    AVMediaCodecDeviceContext *mediacodec_ctx = (AVMediaCodecDeviceContext *)device_ctx->hwctx;
                    s->surface = ff_mediacodec_surface_ref(mediacodec_ctx->surface, mediacodec_ctx->native_window, avctx);
                    av_log(avctx, AV_LOG_INFO, "Using surface %p\n", s->surface);
                }
            }
        }

        if (!s->surface && user_ctx && user_ctx->surface) {
            s->surface = ff_mediacodec_surface_ref(user_ctx->surface, NULL, avctx);
            av_log(avctx, AV_LOG_INFO, "Using surface %p\n", s->surface);
        }
    }

    if (s->surface) {
        s->zero_copy = false;   // the caller has chosen a window
    } else if (s->zero_copy) {
        if (!s->use_ndk_codec) {
            av_log(avctx, AV_LOG_ERROR, "Zero-copy needs the NDK backend\n");
            return AVERROR(ENOSYS);
        }
        s->surface = ff_mediacodec_surface_create_placeholder(avctx->width, avctx->height, avctx);
        if (!s->surface)
            return AVERROR_EXTERNAL;
    }

    profile = ff_AMediaCodecProfile_getProfileFromAVCodecContext(avctx);
    if (profile < 0) {
        av_log(avctx, AV_LOG_WARNING, "Unsupported or unknown profile\n");
    }

    if (s->requested_name) {
        s->codec_name = av_strdup(s->requested_name);
        if (!s->codec_name)
            return AVERROR(ENOMEM);
    } else if (!s->use_ndk_codec || av_jni_get_java_vm(avctx)) {
        /* The codec list is only available through Java */
        s->codec_name = ff_AMediaCodecList_getCodecNameByType(mime, profile, 0, avctx);
        if (!s->codec_name && (avctx->hwaccel_flags & AV_HWACCEL_FLAG_ALLOW_PROFILE_MISMATCH)) {
            profile = -1;
            s->codec_name = ff_AMediaCodecList_getCodecNameByType(mime, profile, 0, avctx);
        }
    }
    if (!s->codec_name) {
        // getCodecNameByType() can fail due to missing JVM, while NDK
        // mediacodec can be used without JVM.
        if (!s->use_ndk_codec) {
            av_log(avctx, AV_LOG_ERROR, "Failed to getCodecNameByType(%s, %d)\n", mime, profile);
            return AVERROR_EXTERNAL;
        }
        av_log(avctx, AV_LOG_VERBOSE, "Letting the system choose a decoder for %s\n", mime);
    } else {
        av_log(avctx, AV_LOG_DEBUG, "Found decoder %s\n", s->codec_name);
    }

    if (s->codec_name)
        s->codec = ff_AMediaCodec_createCodecByName(s->codec_name, s->use_ndk_codec);
    else {
        s->codec = ff_AMediaCodec_createDecoderByType(mime, s->use_ndk_codec);
        if (s->codec) {
            s->codec_name = ff_AMediaCodec_getName(s->codec);
            if (!s->codec_name)
                s->codec_name = av_strdup(mime);
        }
    }
    if (!s->codec) {
        av_log(avctx, AV_LOG_ERROR, "Failed to create media decoder for type %s and name %s\n",
               mime, s->codec_name ? s->codec_name : "(any)");
        return AVERROR_EXTERNAL;
    }

    if (!s->codec_name)
        return AVERROR(ENOMEM);
    if (av_strstart(s->codec_name, "c2.android.", NULL) ||
        av_strstart(s->codec_name, "OMX.google.", NULL))
        av_log(avctx, AV_LOG_WARNING, "%s is a software decoder\n", s->codec_name);

    return 0;
}

static int mediacodec_dec_get_audio_codec(AVCodecContext *avctx, MediaCodecDecContext *s,
                                          const char *mime, FFAMediaFormat *format)
{
    s->codec = ff_AMediaCodec_createDecoderByType(mime, s->use_ndk_codec);
    if (!s->codec) {
        av_log(avctx, AV_LOG_ERROR, "Failed to create media decoder for mime %s\n", mime);
        return AVERROR_EXTERNAL;
    }

    s->codec_name = ff_AMediaCodec_getName(s->codec);
    if (!s->codec_name) {
        s->codec_name = av_strdup(mime);
        if (!s->codec_name)
            return AVERROR(ENOMEM);
    }

    return 0;
}

int ff_mediacodec_dec_init(AVCodecContext *avctx, MediaCodecDecContext *s,
                           const char *mime, FFAMediaFormat *format)
{
    int ret;
    int status;

    atomic_init(&s->refcount, 1);
    atomic_init(&s->hw_buffer_count, 0);
    atomic_init(&s->serial, 1);
    s->current_input_buffer = -1;

    if (avctx->codec_type == AVMEDIA_TYPE_AUDIO)
        ret = mediacodec_dec_get_audio_codec(avctx, s, mime, format);
    else if (avctx->codec_type == AVMEDIA_TYPE_VIDEO)
        ret = mediacodec_dec_get_video_codec(avctx, s, mime, format);
    else
        av_assert0(0);
    if (ret < 0)
        goto fail;

    /* Left alone, codecs convert 10-bit video to 8 bits in memory. With a surface
     * there is nothing to ask for, the pictures stay in the codec's own format. */
    if (avctx->codec_type != AVMEDIA_TYPE_VIDEO || s->surface ||
        avctx->bits_per_raw_sample <= 8)
        s->p010 = false;
    else if (s->p010)
        ff_AMediaFormat_setInt32(format, "color-format", COLOR_FormatYUVP010);
    else
        avctx->bits_per_raw_sample = 8;

    if (s->zero_copy || (s->async && s->use_ndk_codec && !s->surface &&
                         avctx->codec_type == AVMEDIA_TYPE_VIDEO)) {
        ret = queue_init(s);
        if (ret < 0 && s->zero_copy) {
            av_log(avctx, AV_LOG_ERROR, "Zero-copy needs Android 9\n");
            s->zero_copy = false;
            goto fail;
        }
        if (ret < 0)
            av_log(avctx, AV_LOG_VERBOSE, "No async mode (%s), polling the codec instead\n",
                   av_err2str(ret));
    }

    status = ff_AMediaCodec_configure(s->codec, format, s->surface, NULL, 0);
    if (status < 0) {
        char *desc = ff_AMediaFormat_toString(format);
        av_log(avctx, AV_LOG_ERROR,
            "Failed to configure codec %s (status = %d) with format %s\n",
            s->codec_name, status, desc);
        av_freep(&desc);
        if (s->p010)
            av_log(avctx, AV_LOG_ERROR, "The codec may not support P010 output. "
                   "-p010 0 lets it reduce the video to 8 bits.\n");

        ret = AVERROR_EXTERNAL;
        goto fail;
    }

    status = ff_AMediaCodec_start(s->codec);
    if (status < 0) {
        char *desc = ff_AMediaFormat_toString(format);
        av_log(avctx, AV_LOG_ERROR,
            "Failed to start codec %s (status = %d) with format %s\n",
            s->codec_name, status, desc);
        av_freep(&desc);
        ret = AVERROR_EXTERNAL;
        goto fail;
    }

    if (avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        s->format = ff_AMediaCodec_getOutputFormat(s->codec);
        if (s->format) {
            if ((ret = mediacodec_dec_parse_format(avctx, s)) < 0) {
                av_log(avctx, AV_LOG_ERROR,
                    "Failed to configure context\n");
                goto fail;
            }
        }
    }

    av_log(avctx, AV_LOG_DEBUG, "MediaCodec %p started successfully\n", s->codec);

    return 0;

fail:
    av_log(avctx, AV_LOG_ERROR, "MediaCodec %p failed to start\n", s->codec);
    ff_mediacodec_dec_close(avctx, s);
    return ret;
}

static int mediacodec_dec_send_packet(AVCodecContext *avctx, MediaCodecDecContext *s,
                                      AVPacket *pkt, bool wait)
{
    /* With zero-copy, keep what has to be sent again when a window is attached */
    MediaCodecDecQueue *keep = s->zero_copy && !s->queue->attached ? s->queue : NULL;
    int offset = 0;
    int need_draining = 0;
    uint8_t *data;
    size_t size;
    FFAMediaCodec *codec = s->codec;
    int status;
    int64_t input_dequeue_timeout_us = wait ? INPUT_DEQUEUE_TIMEOUT_US : 0;
    int64_t pts;

    if (s->flushing) {
        av_log(avctx, AV_LOG_ERROR, "Decoder is flushing and cannot accept new buffer "
                                    "until all output buffers have been released\n");
        return AVERROR_EXTERNAL;
    }

    if (pkt->size == 0) {
        need_draining = 1;
    }

    if (s->draining && s->eos) {
        return AVERROR_EOF;
    }

    while (offset < pkt->size || (need_draining && !s->draining)) {
        ssize_t index = s->current_input_buffer;
        if (index < 0) {
            if (s->zero_copy)
                queue_work(s);
            index = s->queue ? queue_take_input(s, input_dequeue_timeout_us) :
                               ff_AMediaCodec_dequeueInputBuffer(codec, input_dequeue_timeout_us);
            if (ff_AMediaCodec_infoTryAgainLater(codec, index)) {
                av_log(avctx, AV_LOG_TRACE, "No input buffer available, try again later\n");
                break;
            }

            if (index < 0) {
                av_log(avctx, AV_LOG_ERROR, "Failed to dequeue input buffer (status=%zd)\n", index);
                return AVERROR_EXTERNAL;
            }
        }
        s->current_input_buffer = -1;

        data = ff_AMediaCodec_getInputBuffer(codec, index, &size);
        if (!data) {
            av_log(avctx, AV_LOG_ERROR, "Failed to get input buffer\n");
            return AVERROR_EXTERNAL;
        }

        pts = pkt->pts;
        if (pts == AV_NOPTS_VALUE && pkt->size) {
            /* Codecs need one to tell the frames apart, so make one up. It has to be
             * small, some drivers do not keep all bits. */
            if (!s->warned_no_pts)
                av_log(avctx, AV_LOG_VERBOSE, "The input has packets without a timestamp\n");
            s->warned_no_pts = true;
            if (keep)
                keep->unordered = true;
            pts = s->nb_sent ? s->sent[(s->nb_sent - 1) % FF_ARRAY_ELEMS(s->sent)].pts + 1 : 1;
        } else if (pts == AV_NOPTS_VALUE) {     // the end of the stream
            pts = 0;
        } else if (pts && avctx->pkt_timebase.num && avctx->pkt_timebase.den) {
            pts = av_rescale_q(pts, avctx->pkt_timebase, AV_TIME_BASE_Q);
        }
        if (pkt->size) {
            const int n = s->nb_sent++ % FF_ARRAY_ELEMS(s->sent);
            s->sent[n].pts      = pts;
            s->sent[n].duration = pkt->duration;
            s->sent[n].made_up  = pkt->pts == AV_NOPTS_VALUE;
            s->sent[n].discard  = pkt->flags & AV_PKT_FLAG_DISCARD;
        }

        if (need_draining) {
            uint32_t flags = ff_AMediaCodec_getBufferFlagEndOfStream(codec);

            av_log(avctx, AV_LOG_DEBUG, "Sending End Of Stream signal\n");

            status = ff_AMediaCodec_queueInputBuffer(codec, index, 0, 0, pts, flags);
            if (status < 0) {
                av_log(avctx, AV_LOG_ERROR, "Failed to queue input empty buffer (status = %d)\n", status);
                return AVERROR_EXTERNAL;
            }

            av_log(avctx, AV_LOG_TRACE,
                   "Queued empty EOS input buffer %zd with flags=%d\n", index, flags);

            s->draining = 1;
            return keep ? keep_packet(keep, pkt, NULL, 0, pts, flags, false) : 0;
        }

        size = FFMIN(pkt->size - offset, size);
        memcpy(data, pkt->data + offset, size);

        status = ff_AMediaCodec_queueInputBuffer(codec, index, 0, size, pts, 0);
        if (status < 0) {
            av_log(avctx, AV_LOG_ERROR, "Failed to queue input buffer (status = %d)\n", status);
            return AVERROR_EXTERNAL;
        }
        if (keep) {
            status = keep_packet(keep, pkt, pkt->data + offset, size, pts, 0,
                                 !offset && is_start_picture(avctx, pkt));
            if (status < 0)
                return status;
        }
        offset += size;

        av_log(avctx, AV_LOG_TRACE,
               "Queued input buffer %zd size=%zd ts=%"PRIi64"\n", index, size, pts);
    }

    if (offset == 0)
        return AVERROR(EAGAIN);
    return offset;
}

int ff_mediacodec_dec_send(AVCodecContext *avctx, MediaCodecDecContext *s,
                           AVPacket *pkt, bool wait)
{
    MediaCodecDecQueue *q = s->queue;
    int ret;

    if (!s->zero_copy)
        return mediacodec_dec_send_packet(avctx, s, pkt, wait);

    /* A window can be attached on another thread at any time, which makes all
     * buffers invalid. Let that happen either before this packet or after it. */
    ff_mutex_lock(&q->switch_lock);
    if (s->input_serial != q->serial)
        s->current_input_buffer = -1;
    ret = mediacodec_dec_send_packet(avctx, s, pkt, wait);
    ff_mutex_unlock(&q->switch_lock);

    return ret;
}

static int mediacodec_dec_receive_output(AVCodecContext *avctx, MediaCodecDecContext *s,
                                         AVFrame *frame, bool wait, bool *timed_out)
{
    int ret;
    uint8_t *data;
    ssize_t index;
    size_t size;
    FFAMediaCodec *codec = s->codec;
    FFAMediaCodecBufferInfo info = { 0 };
    FFAMediaFormat *new_format = NULL;
    int status;
    int64_t output_dequeue_timeout_us = OUTPUT_DEQUEUE_TIMEOUT_US;

    if (s->draining && s->eos) {
        return AVERROR_EOF;
    }

    if (s->draining) {
        /* If the codec is flushing or need to be flushed, block for a fair
         * amount of time to ensure we got a frame */
        output_dequeue_timeout_us = OUTPUT_DEQUEUE_BLOCK_TIMEOUT_US;
    } else if ((s->output_buffer_count == 0 && !s->queue) || !wait) {
        /* If the codec hasn't produced any frames, do not block so we
         * can push data to it as fast as possible, and get the first
         * frame */
        output_dequeue_timeout_us = 0;
    }

    index = mediacodec_dec_dequeue_output(s, &info, &new_format, output_dequeue_timeout_us);
    if (index == INFO_END_OF_STREAM) {
        s->eos = 1;
    } else if (index >= 0) {
        av_log(avctx, AV_LOG_TRACE, "Got output buffer %zd"
                " offset=%" PRIi32 " size=%" PRIi32 " ts=%" PRIi64
                " flags=%" PRIu32 "\n", index, info.offset, info.size,
                info.presentationTimeUs, info.flags);

        if (info.flags & ff_AMediaCodec_getBufferFlagEndOfStream(codec)) {
            s->eos = 1;
        }

        if (info.size) {
            if (s->format && !s->has_output_format) {
                /* No format change preceded the first output buffer, so the
                 * initial output format describes the decoded frames. Only
                 * video fetches that format at init.
                 */
                s->has_output_format = true;
                if ((ret = mediacodec_dec_parse_format(avctx, s)) < 0) {
                    av_log(avctx, AV_LOG_ERROR, "Failed to parse output format\n");
                    ff_AMediaCodec_releaseOutputBuffer(codec, index, 0);
                    return ret;
                }
            }

            if (s->surface) {
                if ((ret = mediacodec_wrap_hw_buffer(avctx, s, index, &info, frame)) < 0) {
                    av_log(avctx, AV_LOG_ERROR, "Failed to wrap MediaCodec buffer\n");
                    return ret;
                }
            } else {
                data = ff_AMediaCodec_getOutputBuffer(codec, index, &size);
                if (!data) {
                    av_log(avctx, AV_LOG_ERROR, "Failed to get output buffer\n");
                    return AVERROR_EXTERNAL;
                }

                if ((ret = mediacodec_wrap_sw_buffer(avctx, s, data, size, index, &info, frame)) < 0) {
                    av_log(avctx, AV_LOG_ERROR, "Failed to wrap MediaCodec buffer\n");
                    return ret;
                }
            }

            s->output_buffer_count++;
            return 0;
        } else {
            status = ff_AMediaCodec_releaseOutputBuffer(codec, index, 0);
            if (status < 0) {
                av_log(avctx, AV_LOG_ERROR, "Failed to release output buffer\n");
            }
        }

    } else if (ff_AMediaCodec_infoOutputFormatChanged(codec, index)) {
        char *format = NULL;

        if (s->format) {
            status = ff_AMediaFormat_delete(s->format);
            if (status < 0) {
                av_log(avctx, AV_LOG_ERROR, "Failed to delete MediaFormat %p\n", s->format);
            }
        }

        s->format = new_format;
        s->has_output_format = true;
        if (!s->format) {
            av_log(avctx, AV_LOG_ERROR, "Failed to get output format\n");
            return AVERROR_EXTERNAL;
        }

        format = ff_AMediaFormat_toString(s->format);
        if (!format) {
            return AVERROR_EXTERNAL;
        }
        av_log(avctx, AV_LOG_INFO, "Output MediaFormat changed to %s\n", format);
        av_freep(&format);

        if ((ret = mediacodec_dec_parse_format(avctx, s)) < 0) {
            return ret;
        }

    } else if (ff_AMediaCodec_infoOutputBuffersChanged(codec, index)) {
        ff_AMediaCodec_cleanOutputBuffers(codec);
    } else if (ff_AMediaCodec_infoTryAgainLater(codec, index)) {
        *timed_out = true;
        if (s->draining) {
            av_log(avctx, AV_LOG_VERBOSE, "No output buffer within %" PRIi64 "ms "
                                          "while draining remaining frames\n",
                                          output_dequeue_timeout_us / 1000);
        } else {
            av_log(avctx, AV_LOG_TRACE, "No output buffer available, try again later\n");
        }
    } else {
        av_log(avctx, AV_LOG_ERROR, "Failed to dequeue output buffer (status=%zd)\n", index);
        /* The codec is dead and fails every call from now on. Report that once
         * and then the end of the stream, or a caller that carries on after
         * errors would never come to an end. */
        s->draining = s->eos = 1;
        return AVERROR_EXTERNAL;
    }

    if (s->draining && s->eos)
        return AVERROR_EOF;
    return AVERROR(EAGAIN);
}

int ff_mediacodec_dec_receive(AVCodecContext *avctx, MediaCodecDecContext *s,
                              AVFrame *frame, bool wait)
{
    int timeouts = 0;
    int ret;

    /* Once draining has started the caller has no input left to send, so it
     * must get a frame, the end of the stream or an error, but never EAGAIN.
     * A change of the output format is neither, and with a very short stream
     * the codec signals it after the end of the input. */
    do {
        bool timed_out = false;

        ret = mediacodec_dec_receive_output(avctx, s, frame, wait, &timed_out);
        /* With zero-copy, the codec may just be waiting for the frames in use */
        if (!timed_out || (s->zero_copy && atomic_load(&s->hw_buffer_count) > 0))
            timeouts = s->idle_timeouts = 0;
        else
            timeouts++;
    } while (ret == AVERROR(EAGAIN) && s->draining && timeouts < DRAIN_MAX_TIMEOUTS);

    /* The caller only waits for output if the codec does not take input either */
    if (s->queue && ret == AVERROR(EAGAIN) && !s->draining && wait && timeouts &&
        ++s->idle_timeouts > IDLE_MAX_TIMEOUTS) {
        av_log(avctx, AV_LOG_ERROR, "%s has stopped working%s\n", s->codec_name,
               s->zero_copy ? ", or whoever uses its frames has" : "");
        s->draining = s->eos = 1;
        return AVERROR_EXTERNAL;
    }

    if (ret == AVERROR(EAGAIN) && s->draining) {
        av_log(avctx, AV_LOG_ERROR, "%s stopped producing output before the end "
               "of the stream, the remaining frames are lost\n", s->codec_name);
        s->eos = 1;
        return AVERROR_EXTERNAL;
    }

    return ret;
}

/*
* ff_mediacodec_dec_flush returns 0 if the flush cannot be performed on
* the codec (because the user retains frames). The codec stays in the
* flushing state.
*
* ff_mediacodec_dec_flush returns 1 if the flush can actually be
* performed on the codec. The codec leaves the flushing state and can
* process again packets.
*
* ff_mediacodec_dec_flush returns a negative value if an error has
* occurred.
*/
int ff_mediacodec_dec_flush(AVCodecContext *avctx, MediaCodecDecContext *s)
{
    if (!s->surface || !s->delay_flush || atomic_load(&s->refcount) == 1) {
        int ret;

        /* No frames (holding a reference to the codec) are retained by the
         * user, thus we can flush the codec and returns accordingly */
        if ((ret = mediacodec_dec_flush_codec(avctx, s)) < 0) {
            return ret;
        }

        return 1;
    }

    s->flushing = 1;
    return 0;
}

int ff_mediacodec_dec_close(AVCodecContext *avctx, MediaCodecDecContext *s)
{
    if (!s)
        return 0;

    if (s->codec) {
        bool consumer = false;

        /* After a picture was rendered, the consumer still has to read it, and it is in a
         * buffer of this codec. Encoders can fail if the codec is stopped before that. The
         * consumer has a reference, so the codec is deleted once it is done, too. */
        if (s->zero_copy && s->queue) {
            ff_mutex_lock(&s->queue->mutex);
            consumer = s->queue->attached && !s->queue->stopped;
            ff_mutex_unlock(&s->queue->mutex);
        }

        if (consumer) {
            av_log(avctx, AV_LOG_DEBUG, "Not stopping MediaCodec (its pictures are still in use)\n");
        } else if (atomic_load(&s->hw_buffer_count) == 0) {
            ff_AMediaCodec_stop(s->codec);
            av_log(avctx, AV_LOG_DEBUG, "MediaCodec %p stopped\n", s->codec);
        } else {
            av_log(avctx, AV_LOG_DEBUG, "Not stopping MediaCodec (there are buffers pending)\n");
        }
    }

    ff_mediacodec_dec_unref(s);

    return 0;
}

int ff_mediacodec_dec_is_flushing(AVCodecContext *avctx, MediaCodecDecContext *s)
{
    return s->flushing;
}
