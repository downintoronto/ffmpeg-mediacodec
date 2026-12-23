/*
 * Android MediaCodec encoders
 *
 * Copyright (c) 2022 Zhao Zhili <zhilizhao@tencent.com>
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

#include "config_components.h"

#include "libavutil/avassert.h"
#include "libavutil/fifo.h"
#include "libavutil/avstring.h"
#include "libavutil/hwcontext_mediacodec.h"
#include "libavutil/imgutils.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/thread.h"
#include "libavutil/time.h"
#include "libavutil/timestamp.h"

#include "avcodec.h"
#include "bsf.h"
#include "codec_internal.h"
#include "dts_gen.h"
#include "encode.h"
#include "hwconfig.h"
#include "jni.h"
#include "mediacodec.h"
#include "mediacodec_wrapper.h"
#include "mediacodecdec_common.h"
#include "profiles.h"

#define INPUT_DEQUEUE_TIMEOUT_US 8000
#define OUTPUT_DEQUEUE_TIMEOUT_US 8000
#define DEFAULT_KEYFRAME_INTERVAL 6 // seconds
#define DEFAULT_MIN_QP 15           // see mediacodec_set_qp_range()
/* How long to wait for the next output at the end of the stream, in 1/10 seconds */
#define MAX_EOF_WAIT 100
/* The codec is dead if it takes no frame and returns none for so long */
#define MAX_STUCK_US 30000000
/* How long to wait for the last frames to arrive at the codec, see wait_for_frames() */
#define LAST_FRAME_WAIT_US 100000
/* How often to try again if no picture comes back at the start, see mediacodec_generate_extradata() */
#define MAX_DUMMY_TRIES 3
/* Frames after which there must have been some output, far more than any encoder
 * looks ahead */
#define MAX_FRAMES_WITHOUT_OUTPUT 120

/* Settings of Qualcomm's encoders */
#define KEY_BITRATE_BOOST "vendor.qti-ext-enc-bitrate-boost-margin.value"
#define KEY_CHROMA_OFFSET "vendor.qti-ext-enc-chroma-qp-offset.value"
#define CHROMA_QP_OFFSET_AUTO -13
/* They can also scale their input down, rotate and flip it */
#define KEY_SCALE_WIDTH  "vendor.qti-ext-down-scalar.output-width"
#define KEY_SCALE_HEIGHT "vendor.qti-ext-down-scalar.output-height"
#define KEY_MAX_SCALE    "vendor.qti-ext-enc-caps-preprocess.max-downscale-factor"
#define KEY_ROTATE       "vendor.qti-ext-enc-preprocess-rotate.angle"
#define KEY_FLIP         "vendor.qti-ext-enc-preprocess-mirror.flip"

enum BitrateMode {
    /* Constant quality mode */
    BITRATE_MODE_CQ = 0,
    /* Variable bitrate mode */
    BITRATE_MODE_VBR = 1,
    /* Constant bitrate mode */
    BITRATE_MODE_CBR = 2,
    /* Constant bitrate mode with frame drops */
    BITRATE_MODE_CBR_FD = 3,
};

/* Values of KEY_FLIP */
enum {
    FLIP_VERTICAL   = 1,
    FLIP_HORIZONTAL = 2,
};

typedef struct MediaCodecAsyncOutput {
    int32_t index;
    FFAMediaCodecBufferInfo buf_info;
    /* The payload, if it was collected and the buffer is back at the codec */
    uint8_t *data;
} MediaCodecAsyncOutput;

typedef struct MediaCodecEncContext {
    AVClass *avclass;
    FFAMediaCodec *codec;
    int use_ndk_codec;
    const char *name;
    FFANativeWindow *window;
    /* The input frames are rendered into our own window */
    int zero_copy;
    int attached;
    int eos;
    int64_t nb_sent;
    int64_t nb_collected;
    int64_t stuck_since;    // 0 if it is not
    int64_t nb_packets;

    /* What the codec is configured with. The size of the output, unless it
     * transforms the pictures or the size had to be aligned. */
    int width;
    int height;
    /* Size of the pictures that go into the codec */
    int in_width;
    int in_height;
    /* What the codec does to them: a rotation, then a flip */
    int scale_width;    // 0 without scaling
    int scale_height;
    int rotation;
    int flip;           // FLIP_*
    /* The part of the coded picture that is not padding. The size is 0 if the codec
     * takes care of that. */
    int crop_left;
    int crop_top;
    int crop_width;
    int crop_height;
    /* Layout of the input buffers, the stride in bytes */
    int stride;
    int slice_height;

    uint8_t *extradata;
    int extradata_size;
    int eof_sent;
    int flush_error;

    AVFrame *frame;
    AVBSFContext *bsf;
    FFDTSGen dts_gen;

    int bitrate_mode;
    int32_t bitrate;            ///< what the codec was asked for, 0 if that has no influence
    int level;
    int pts_as_dts;
    int extract_extradata;
    /* Only used to get the extradata for another encoder, with the same size */
    int is_helper;
    int reorder_delay;
    // Ref. MediaFormat KEY_OPERATING_RATE
    int operating_rate;
    int async_mode;

    AVMutex input_mutex;
    AVCond input_cond;
    AVFifo *input_index;

    AVMutex output_mutex;
    AVCond output_cond;
    int encode_status;
    AVFifo *async_output;

    /* Only for zero-copy, see collect_output() */
    pthread_t collector;
    int collecting;
    int stop_collecting;
    AVFifo *collected;

    int qp;
    int qp_i_min;
    int qp_p_min;
    int qp_b_min;
    int qp_i_max;
    int qp_p_max;
    int qp_b_max;
    int qp_i_init;
    int qp_p_init;
    int qp_b_init;
    int chroma_qp_offset;
    int bitrate_boost;
    AVDictionary *format_params;

    /* Pictures that were displayed before one that came out earlier */
    int64_t nb_b_frames;
    int64_t last_pts;
} MediaCodecEncContext;

enum {
    COLOR_FormatYUV420Planar                              = 0x13,
    COLOR_FormatYUV420SemiPlanar                          = 0x15,
    COLOR_FormatYUVP010                                   = 0x36,
    COLOR_FormatSurface                                   = 0x7F000789,
};

static const struct {
    int color_format;
    enum AVPixelFormat pix_fmt;
} color_formats[] = {
    { COLOR_FormatYUV420Planar,         AV_PIX_FMT_YUV420P },
    { COLOR_FormatYUV420SemiPlanar,     AV_PIX_FMT_NV12    },
    { COLOR_FormatYUVP010,              AV_PIX_FMT_P010    },
    { COLOR_FormatSurface,              AV_PIX_FMT_MEDIACODEC },
};

static const enum AVPixelFormat pix_fmts_8bit[] = {
    AV_PIX_FMT_MEDIACODEC,
    AV_PIX_FMT_YUV420P,
    AV_PIX_FMT_NV12,
    AV_PIX_FMT_NONE
};

static const enum AVPixelFormat pix_fmts_10bit[] = {
    AV_PIX_FMT_MEDIACODEC,
    AV_PIX_FMT_YUV420P,
    AV_PIX_FMT_NV12,
    AV_PIX_FMT_P010,
    AV_PIX_FMT_NONE
};

static void mediacodec_dump_format(AVCodecContext *avctx,
        FFAMediaFormat *out_format)
{
    MediaCodecEncContext *s = avctx->priv_data;
    const char *name = s->name;
    char *str = ff_AMediaFormat_toString(out_format);

    av_log(avctx, AV_LOG_DEBUG, "MediaCodec encoder %s output format %s\n",
           name ? name : "unknown", str);
    av_free(str);
}

static void mediacodec_output_format(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    FFAMediaFormat *out_format = ff_AMediaCodec_getOutputFormat(s->codec);

    mediacodec_dump_format(avctx, out_format);
    ff_AMediaFormat_delete(out_format);
}

static int extract_extradata_support(AVCodecContext *avctx)
{
    const AVBitStreamFilter *bsf = av_bsf_get_by_name("extract_extradata");

    if (!bsf) {
        av_log(avctx, AV_LOG_WARNING, "extract_extradata bsf not found\n");
        return 0;
    }

    for (int i = 0; bsf->codec_ids[i] != AV_CODEC_ID_NONE; i++) {
        if (bsf->codec_ids[i] == avctx->codec_id)
            return 1;
    }

    return 0;
}

static int mediacodec_init_bsf(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    const char *metadata_bsf = avctx->codec_id == AV_CODEC_ID_H264 ? "h264_metadata" :
                               avctx->codec_id == AV_CODEC_ID_HEVC ? "hevc_metadata" : NULL;
    char opts[256] = {0};
    char str[320] = {0};
    int ret;
    int crop_left   = s->crop_left;
    int crop_top    = s->crop_top;
    int crop_right  = s->width  - s->in_width;
    int crop_bottom = s->height - s->in_height;

    if (s->crop_width) {
        crop_right  = FFALIGN(s->crop_width,  16) - avctx->width  - crop_left;
        crop_bottom = FFALIGN(s->crop_height, 16) - avctx->height - crop_top;
    }

    if (metadata_bsf && (crop_left || crop_top))
        av_strlcatf(opts, sizeof(opts), "crop_left=%d:crop_top=%d:", crop_left, crop_top);
    if (metadata_bsf && (crop_left || crop_top || crop_right || crop_bottom)) {
        if (avctx->codec_id == AV_CODEC_ID_H264)
            av_strlcatf(opts, sizeof(opts), "crop_right=%d:crop_bottom=%d:",
                        crop_right, crop_bottom);
        else
            /* Encoder can use CTU size larger than 16x16, so the real crop
             * margin can be larger than crop_right/crop_bottom. Let bsf figure
             * out the real crop margin.
             */
            av_strlcatf(opts, sizeof(opts), "width=%d:height=%d:",
                        avctx->width, avctx->height);
    }

    /* Without a color description MediaCodec guesses one from the resolution
     * and writes it into the stream. Mark it as unspecified instead. */
    if (metadata_bsf) {
        if (avctx->color_primaries == AVCOL_PRI_UNSPECIFIED)
            av_strlcatf(opts, sizeof(opts), "colour_primaries=%d:", AVCOL_PRI_UNSPECIFIED);
        if (avctx->color_trc == AVCOL_TRC_UNSPECIFIED)
            av_strlcatf(opts, sizeof(opts), "transfer_characteristics=%d:", AVCOL_TRC_UNSPECIFIED);
        if (avctx->colorspace == AVCOL_SPC_UNSPECIFIED)
            av_strlcatf(opts, sizeof(opts), "matrix_coefficients=%d:", AVCOL_SPC_UNSPECIFIED);
    }

    /* MediaCodec cannot be told the aspect ratio */
    if (metadata_bsf && avctx->sample_aspect_ratio.num > 0 && avctx->sample_aspect_ratio.den > 0 &&
        av_cmp_q(avctx->sample_aspect_ratio, (AVRational){ 1, 1 })) {
        AVRational sar;
        av_reduce(&sar.num, &sar.den, avctx->sample_aspect_ratio.num,
                  avctx->sample_aspect_ratio.den, UINT16_MAX);
        av_strlcatf(opts, sizeof(opts), "sample_aspect_ratio=%d/%d:", sar.num, sar.den);
    }

    if (opts[0]) {
        opts[strlen(opts) - 1] = 0;     // the last colon
        av_strlcatf(str, sizeof(str), "%s=%s", metadata_bsf, opts);
    }

    /* It is extracted by encoding a frame, which needs frames in memory */
    s->extract_extradata = avctx->pix_fmt != AV_PIX_FMT_MEDIACODEC &&
                           (avctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER) &&
                           extract_extradata_support(avctx);
    if (s->extract_extradata)
        av_strlcatf(str, sizeof(str), "%sextract_extradata", str[0] ? "," : "");

    if (!str[0])
        return 0;

    ret = av_bsf_list_parse_str(str, &s->bsf);
    if (ret < 0)
        return ret;

    ret = avcodec_parameters_from_context(s->bsf->par_in, avctx);
    if (ret < 0)
        return ret;
    s->bsf->time_base_in = avctx->time_base;
    ret = av_bsf_init(s->bsf);

    return ret;
}

/* Where the codec expects the planes in its input buffers. Before Android 9 there
 * is no way to ask, so assume that they follow each other without gaps. */
static av_cold void mediacodec_init_input_layout(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    FFAMediaFormat *format;
    int32_t stride = 0, slice_height = 0;

    s->stride = s->width * (avctx->pix_fmt == AV_PIX_FMT_P010 ? 2 : 1);
    s->slice_height = s->height;

    format = ff_AMediaCodec_getInputFormat(s->codec);
    if (!format)
        return;

    ff_AMediaFormat_getInt32(format, "stride", &stride);
    ff_AMediaFormat_getInt32(format, "slice-height", &slice_height);
    ff_AMediaFormat_delete(format);

    s->stride = FFMAX(s->stride, stride);
    s->slice_height = FFMAX(s->slice_height, slice_height);
    av_log(avctx, AV_LOG_VERBOSE, "Input buffers have a stride of %d bytes and %d rows\n",
           s->stride, s->slice_height);
}

static int copy_frame_to_buffer(AVCodecContext *avctx, const AVFrame *frame,
                                uint8_t *dst, size_t size)
{
    MediaCodecEncContext *s = avctx->priv_data;
    const size_t luma_size = (size_t)s->stride * s->slice_height;
    uint8_t *dst_data[4] = { dst, dst + luma_size };
    int dst_linesize[4] = { s->stride, s->stride };

    if (avctx->pix_fmt == AV_PIX_FMT_YUV420P) {
        dst_linesize[1] = dst_linesize[2] = s->stride / 2;
        dst_data[2] = dst_data[1] + luma_size / 4;
    }

    /* The rows below the picture may be missing after the last plane */
    if (size < luma_size + luma_size / 2 - (size_t)s->stride * ((s->slice_height - s->in_height) / 2)) {
        av_log(avctx, AV_LOG_ERROR, "The input buffer is too small: %zu bytes for stride %d, %d rows\n",
               size, s->stride, s->slice_height);
        return AVERROR_EXTERNAL;
    }

    av_image_copy2(dst_data, dst_linesize, frame->data, frame->linesize,
                   avctx->pix_fmt, s->in_width, s->in_height);

    return 0;
}

static void on_error(FFAMediaCodec *codec, void *userdata, int error,
                     const char *detail)
{
    AVCodecContext *avctx = userdata;
    MediaCodecEncContext *s = avctx->priv_data;

    if (error == AVERROR(EAGAIN))
        return;

    av_log(avctx, AV_LOG_ERROR, "On error, %s, %s\n", av_err2str(error), detail);

    ff_mutex_lock(&s->input_mutex);
    ff_mutex_lock(&s->output_mutex);
    s->encode_status = error;
    ff_mutex_unlock(&s->output_mutex);
    ff_mutex_unlock(&s->input_mutex);

    ff_cond_broadcast(&s->output_cond);
    ff_cond_signal(&s->input_cond);
}

static void on_input_available(FFAMediaCodec *codec, void *userdata,
                               int32_t index)
{
    AVCodecContext *avctx = userdata;
    MediaCodecEncContext *s = avctx->priv_data;
    int ret;

    ff_mutex_lock(&s->input_mutex);
    ret = av_fifo_write(s->input_index, &index, 1);
    if (ret >= 0)
        ff_cond_signal(&s->input_cond);
    ff_mutex_unlock(&s->input_mutex);

    if (ret < 0)
        on_error(codec, userdata, ret, "av_fifo_write failed");
}

static void on_output_available(FFAMediaCodec *codec, void *userdata,
                               int32_t index,
                               FFAMediaCodecBufferInfo *out_info)
{
    AVCodecContext *avctx = userdata;
    MediaCodecEncContext *s = avctx->priv_data;
    MediaCodecAsyncOutput output = {
        .index = index,
        .buf_info = *out_info,
    };
    int ret;

    ff_mutex_lock(&s->output_mutex);
    ret = av_fifo_write(s->async_output, &output, 1);
    if (ret >= 0)
        ff_cond_broadcast(&s->output_cond);
    ff_mutex_unlock(&s->output_mutex);

    if (ret < 0)
        on_error(codec, userdata, ret, "av_fifo_write failed");
}

/* With zero-copy, a thread takes the output out of the codec as soon as it is
 * there. The codec has few buffers for it, and takes no more input when they are
 * all in use. Our caller may be waiting for the next frame, which the decoder
 * cannot produce before the codec takes one, and nobody would ever collect the
 * output.
 * The callback cannot do this, it runs on the thread that carries out the calls
 * to the codec. */
static void *collect_output(void *arg)
{
    AVCodecContext *avctx = arg;
    MediaCodecEncContext *s = avctx->priv_data;

    ff_thread_setname("mediacodec-out");

    ff_mutex_lock(&s->output_mutex);
    while (1) {
        MediaCodecAsyncOutput output;
        const uint8_t *data = NULL;
        size_t size;

        if (s->stop_collecting || s->encode_status)
            break;
        if (av_fifo_read(s->async_output, &output, 1) < 0) {
            ff_cond_wait(&s->output_cond, &s->output_mutex);
            continue;
        }
        ff_mutex_unlock(&s->output_mutex);

        if (output.buf_info.size > 0)
            data = ff_AMediaCodec_getOutputBuffer(s->codec, output.index, &size);
        if (data)
            output.data = av_memdup(data + output.buf_info.offset, output.buf_info.size);
        output.buf_info.offset = 0;
        ff_AMediaCodec_releaseOutputBuffer(s->codec, output.index, 0);

        ff_mutex_lock(&s->output_mutex);
        if (output.buf_info.size > 0 &&
            !(output.buf_info.flags & ff_AMediaCodec_getBufferFlagCodecConfig(s->codec)))
            s->nb_collected++;
        if ((output.buf_info.size > 0 && !output.data) ||
            av_fifo_write(s->collected, &output, 1) < 0) {
            av_free(output.data);
            s->encode_status = AVERROR(ENOMEM);
        }
        ff_cond_broadcast(&s->output_cond);
    }
    ff_mutex_unlock(&s->output_mutex);

    return NULL;
}

static int start_collecting(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    int ret;

    s->stop_collecting = 0;
    ret = pthread_create(&s->collector, NULL, collect_output, avctx);
    if (ret)
        return AVERROR(ret);
    s->collecting = 1;

    return 0;
}

/* Stop the thread and forget what it has collected */
static void stop_collecting(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    MediaCodecAsyncOutput output;

    if (s->collecting) {
        ff_mutex_lock(&s->output_mutex);
        s->stop_collecting = 1;
        ff_cond_broadcast(&s->output_cond);
        ff_mutex_unlock(&s->output_mutex);
        pthread_join(s->collector, NULL);
        s->collecting = 0;
    }
    while (s->collected && av_fifo_read(s->collected, &output, 1) >= 0)
        av_free(output.data);
}

static void on_format_changed(FFAMediaCodec *codec, void *userdata,
                              FFAMediaFormat *format)
{
    mediacodec_dump_format(userdata, format);
    ff_AMediaFormat_delete(format);
}

static int mediacodec_init_async_state(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    size_t fifo_size = 16;

    if (!s->async_mode)
        return 0;

    ff_mutex_init(&s->input_mutex, NULL);
    ff_cond_init(&s->input_cond, NULL);

    ff_mutex_init(&s->output_mutex, NULL);
    ff_cond_init(&s->output_cond, NULL);

    s->input_index = av_fifo_alloc2(fifo_size, sizeof(int32_t), AV_FIFO_FLAG_AUTO_GROW);
    s->async_output = av_fifo_alloc2(fifo_size, sizeof(MediaCodecAsyncOutput),
                                     AV_FIFO_FLAG_AUTO_GROW);
    s->collected = av_fifo_alloc2(fifo_size, sizeof(MediaCodecAsyncOutput),
                                  AV_FIFO_FLAG_AUTO_GROW);

    if (!s->input_index || !s->async_output || !s->collected)
        return AVERROR(ENOMEM);

    return 0;
}

static void mediacodec_uninit_async_state(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;

    if (!s->async_mode)
        return;

    ff_mutex_destroy(&s->input_mutex);
    ff_cond_destroy(&s->input_cond);

    ff_mutex_destroy(&s->output_mutex);
    ff_cond_destroy(&s->output_cond);

    av_fifo_freep2(&s->input_index);
    av_fifo_freep2(&s->async_output);
    av_fifo_freep2(&s->collected);

    s->async_mode = 0;
}

static int mediacodec_generate_extradata(AVCodecContext *avctx, const FFAMediaFormat *format);

/* Start the codec with the bitrate that it was asked for. On some devices Android has a
 * minimum quality for VBR up to 1920x1080, and raises the bitrate in configure(), for
 * example from 2 to 7.5 Mbps. It leaves changes after that alone. */
static int mediacodec_start(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    FFAMediaFormat *format;
    int32_t bitrate = 0;
    int ret = ff_AMediaCodec_start(s->codec);

    if (ret < 0 || !s->bitrate)
        return ret;

    format = ff_AMediaCodec_getOutputFormat(s->codec);
    if (!format)
        return ret;
    ff_AMediaFormat_getInt32(format, "bitrate", &bitrate);
    ff_AMediaFormat_delete(format);
    if (bitrate <= s->bitrate)
        return ret;

    av_log(avctx, s->is_helper ? AV_LOG_DEBUG : AV_LOG_VERBOSE,
           "Android raised the bitrate from %d to %d, setting it again\n", s->bitrate, bitrate);
    format = ff_AMediaFormat_new(s->use_ndk_codec);
    if (!format)
        return AVERROR(ENOMEM);
    ff_AMediaFormat_setInt32(format, "video-bitrate", s->bitrate);
    if (ff_AMediaCodec_setParameters(s->codec, format) < 0)
        av_log(avctx, AV_LOG_WARNING, "Android raised the bitrate from %d to %d, and it cannot be changed\n",
               s->bitrate, bitrate);
    ff_AMediaFormat_delete(format);

    return ret;
}

static int mediacodec_set_qp_range(AVCodecContext *avctx,
                                   FFAMediaFormat *format)
{
    MediaCodecEncContext *s = avctx->priv_data;
    const struct {
        const char *enable, *key;
        int qp;
    } init_qp[] = {
        { "vendor.qti-ext-enc-initial-qp.qp-i-enable", "vendor.qti-ext-enc-initial-qp.qp-i", s->qp_i_init },
        { "vendor.qti-ext-enc-initial-qp.qp-p-enable", "vendor.qti-ext-enc-initial-qp.qp-p", s->qp_p_init },
        { "vendor.qti-ext-enc-initial-qp.qp-b-enable", "vendor.qti-ext-enc-initial-qp.qp-b", s->qp_b_init },
    };

    const int max_qp = avctx->codec_id == AV_CODEC_ID_H264 ||
                       avctx->codec_id == AV_CODEC_ID_HEVC ? 51 : 255;
    /* The rate control of Qualcomm's encoders goes down to a quantizer of 0 while
     * the picture is black, spends far too much on the first frame after that, and
     * makes up for it with the highest quantizer for up to 2 seconds. A lower limit
     * of 15 avoids that. It costs very little quality, but easy video at a high
     * bitrate then gives a smaller file than asked for. */
    const int qualcomm = s->name && (av_strstart(s->name, "c2.qti.", NULL) ||
                                     av_strstart(s->name, "OMX.qcom.", NULL));
    const int default_min = max_qp == 51 && qualcomm ? DEFAULT_MIN_QP : -1;
    /* For I, P and B frames. MediaCodec has no mode for a constant quantizer, but if
     * both limits are the same, the rate control has no choice. */
    const int limits[3][2] = {
        { s->qp_i_min, s->qp_i_max }, { s->qp_p_min, s->qp_p_max }, { s->qp_b_min, s->qp_b_max },
    };

    if (!s->qp || s->qp > max_qp) {     // a limit of 0 counts as none
        av_log(avctx, AV_LOG_ERROR, "The option qp has to be between 1 and %d\n", max_qp);
        return AVERROR(EINVAL);
    }

    for (int i = 0; i < FF_ARRAY_ELEMS(limits); i++) {
        const int max = limits[i][1] >= 0 ? limits[i][1] : avctx->qmax >= 0 ? avctx->qmax : s->qp;
        const int given = limits[i][0] >= 0 ? limits[i][0] : avctx->qmin >= 0 ? avctx->qmin : s->qp;
        const int min = given >= 0 || default_min < 0 ? given :
                        max >= 0 ? FFMIN(default_min, max) : default_min;
        char key[64];

        if (min != given)
            av_log(avctx, AV_LOG_VERBOSE, "Lower limit for the quantizer of %c frames: %d by default, "
                   "-qmin 0 removes it\n", "IPB"[i], min);
        if (min >= 0) {
            snprintf(key, sizeof(key), "video-qp-%c-min", "ipb"[i]);
            ff_AMediaFormat_setInt32(format, key, min);
        }
        if (max >= 0) {
            snprintf(key, sizeof(key), "video-qp-%c-max", "ipb"[i]);
            ff_AMediaFormat_setInt32(format, key, max);
        }

        /* Older encoders of Qualcomm (seen with Android 15) ignore these entries and
         * have their own. A single one of them is not enough: they take a missing upper
         * limit for 0. */
        if (max_qp == 51) {
            snprintf(key, sizeof(key), "vendor.qti-ext-enc-qp-range.qp-%c-min", "ipb"[i]);
            ff_AMediaFormat_setInt32(format, key, min >= 0 ? min : max >= 0 ? FFMIN(DEFAULT_MIN_QP, max) : DEFAULT_MIN_QP);
            snprintf(key, sizeof(key), "vendor.qti-ext-enc-qp-range.qp-%c-max", "ipb"[i]);
            ff_AMediaFormat_setInt32(format, key, max >= 0 ? max : max_qp);
        }
    }

    for (int i = 0; i < FF_ARRAY_ELEMS(init_qp); i++) {
        if (init_qp[i].qp < 0)
            continue;
        ff_AMediaFormat_setInt32(format, init_qp[i].enable, 1);
        ff_AMediaFormat_setInt32(format, init_qp[i].key, init_qp[i].qp);
    }

    return 0;
}

/* The profile has to match the bit depth of the input. If it does not, codecs
 * accept every frame without an error and never output anything. */
static int mediacodec_check_profile(AVCodecContext *avctx)
{
    const enum AVPixelFormat pix_fmt =
        avctx->pix_fmt != AV_PIX_FMT_MEDIACODEC ? avctx->pix_fmt :
        avctx->hw_frames_ctx ? ((AVHWFramesContext *)avctx->hw_frames_ctx->data)->sw_format :
        AV_PIX_FMT_NONE;
    const int is_10bit = pix_fmt == AV_PIX_FMT_P010;
    int profile_10bit;

    if (pix_fmt == AV_PIX_FMT_NONE)
        return 0;

    switch (avctx->codec_id) {
    case AV_CODEC_ID_HEVC: profile_10bit = AV_PROFILE_HEVC_MAIN_10; break;
    case AV_CODEC_ID_VP9:  profile_10bit = AV_PROFILE_VP9_2;        break;
    case AV_CODEC_ID_AV1:
        /* One profile for both, the 10-bit variant is chosen by the bit depth */
        avctx->bits_per_raw_sample = is_10bit ? 10 : 8;
        return 0;
    default:
        if (!is_10bit)
            return 0;
        av_log(avctx, AV_LOG_ERROR, "MediaCodec encoders for %s only take 8-bit video. "
               "Decode to memory to have it converted.\n", avcodec_get_name(avctx->codec_id));
        return AVERROR(ENOSYS);
    }

    if (is_10bit && avctx->profile == AV_PROFILE_UNKNOWN)
        avctx->profile = profile_10bit;

    if (is_10bit != (avctx->profile == profile_10bit)) {
        const char *name = avcodec_profile_name(avctx->codec_id, profile_10bit);
        av_log(avctx, AV_LOG_ERROR, is_10bit ? "10-bit input needs the profile %s\n" :
               "The profile %s needs 10-bit input, for example with -pix_fmt p010le\n", name);
        return AVERROR(EINVAL);
    }

    return 0;
}

/* frame-rate and i-frame-interval are required to configure the codec */
static void mediacodec_set_frame_rate(AVCodecContext *avctx, FFAMediaFormat *format)
{
    AVRational rate = avctx->framerate;
    /* Both keys accept a float since API level 25 */
    const int use_float = ff_Build_SDK_INT(avctx) >= 25;
    double interval;

    if (rate.den <= 0 || rate.num < rate.den) {
        rate = (AVRational){ 30, 1 };
        av_log(avctx, AV_LOG_INFO, "Use %d as the default MediaFormat frame-rate\n", rate.num);
    }
    if (!use_float)
        rate = (AVRational){ rate.num / rate.den, 1 };

    /* MediaCodec wants seconds and turns them into a number of frames again,
     * usually by rounding up. Ask for slightly less than gop_size frames, so
     * that neither rounding up nor rounding to the nearest adds a frame. */
    if (avctx->gop_size < 0)
        interval = DEFAULT_KEYFRAME_INTERVAL;
    else if (avctx->gop_size <= 1)
        interval = 0;   // only keyframes
    else
        interval = (avctx->gop_size - 0.25) / av_q2d(rate);

    if (rate.num % rate.den)
        ff_AMediaFormat_setFloat(format, "frame-rate", av_q2d(rate));
    else
        ff_AMediaFormat_setInt32(format, "frame-rate", rate.num / rate.den);

    if (use_float)
        ff_AMediaFormat_setFloat(format, "i-frame-interval", interval);
    else
        ff_AMediaFormat_setInt32(format, "i-frame-interval",
                                 interval ? FFMAX(lrint(interval), 1) : 0);

    av_log(avctx, AV_LOG_VERBOSE, "Frame rate %.3f, a keyframe every %.3f s\n",
           av_q2d(rate), interval);
}

/* The callbacks of the input frames, if they can be rendered into any window */
static const AVMediaCodecFramesContext *get_frames_hwctx(AVCodecContext *avctx)
{
    const AVHWFramesContext *frames;
    const AVMediaCodecFramesContext *hwctx;

    if (avctx->pix_fmt != AV_PIX_FMT_MEDIACODEC || !avctx->hw_frames_ctx)
        return NULL;
    frames = (const AVHWFramesContext *)avctx->hw_frames_ctx->data;
    if (frames->format != AV_PIX_FMT_MEDIACODEC)
        return NULL;
    hwctx = frames->hwctx;

    return hwctx->attach && hwctx->render ? hwctx : NULL;
}

/* How much padding there is on both sides after scaling from one size to another. Rounded up
 * to even numbers, so that nothing of it gets into the picture. */
static void scale_padding(int to, int from, int *before, int *after)
{
    *before = FFALIGN(av_rescale_rnd(*before, to, from, AV_ROUND_UP), 2);
    *after  = FFALIGN(av_rescale_rnd(*after,  to, from, AV_ROUND_UP), 2);
}

/* Find out what has to be done to the pictures on their way into the stream */
static av_cold void mediacodec_init_transform(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    const AVMediaCodecFramesContext *hwctx = get_frames_hwctx(avctx);
    int width = avctx->width, height = avctx->height;
    int scaled, padded;

    /* The helper got all of this from the encoder that it helps */
    if (s->is_helper)
        return;

    s->in_width  = avctx->width;
    s->in_height = avctx->height;
    if (!hwctx)
        return;

    if (hwctx->picture_width && hwctx->picture_height) {
        s->in_width  = hwctx->picture_width;
        s->in_height = hwctx->picture_height;
        /* The codec flips after the rotation, not before */
        s->rotation  = hwctx->hflip ? (360 - hwctx->rotation) % 360 : hwctx->rotation;
        s->flip      = hwctx->hflip ? FLIP_HORIZONTAL : 0;
    }

    if (s->rotation % 180)
        FFSWAP(int, width, height);
    scaled = width != s->in_width || height != s->in_height;
    if (scaled) {
        s->scale_width  = width;
        s->scale_height = height;
    }

    /* The decoder's buffers can have padding around the picture, usually to the right and
     * below. There are two cases in which codecs do not get along with it. Pass all of the
     * buffer off as the picture then, so that there is no padding, and crop it here.
     * 1. Some codecs rotate it along with the picture but then crop as if it was still there,
     *    so that a part of the picture is out of sight. This also avoids sizes that the codec
     *    cannot rotate.
     * 2. Codecs expect the size to be rounded up to a multiple of 16. If there is more, for
     *    example 736 rows for a picture with 720, some stop working at the first frame. */
    padded = (avctx->codec_id == AV_CODEC_ID_H264 || avctx->codec_id == AV_CODEC_ID_HEVC) &&
             (hwctx->buffer_width  > FFALIGN(s->in_width,  16) ||
              hwctx->buffer_height > FFALIGN(s->in_height, 16));
    if (hwctx->buffer_width && (padded || (!scaled && (s->rotation || s->flip)))) {
        int left   = hwctx->crop_left;
        int top    = hwctx->crop_top;
        int right  = hwctx->buffer_width  - s->in_width  - left;
        int bottom = hwctx->buffer_height - s->in_height - top;

        for (int i = 0; i < s->rotation; i += 90) {
            const int tmp = left;
            left   = bottom;
            bottom = right;
            right  = top;
            top    = tmp;
        }
        if (left > 0 || top > 0 || right > 0 || bottom > 0) {
            if (scaled) {
                scale_padding(avctx->width,  s->rotation % 180 ? s->in_height : s->in_width,  &left, &right);
                scale_padding(avctx->height, s->rotation % 180 ? s->in_width  : s->in_height, &top,  &bottom);
            }
            s->in_width    = hwctx->buffer_width;
            s->in_height   = hwctx->buffer_height;
            s->crop_left   = s->flip ? right : left;
            s->crop_top    = top;
            s->crop_width  = avctx->width  + left + right;
            s->crop_height = avctx->height + top + bottom;
            if (scaled) {
                s->scale_width  = s->rotation % 180 ? s->crop_height : s->crop_width;
                s->scale_height = s->rotation % 180 ? s->crop_width  : s->crop_height;
            }
        }
    }
}

static void mediacodec_set_transform(AVCodecContext *avctx, FFAMediaFormat *format)
{
    MediaCodecEncContext *s = avctx->priv_data;

    if (s->scale_width) {
        ff_AMediaFormat_setInt32(format, KEY_SCALE_WIDTH,  s->scale_width);
        ff_AMediaFormat_setInt32(format, KEY_SCALE_HEIGHT, s->scale_height);
        /* Codecs only report keys that were set */
        ff_AMediaFormat_setInt32(format, KEY_MAX_SCALE, 1);
    }
    if (s->rotation)
        ff_AMediaFormat_setInt32(format, KEY_ROTATE, s->rotation);
    if (s->flip)
        ff_AMediaFormat_setInt32(format, KEY_FLIP, s->flip);
}

/* Codecs ignore keys that they do not know. The ones they do know are in their
 * input or output format after configure(). */
static int mediacodec_find_key(FFAMediaCodec *codec, const char *key, int32_t *value)
{
    FFAMediaFormat *(*const get[])(FFAMediaCodec *) = {
        ff_AMediaCodec_getOutputFormat, ff_AMediaCodec_getInputFormat
    };
    int found = 0;

    for (int i = 0; i < FF_ARRAY_ELEMS(get) && !found; i++) {
        FFAMediaFormat *format = get[i](codec);
        if (!format)
            continue;
        found = ff_AMediaFormat_getInt32(format, key, value);
        ff_AMediaFormat_delete(format);
    }

    return found;
}

static int mediacodec_check_transform(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    int32_t value, max_scale = 0;

    if (s->scale_width &&
        (!mediacodec_find_key(s->codec, KEY_SCALE_WIDTH,  &value) || value != s->scale_width ||
         !mediacodec_find_key(s->codec, KEY_SCALE_HEIGHT, &value) || value != s->scale_height)) {
        av_log(avctx, AV_LOG_ERROR, "This encoder cannot scale. Decode to memory and use the "
               "filter scale instead.\n");
        return AVERROR(ENOSYS);
    }
    if ((s->rotation && (!mediacodec_find_key(s->codec, KEY_ROTATE, &value) || value != s->rotation)) ||
        (s->flip     && (!mediacodec_find_key(s->codec, KEY_FLIP,   &value) || value != s->flip))) {
        av_log(avctx, AV_LOG_ERROR, "This encoder cannot rotate. Decode to memory and use the "
               "filter transpose instead.\n");
        return AVERROR(ENOSYS);
    }

    if (s->rotation || s->flip) {
        const int width  = s->scale_width  ? s->scale_width  : s->in_width;
        const int height = s->scale_height ? s->scale_height : s->in_height;

        /* It would accept them and stop working at the first frame */
        if (width % 8 || height % 8) {
            av_log(avctx, AV_LOG_ERROR, "This encoder can only rotate and flip if the width and "
                   "height are divisible by 8. Scale to %dx%d as well\n",
                   avctx->width & ~7, avctx->height & ~7);
            return AVERROR(EINVAL);
        }
    }

    if (s->scale_width && mediacodec_find_key(s->codec, KEY_MAX_SCALE, &max_scale) && max_scale > 1 &&
        (s->scale_width  * (int64_t)max_scale < s->in_width ||
         s->scale_height * (int64_t)max_scale < s->in_height)) {
        av_log(avctx, AV_LOG_ERROR, "This encoder can scale down by a factor of %d, so %dx%d to at "
               "least %dx%d\n", max_scale, s->in_width, s->in_height,
               FFALIGN((s->in_width  + max_scale - 1) / max_scale, 2),
               FFALIGN((s->in_height + max_scale - 1) / max_scale, 2));
        return AVERROR(EINVAL);
    }

    if (s->scale_width || s->rotation || s->flip)
        av_log(avctx, AV_LOG_VERBOSE, "The encoder turns %dx%d into %dx%d, rotation %d%s\n",
               s->in_width, s->in_height, avctx->width, avctx->height, s->rotation,
               s->flip ? ", flipped" : "");

    return 0;
}

static int mediacodec_create_window(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    void *native_window = NULL;
    int ret = ff_AMediaCodec_createInputSurface(s->codec, &native_window);

    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "Cannot create an input window, %s\n", av_err2str(ret));
        return ret;
    }

    s->window = ff_mediacodec_surface_ref(NULL, native_window, avctx);
    ff_mediacodec_surface_release_native(native_window);

    return s->window ? 0 : AVERROR(ENOMEM);
}

static av_cold int mediacodec_init(AVCodecContext *avctx)
{
    const char *codec_mime = NULL;
    MediaCodecEncContext *s = avctx->priv_data;
    FFAMediaFormat *format = NULL;
    int ret;
    int delay;

    s->zero_copy = !!get_frames_hwctx(avctx);
    if (s->zero_copy)
        s->async_mode = 1;

    // Init async state first, so we can do cleanup safely on error path.
    ret = mediacodec_init_async_state(avctx);
    if (ret < 0)
        return ret;

    if (s->use_ndk_codec < 0)
        s->use_ndk_codec = !av_jni_get_java_vm(avctx);
    if (s->zero_copy && !s->use_ndk_codec) {
        av_log(avctx, AV_LOG_ERROR, "Zero-copy needs the NDK backend, see the option ndk_codec\n");
        return AVERROR(ENOSYS);
    }

    switch (avctx->codec_id) {
    case AV_CODEC_ID_H264:
        codec_mime = "video/avc";
        break;
    case AV_CODEC_ID_HEVC:
        codec_mime = "video/hevc";
        break;
    case AV_CODEC_ID_VP8:
        codec_mime = "video/x-vnd.on2.vp8";
        break;
    case AV_CODEC_ID_VP9:
        codec_mime = "video/x-vnd.on2.vp9";
        break;
    case AV_CODEC_ID_MPEG4:
        codec_mime = "video/mp4v-es";
        break;
    case AV_CODEC_ID_AV1:
        codec_mime = "video/av01";
        break;
    default:
        av_assert0(0);
    }

    if (s->name)
        s->codec = ff_AMediaCodec_createCodecByName(s->name, s->use_ndk_codec);
    else
        s->codec = ff_AMediaCodec_createEncoderByType(codec_mime, s->use_ndk_codec);
    if (!s->codec) {
        av_log(avctx, AV_LOG_ERROR, "Failed to create encoder for type %s\n",
               codec_mime);
        return AVERROR_EXTERNAL;
    }
    if (!s->name) {
        s->name = ff_AMediaCodec_getName(s->codec);
        if (s->name && (av_strstart(s->name, "c2.android.", NULL) || av_strstart(s->name, "OMX.google.", NULL)))
            av_log(avctx, AV_LOG_WARNING, "The device has no hardware encoder for this, %s works in software. "
                   "Other encoders are probably better at that\n", s->name);
    }

    format = ff_AMediaFormat_new(s->use_ndk_codec);
    if (!format) {
        av_log(avctx, AV_LOG_ERROR, "Failed to create media format\n");
        return AVERROR_EXTERNAL;
    }

    ff_AMediaFormat_setString(format, "mime", codec_mime);
    mediacodec_init_transform(avctx);
    // Workaround the alignment requirement of mediacodec. We can't do it
    // silently for AV_PIX_FMT_MEDIACODEC.
    if (avctx->pix_fmt != AV_PIX_FMT_MEDIACODEC && !s->is_helper &&
        (avctx->codec_id == AV_CODEC_ID_H264 ||
         avctx->codec_id == AV_CODEC_ID_HEVC)) {
        s->width = FFALIGN(s->in_width, 16);
        s->height = FFALIGN(s->in_height, 16);
    } else {
        s->width = s->in_width;
        s->height = s->in_height;
        if (s->width % 16 || s->height % 16)
            av_log(avctx, s->zero_copy || s->is_helper ? AV_LOG_VERBOSE : AV_LOG_WARNING,
                    "Video size %dx%d isn't align to 16, it may have device compatibility issue\n",
                    s->width, s->height);
    }
    ff_AMediaFormat_setInt32(format, "width", s->width);
    ff_AMediaFormat_setInt32(format, "height", s->height);
    mediacodec_set_transform(avctx, format);

    if (avctx->pix_fmt == AV_PIX_FMT_MEDIACODEC && !s->zero_copy) {
        AVMediaCodecContext *user_ctx = avctx->hwaccel_context;
        if (avctx->hw_device_ctx) {
            AVHWDeviceContext *device_ctx = (AVHWDeviceContext*)(avctx->hw_device_ctx->data);
            AVMediaCodecDeviceContext *dev_ctx;

            if (device_ctx->type != AV_HWDEVICE_TYPE_MEDIACODEC || !device_ctx->hwctx) {
                ret = AVERROR(EINVAL);
                goto bailout;
            }
            dev_ctx = device_ctx->hwctx;
            s->window = ff_mediacodec_surface_ref(dev_ctx->surface, dev_ctx->native_window, avctx);
        }

        if (!s->window && user_ctx && user_ctx->surface)
            s->window = ff_mediacodec_surface_ref(user_ctx->surface, NULL, avctx);

        if (!s->window) {
            ret = AVERROR(EINVAL);
            av_log(avctx, AV_LOG_ERROR, "Missing hw_device_ctx or hwaccel_context for AV_PIX_FMT_MEDIACODEC\n");
            goto bailout;
        }
        /* Although there is a method ANativeWindow_toSurface() introduced in
         * API level 26, it's easier and safe to always require a Surface for
         * Java MediaCodec.
         */
        if (!s->use_ndk_codec && !s->window->surface) {
            ret = AVERROR(EINVAL);
            av_log(avctx, AV_LOG_ERROR, "Missing jobject Surface for AV_PIX_FMT_MEDIACODEC. "
                    "Please note that Java MediaCodec doesn't work with ANativeWindow.\n");
            goto bailout;
        }
    }

    for (int i = 0; i < FF_ARRAY_ELEMS(color_formats); i++) {
        if (avctx->pix_fmt == color_formats[i].pix_fmt) {
            ff_AMediaFormat_setInt32(format, "color-format",
                                     color_formats[i].color_format);
            break;
        }
    }

    ret = ff_AMediaFormatColorRange_from_AVColorRange(avctx->color_range);
    if (ret != COLOR_RANGE_UNSPECIFIED)
        ff_AMediaFormat_setInt32(format, "color-range", ret);
    ret = ff_AMediaFormatColorStandard_from_AVColorSpace(avctx->colorspace);
    if (ret != COLOR_STANDARD_UNSPECIFIED)
        ff_AMediaFormat_setInt32(format, "color-standard", ret);
    ret = ff_AMediaFormatColorTransfer_from_AVColorTransfer(avctx->color_trc);
    if (ret != COLOR_TRANSFER_UNSPECIFIED)
        ff_AMediaFormat_setInt32(format, "color-transfer", ret);

    /* Codecs want a bitrate even if it has no effect */
    if (avctx->bit_rate || s->qp > 0)
        ff_AMediaFormat_setInt32(format, "bitrate", avctx->bit_rate ? avctx->bit_rate : 200000);
    if (s->bitrate_mode >= 0) {
        ff_AMediaFormat_setInt32(format, "bitrate-mode", s->bitrate_mode);
        if (s->bitrate_mode == BITRATE_MODE_CQ && avctx->global_quality > 0)
            ff_AMediaFormat_setInt32(format, "quality", avctx->global_quality);
    }
    ret = mediacodec_set_qp_range(avctx, format);
    if (ret < 0)
        goto bailout;

    mediacodec_set_frame_rate(avctx, format);

    ret = mediacodec_check_profile(avctx);
    if (ret < 0)
        goto bailout;
    ret = ff_AMediaCodecProfile_getProfileFromAVCodecContext(avctx);
    if (ret > 0) {
        av_log(avctx, AV_LOG_DEBUG, "set profile to 0x%x\n", ret);
        ff_AMediaFormat_setInt32(format, "profile", ret);
    }
    if (s->level > 0) {
        av_log(avctx, AV_LOG_DEBUG, "set level to 0x%x\n", s->level);
        ff_AMediaFormat_setInt32(format, "level", s->level);
    }
    if (avctx->max_b_frames > 0)
        ff_AMediaFormat_setInt32(format, "max-bframes", avctx->max_b_frames);
    if (s->pts_as_dts == -1)
        s->pts_as_dts = avctx->max_b_frames <= 0;

    /* MediaCodec provides no DTS. "max-bframes" limits the B pictures
     * between two anchors, which bounds the reorder depth.
     */
    delay = s->reorder_delay;
    if (delay == FF_DTS_GEN_DELAY_AUTO)
        delay = s->pts_as_dts ? 0 : av_clip(avctx->max_b_frames, 0,
                                            FF_DTS_GEN_DELAY_MAX);
    if ((ret = ff_dts_gen_init(avctx, &s->dts_gen, delay)) < 0)
        goto bailout;

    if (s->operating_rate > 0)
        ff_AMediaFormat_setInt32(format, "operating-rate", s->operating_rate);

    if (s->bitrate_boost >= 0)
        ff_AMediaFormat_setInt32(format, KEY_BITRATE_BOOST, s->bitrate_boost);
    /* On its own, Qualcomm's HEVC encoder uses -12 for all 10-bit video. HDR needs a
     * finer chroma, but for SDR that only takes a lot of bits away from luma. */
    if (s->chroma_qp_offset != CHROMA_QP_OFFSET_AUTO)
        ff_AMediaFormat_setInt32(format, KEY_CHROMA_OFFSET, s->chroma_qp_offset);
    else if (avctx->color_trc != AVCOL_TRC_SMPTE2084 && avctx->color_trc != AVCOL_TRC_ARIB_STD_B67)
        ff_AMediaFormat_setInt32(format, KEY_CHROMA_OFFSET, 0);

    ret = ff_AMediaFormat_setParams(format, s->format_params, avctx);
    if (ret < 0)
        goto bailout;

    /* Without an influence on the quality it does not matter what becomes of it */
    if (s->qp < 0 && s->bitrate_mode != BITRATE_MODE_CQ)
        ff_AMediaFormat_getInt32(format, "bitrate", &s->bitrate);

    ret = ff_AMediaCodec_getConfigureFlagEncode(s->codec);
    ret = ff_AMediaCodec_configure(s->codec, format, s->window, NULL, ret);
    if (ret) {
        av_log(avctx, AV_LOG_ERROR, "MediaCodec configure failed, %s\n", av_err2str(ret));
        if (avctx->pix_fmt == AV_PIX_FMT_YUV420P)
            av_log(avctx, AV_LOG_ERROR, "Please try -pix_fmt nv12, some devices don't "
                                        "support yuv420p as encoder input format.\n");
        goto bailout;
    }

    ret = mediacodec_check_transform(avctx);
    if (ret < 0)
        goto bailout;
    if (!s->is_helper)
        ff_AMediaCodec_checkParams(s->codec, s->format_params, avctx);

    if (avctx->pix_fmt != AV_PIX_FMT_MEDIACODEC)
        mediacodec_init_input_layout(avctx);

    if (s->async_mode) {
        FFAMediaCodecOnAsyncNotifyCallback cb = {
                .onAsyncInputAvailable = on_input_available,
                .onAsyncOutputAvailable = on_output_available,
                .onAsyncFormatChanged = on_format_changed,
                .onAsyncError = on_error,
        };

        ret = ff_AMediaCodec_setAsyncNotifyCallback(s->codec, &cb, avctx);
        if (ret < 0 && s->zero_copy) {
            av_log(avctx, AV_LOG_ERROR, "Zero-copy needs Android 9\n");
            goto bailout;
        }
        if (ret < 0) {
            av_log(avctx, AV_LOG_WARNING,
                   "Try MediaCodec async mode failed, %s, switch to sync mode\n",
                   av_err2str(ret));
            mediacodec_uninit_async_state(avctx);
        }
    }

    if (s->zero_copy) {
        ret = mediacodec_create_window(avctx);
        if (ret < 0)
            goto bailout;
    }

    ret = mediacodec_init_bsf(avctx);
    if (ret)
        goto bailout;

    mediacodec_output_format(avctx);

    s->frame = av_frame_alloc();
    if (!s->frame) {
        ret = AVERROR(ENOMEM);
        goto bailout;
    }

    /* With 8K there may be no resources for two running encoders, so the one that
     * makes the headers has to be gone before this one starts */
    if (s->zero_copy) {
        ret = mediacodec_generate_extradata(avctx, format);
        if (ret < 0)
            goto bailout;
    }

    ret = mediacodec_start(avctx);
    if (ret) {
        av_log(avctx, AV_LOG_ERROR, "MediaCodec failed to start, %s\n",
               av_err2str(ret));
        goto bailout;
    }

    if (s->zero_copy)
        ret = start_collecting(avctx);
    else
        ret = mediacodec_generate_extradata(avctx, format);

bailout:
    if (format)
        ff_AMediaFormat_delete(format);
    return ret;
}

static int mediacodec_get_output_index(AVCodecContext *avctx, ssize_t *index,
                                       FFAMediaCodecBufferInfo *out_info, uint8_t **data)
{
    MediaCodecEncContext *s = avctx->priv_data;
    FFAMediaCodec *codec = s->codec;
    int64_t timeout_us = s->eof_sent ? OUTPUT_DEQUEUE_TIMEOUT_US : 0;
    MediaCodecAsyncOutput output = { .index = -1 };
    int timeouts = 0;
    int ret;

    if (!s->async_mode) {
        *index = ff_AMediaCodec_dequeueOutputBuffer(codec, out_info, timeout_us);
        return 0;
    }

    ff_mutex_lock(&s->output_mutex);

    while (!s->encode_status) {
        if (av_fifo_read(s->zero_copy ? s->collected : s->async_output, &output, 1) >= 0)
            break;

        // Only wait after signalEndOfInputStream
        if (s->eof_sent && !s->encode_status) {
            const int64_t end = av_gettime() + 100000;
            const struct timespec ts = { .tv_sec = end / 1000000, .tv_nsec = end % 1000000 * 1000 };

            if (timeouts++ >= MAX_EOF_WAIT) {
                av_log(avctx, AV_LOG_ERROR, "The encoder has stopped before the end of the stream\n");
                s->encode_status = AVERROR_EXTERNAL;
                break;
            }
            ff_cond_timedwait(&s->output_cond, &s->output_mutex, &ts);
        } else
            break;
    }

    ret = s->encode_status;
    ff_mutex_unlock(&s->output_mutex);

    // Get output index success
    if (output.index >= 0) {
        *index = output.index;
        *out_info = output.buf_info;
        *data = output.data;
        return 0;
    }

    return ret ? ret : AVERROR(EAGAIN);
}

/* The codec never reports that it has dropped a frame */
static int mediacodec_check_frame_count(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;

    if (avctx->max_b_frames > 0 && !s->is_helper && s->nb_packets > 1)
        av_log(avctx, AV_LOG_INFO, "%"PRId64" of %"PRId64" frames are B-frames. The encoder decides "
               "where it uses them.\n", s->nb_b_frames, s->nb_packets);

    if (s->is_helper || s->nb_packets == s->nb_sent)
        return AVERROR_EOF;

    /* Android gives a process a few seconds to fetch what the codec has finished. Without
     * zero-copy it could also be the rate control of an encoder that drops frames. */
    av_log(avctx, s->zero_copy ? AV_LOG_ERROR : AV_LOG_WARNING, "The encoder got %"PRId64" frames, but "
           "%"PRId64" came out of it. Some get lost if the process is stopped for a while, for example "
           "with Ctrl+Z\n", s->nb_sent, s->nb_packets);
    s->nb_sent = s->nb_packets;         // report it once

    return s->zero_copy ? AVERROR_EXTERNAL : AVERROR_EOF;
}

static int mediacodec_receive(AVCodecContext *avctx, AVPacket *pkt)
{
    MediaCodecEncContext *s = avctx->priv_data;
    FFAMediaCodec *codec = s->codec;
    ssize_t index;
    FFAMediaCodecBufferInfo out_info = {0};
    uint8_t *out_buf;
    uint8_t *data = NULL;
    size_t out_size = 0;
    int ret;
    int extradata_size = 0;

    if (s->eos)
        return AVERROR_EOF;

    ret = mediacodec_get_output_index(avctx, &index, &out_info, &data);
    if (ret < 0)
        return ret;

    if (ff_AMediaCodec_infoTryAgainLater(codec, index))
        return AVERROR(EAGAIN);

    if (ff_AMediaCodec_infoOutputFormatChanged(codec, index)) {
        mediacodec_output_format(avctx);
        return AVERROR(EAGAIN);
    }

    if (ff_AMediaCodec_infoOutputBuffersChanged(codec, index)) {
        ff_AMediaCodec_cleanOutputBuffers(codec);
        return AVERROR(EAGAIN);
    }

    if (index < 0)
        return AVERROR_EXTERNAL;

    if (out_info.flags & ff_AMediaCodec_getBufferFlagEndOfStream(codec)) {
        av_free(data);
        s->eos = s->zero_copy;
        return mediacodec_check_frame_count(avctx);
    }

    out_buf = data ? data : ff_AMediaCodec_getOutputBuffer(codec, index, &out_size);
    if (!out_buf) {
        ret = AVERROR_EXTERNAL;
        goto bailout;
    }

    if (out_info.flags & ff_AMediaCodec_getBufferFlagCodecConfig(codec)) {
        if (avctx->codec_id == AV_CODEC_ID_AV1) {
            // Skip AV1CodecConfigurationRecord without configOBUs
            if (out_info.size <= 4) {
                if (!data)
                    ff_AMediaCodec_releaseOutputBuffer(codec, index, false);
                av_free(data);
                return mediacodec_receive(avctx, pkt);
            }
            out_info.size -= 4;
            out_info.offset += 4;
        }

        ret = av_reallocp(&s->extradata, out_info.size);
        if (ret)
            goto bailout;

        s->extradata_size = out_info.size;
        memcpy(s->extradata, out_buf + out_info.offset, out_info.size);
        if (!data)
            ff_AMediaCodec_releaseOutputBuffer(codec, index, false);
        av_free(data);
        // try immediately
        return mediacodec_receive(avctx, pkt);
    }

    ret = ff_get_encode_buffer(avctx, pkt, out_info.size + s->extradata_size, 0);
    if (ret < 0)
      goto bailout;

    if (s->extradata_size) {
        extradata_size = s->extradata_size;
        s->extradata_size = 0;
        memcpy(pkt->data, s->extradata, extradata_size);
    }
    memcpy(pkt->data + extradata_size, out_buf + out_info.offset, out_info.size);
    pkt->pts = av_rescale_q(out_info.presentationTimeUs, AV_TIME_BASE_Q, avctx->time_base);
    ff_dts_gen_fill_pkt(avctx, &s->dts_gen, pkt);
    if (out_info.flags & ff_AMediaCodec_getBufferFlagKeyFrame(codec))
        pkt->flags |= AV_PKT_FLAG_KEY;
    if (s->nb_packets && pkt->pts < s->last_pts)
        s->nb_b_frames++;
    else
        s->last_pts = pkt->pts;
    s->nb_packets++;
    ret = 0;

    av_log(avctx, AV_LOG_TRACE, "receive packet pts %" PRId64 " dts %" PRId64
           " flags %d extradata %d\n",
           pkt->pts, pkt->dts, pkt->flags, extradata_size);

bailout:
    if (!data)
        ff_AMediaCodec_releaseOutputBuffer(codec, index, false);
    av_free(data);
    return ret;
}

static int mediacodec_get_input_index(AVCodecContext *avctx, ssize_t *index)
{
    MediaCodecEncContext *s = avctx->priv_data;
    FFAMediaCodec *codec = s->codec;
    int64_t start;
    int ret = 0;
    int32_t n;

    if (!s->async_mode) {
        *index = ff_AMediaCodec_dequeueInputBuffer(codec, INPUT_DEQUEUE_TIMEOUT_US);
        return 0;
    }

    ff_mutex_lock(&s->input_mutex);

    n = -1;
    start = av_gettime_relative();
    while (n < 0 && !s->encode_status) {
        if (av_fifo_can_read(s->input_index) > 0) {
            av_fifo_read(s->input_index, &n, 1);
            break;
        }

        if (n < 0 && !s->encode_status) {
            /* In short steps. This clock goes on while the device is asleep, the codec does not. */
            const int64_t end = av_gettime() + 1000000;
            const struct timespec ts = { .tv_sec = end / 1000000, .tv_nsec = end % 1000000 * 1000 };

            ff_cond_timedwait(&s->input_cond, &s->input_mutex, &ts);
            if (!av_fifo_can_read(s->input_index) && !s->encode_status &&
                av_gettime_relative() - start > MAX_STUCK_US) {
                av_log(avctx, AV_LOG_ERROR, "The encoder takes no more frames\n");
                s->encode_status = AVERROR_EXTERNAL;
            }
        }
    }

    ret = s->encode_status;
    *index = n;
    ff_mutex_unlock(&s->input_mutex);

    return ret;
}


/* Frames reach the codec through its window, the end of the stream does not. If it is
 * faster, the codec ignores the frames that are still on their way. There is no way to
 * see them arrive, so wait until all of them came out, or nothing did for a while. */
static void wait_for_frames(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    int64_t last = -1;

    ff_mutex_lock(&s->output_mutex);
    while (!s->encode_status && s->nb_collected < s->nb_sent && s->nb_collected != last) {
        const int64_t end = av_gettime() + LAST_FRAME_WAIT_US;
        const struct timespec ts = { .tv_sec = end / 1000000, .tv_nsec = end % 1000000 * 1000 };

        last = s->nb_collected;
        while (!s->encode_status && s->nb_collected == last)
            if (ff_cond_timedwait(&s->output_cond, &s->output_mutex, &ts))
                break;
    }
    ff_mutex_unlock(&s->output_mutex);
}

static int mediacodec_render(AVCodecContext *avctx, const AVFrame *frame)
{
    MediaCodecEncContext *s = avctx->priv_data;
    AVHWFramesContext *frames = (AVHWFramesContext *)avctx->hw_frames_ctx->data;
    const AVMediaCodecFramesContext *hwctx = frames->hwctx;
    int64_t timestamp;
    int ret;

    if (!frame->hw_frames_ctx || frame->hw_frames_ctx->data != avctx->hw_frames_ctx->data) {
        av_log(avctx, AV_LOG_ERROR, "The source or the size of the frames has changed\n");
        return AVERROR_INPUT_CHANGED;
    }

    if (!s->attached) {
        ret = hwctx->attach(frames, s->window->native_window);
        if (ret == AVERROR(EBUSY))
            av_log(avctx, AV_LOG_ERROR, "These frames go to another encoder already. Zero-copy "
                   "works with a single output, decode to memory for more.\n");
        if (ret < 0)
            return ret;
        s->attached = 1;
        av_log(avctx, AV_LOG_INFO, "Taking the pictures straight from the decoder (zero-copy)\n");
    }

    /* The codec does not say so if it cannot use the pictures */
    if (!s->nb_packets && s->nb_sent >= MAX_FRAMES_WITHOUT_OUTPUT) {
        av_log(avctx, AV_LOG_ERROR, "No output after %"PRId64" frames\n", s->nb_sent);
        return AVERROR_EXTERNAL;
    }

    ff_dts_gen_record_pts(&s->dts_gen, frame->pts);
    timestamp = av_rescale_q(frame->pts, avctx->time_base, AV_TIME_BASE_Q);
    ret = hwctx->render(frames, frame, timestamp * 1000);
    if (ret == AVERROR(EEXIST))
        av_log(avctx, AV_LOG_ERROR, "The frame at %s s is a duplicate. With zero-copy every picture "
               "can only be encoded once. Use -fps_mode vfr, or decode to memory.\n",
               av_ts2timestr(frame->pts, &avctx->time_base));
    else if (ret < 0)
        av_log(avctx, AV_LOG_ERROR, "Cannot render the frame at %s s, %s\n",
               av_ts2timestr(frame->pts, &avctx->time_base), av_err2str(ret));
    if (ret < 0)
        return ret;
    s->nb_sent++;

    return 0;
}

static int mediacodec_send(AVCodecContext *avctx,
                           const AVFrame *frame) {
    MediaCodecEncContext *s = avctx->priv_data;
    FFAMediaCodec *codec = s->codec;
    ssize_t index;
    uint8_t *input_buf = NULL;
    size_t input_size = 0;
    int64_t pts = 0;
    uint32_t flags = 0;
    int ret;

    if (s->eof_sent)
        return 0;

    if (s->window) {
        if (!frame) {
            if (s->zero_copy)
                wait_for_frames(avctx);
            s->eof_sent = 1;
            return ff_AMediaCodec_signalEndOfInputStream(codec);
        }

        if (s->zero_copy)
            return mediacodec_render(avctx, frame);

        ff_dts_gen_record_pts(&s->dts_gen, frame->pts);
        if (frame->data[3])
            av_mediacodec_release_buffer((AVMediaCodecBuffer *)frame->data[3], 1);
        s->nb_sent++;
        return 0;
    }

    ret = mediacodec_get_input_index(avctx, &index);
    if (ret < 0)
        return ret;

    if (ff_AMediaCodec_infoTryAgainLater(codec, index))
        return AVERROR(EAGAIN);

    if (index < 0) {
        av_log(avctx, AV_LOG_ERROR, "dequeue input buffer failed, %zd", index);
        return AVERROR_EXTERNAL;
    }

    if (frame) {
        input_buf = ff_AMediaCodec_getInputBuffer(codec, index, &input_size);
        if (!input_buf)
            return AVERROR_EXTERNAL;
        ret = copy_frame_to_buffer(avctx, frame, input_buf, input_size);
        if (ret < 0)
            return ret;

        pts = av_rescale_q(frame->pts, avctx->time_base, AV_TIME_BASE_Q);
        ff_dts_gen_record_pts(&s->dts_gen, frame->pts);
    } else {
        flags |= ff_AMediaCodec_getBufferFlagEndOfStream(codec);
        s->eof_sent = 1;
    }

    ff_AMediaCodec_queueInputBuffer(codec, index, 0, input_size, pts, flags);
    if (frame)
        s->nb_sent++;
    return 0;
}

/* Codecs can stop working without reporting an error */
static int mediacodec_check_progress(AVCodecContext *avctx, int progress)
{
    MediaCodecEncContext *s = avctx->priv_data;
    const int64_t now = av_gettime_relative();

    if (progress) {
        s->stuck_since = 0;
    } else if (!s->stuck_since) {
        s->stuck_since = now;
    } else if (now - s->stuck_since > MAX_STUCK_US) {
        av_log(avctx, AV_LOG_ERROR, "The encoder takes no more frames and returns nothing\n");
        return AVERROR_EXTERNAL;
    }

    return 0;
}

static int mediacodec_encode(AVCodecContext *avctx, AVPacket *pkt)
{
    MediaCodecEncContext *s = avctx->priv_data;
    int ret;

    if (s->flush_error < 0)
        return s->flush_error;

    // Return on three case:
    // 1. Serious error
    // 2. Got a packet success
    // 3. No AVFrame is available yet (don't return if get_frame return EOF)
    while (1) {
        const int draining = s->eof_sent;

        if (s->bsf) {
            ret = av_bsf_receive_packet(s->bsf, pkt);
            if (!ret)
                return 0;
            if (ret != AVERROR(EAGAIN))
                return ret;
        }

        ret = mediacodec_receive(avctx, pkt);
        if (!ret)
            s->stuck_since = 0;
        if (s->bsf) {
            if (!ret || ret == AVERROR_EOF)
                ret = av_bsf_send_packet(s->bsf, pkt);
        } else {
            if (!ret)
                return 0;
        }

        if (ret < 0 && ret != AVERROR(EAGAIN))
            return ret;

        if (!s->frame->buf[0]) {
            ret = ff_encode_get_frame(avctx, s->frame);
            if (ret && ret != AVERROR_EOF)
                return ret;
        }

        ret = mediacodec_send(avctx, s->frame->buf[0] ? s->frame : NULL);
        if (!ret)
            av_frame_unref(s->frame);
        else if (ret != AVERROR(EAGAIN))
            return ret;

        ret = mediacodec_check_progress(avctx, !ret && !draining);
        if (ret < 0)
            return ret;
    }

    return 0;
}

static int mediacodec_send_dummy_frame(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;
    int ret;

    s->frame->width = s->in_width;
    s->frame->height = s->in_height;
    s->frame->format = avctx->pix_fmt;
    s->frame->pts = 0;

    ret = av_frame_get_buffer(s->frame, 0);
    if (ret < 0)
        return ret;

    do {
        ret = mediacodec_send(avctx, s->frame);
    } while (ret == AVERROR(EAGAIN));
    av_frame_unref(s->frame);

    if (ret < 0)
        return ret;

    ret = mediacodec_send(avctx, NULL);
    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "Flush failed: %s\n", av_err2str(ret));
        return ret;
    }

    return 0;
}

static int mediacodec_receive_dummy_pkt(AVCodecContext *avctx, AVPacket *pkt)
{
    MediaCodecEncContext *s = avctx->priv_data;
    int ret;

    s->stuck_since = 0;
    do {
        ret = mediacodec_receive(avctx, pkt);
        if (ret == AVERROR(EAGAIN) && mediacodec_check_progress(avctx, 0) < 0)
            return AVERROR_EXTERNAL;
    } while (ret == AVERROR(EAGAIN));
    s->stuck_since = 0;

    if (ret < 0)
        return ret;

    do {
        ret = av_bsf_send_packet(s->bsf, pkt);
        if (ret < 0)
            return ret;
        ret = av_bsf_receive_packet(s->bsf, pkt);
    } while (ret == AVERROR(EAGAIN));

    return ret;
}

/* Set the codec up again from scratch, with the format it was configured with */
static int mediacodec_restart(AVCodecContext *avctx, const FFAMediaFormat *format)
{
    MediaCodecEncContext *s = avctx->priv_data;
    int ret = ff_AMediaCodec_stop(s->codec);

    if (ret >= 0)
        ret = ff_AMediaCodec_configure(s->codec, format, s->window, NULL,
                                       ff_AMediaCodec_getConfigureFlagEncode(s->codec));
    if (ret >= 0)
        ret = mediacodec_start(avctx);
    if (ret < 0)
        av_log(avctx, AV_LOG_ERROR, "Failed to restart MediaCodec, %s\n", av_err2str(ret));

    return ret;
}

/* Get ready for the real frames after a dummy frame */
static int mediacodec_forget_dummy(AVCodecContext *avctx, const FFAMediaFormat *format)
{
    MediaCodecEncContext *s = avctx->priv_data;
    int ret = 0;

    if (s->eof_sent) {
        s->eof_sent = 0;
        /* A flush would be enough according to the documentation, but with
         * B-frames, encoders lose track of their references after it: from
         * the second keyframe on, frames refer to some that do not exist. */
        ret = mediacodec_restart(avctx, format);
        ff_dts_gen_reset(&s->dts_gen);
        s->nb_packets = s->nb_b_frames = s->nb_sent = 0;
    }
    av_bsf_flush(s->bsf);

    return ret;
}

/* Some containers need the parameter sets before the first packet, and with a
 * window there is no frame that could be encoded to get them. So let a second
 * encoder with the same settings encode one from memory. Its parameter sets are
 * the same, which they have to be: after seeking, decoders only have these.
 * This also shows whether the encoder can do what it accepted without an error. */
static int mediacodec_borrow_extradata(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data, *helper_s;
    AVCodecContext *helper = avcodec_alloc_context3(avctx->codec);
    int ret;

    if (!helper)
        return AVERROR(ENOMEM);

    ret = av_opt_copy(helper, avctx);
    if (ret >= 0)
        ret = av_opt_copy(helper->priv_data, s);
    if (ret < 0)
        goto end;

    helper_s = helper->priv_data;
    helper_s->is_helper    = 1;
    helper_s->async_mode   = 0;
    helper_s->in_width     = s->in_width;
    helper_s->in_height    = s->in_height;
    helper_s->scale_width  = s->scale_width;
    helper_s->scale_height = s->scale_height;
    helper_s->rotation     = s->rotation;
    helper_s->flip         = s->flip;
    helper_s->crop_left    = s->crop_left;
    helper_s->crop_top     = s->crop_top;
    helper_s->crop_width   = s->crop_width;
    helper_s->crop_height  = s->crop_height;
    helper->flags    |= AV_CODEC_FLAG_GLOBAL_HEADER;
    helper->pix_fmt   = ((AVHWFramesContext *)avctx->hw_frames_ctx->data)->sw_format;
    helper->width     = avctx->width;
    helper->height    = avctx->height;
    helper->time_base = avctx->time_base;
    helper->framerate = avctx->framerate;
    helper->sample_aspect_ratio = avctx->sample_aspect_ratio;

    ret = avcodec_open2(helper, avctx->codec, NULL);
    if (ret < 0)
        goto end;

    if ((avctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER) && helper->extradata_size > 0) {
        avctx->extradata = av_mallocz(helper->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!avctx->extradata) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
        memcpy(avctx->extradata, helper->extradata, helper->extradata_size);
        avctx->extradata_size = helper->extradata_size;
    }

end:
    if (ret < 0)
        av_log(avctx, AV_LOG_ERROR, s->scale_width || s->rotation || s->flip ?
               "The encoder cannot turn %dx%d into %dx%d, %s\n" :
               "The encoder failed at a test picture, from %dx%d to %dx%d, %s\n",
               s->in_width, s->in_height, avctx->width, avctx->height, av_err2str(ret));
    avcodec_free_context(&helper);
    return ret;
}

static int mediacodec_generate_extradata(AVCodecContext *avctx, const FFAMediaFormat *format)
{
    MediaCodecEncContext *s = avctx->priv_data;
    AVPacket *pkt = NULL;
    int ret, err;
    size_t side_size;
    uint8_t *side;

    if (!(avctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER) &&
        !s->scale_width && !s->rotation && !s->flip)
        return 0;

    if (s->zero_copy && extract_extradata_support(avctx))
        return mediacodec_borrow_extradata(avctx);

    // Send dummy frame and receive a packet doesn't work in async mode
    if (s->async_mode || !s->extract_extradata) {
        av_log(avctx, s->zero_copy ? AV_LOG_VERBOSE : AV_LOG_WARNING,
               "Mediacodec encoder doesn't support AV_CODEC_FLAG_GLOBAL_HEADER. "
               "Use extract_extradata bsf when necessary.\n");
        return 0;
    }

    pkt = av_packet_alloc();
    if (!pkt)
        return AVERROR(ENOMEM);

    for (int tries = 1; ; tries++) {
        ret = mediacodec_send_dummy_frame(avctx);
        if (ret >= 0)
            ret = mediacodec_receive_dummy_pkt(avctx, pkt);
        if (ret != AVERROR_EOF || tries >= MAX_DUMMY_TRIES)
            break;
        /* Some encoders drop a frame once in a while if the end of the stream follows right
         * after it. Only if that goes on, they cannot do what they are configured for. */
        av_log(avctx, AV_LOG_VERBOSE, "No picture came back, trying again\n");
        ret = mediacodec_forget_dummy(avctx, format);
        if (ret < 0)
            goto bailout;
    }
    if (ret == AVERROR_EOF) {
        /* Happens with a few sizes, for example when Qualcomm's HEVC encoder scales
         * from a width of 3840 to 1918 */
        if (s->scale_width)
            av_log(avctx, AV_LOG_ERROR, "The encoder cannot scale %dx%d to exactly %dx%d, "
                   "try a slightly different size\n",
                   s->in_width, s->in_height, s->scale_width, s->scale_height);
        else
            av_log(avctx, AV_LOG_ERROR, "The encoder did not return a picture\n");
        ret = AVERROR_EXTERNAL;
    }
    if (ret < 0)
        goto bailout;

    side = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &side_size);
    if (side && side_size > 0) {
        avctx->extradata = av_mallocz(side_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!avctx->extradata) {
            ret = AVERROR(ENOMEM);
            goto bailout;
        }

        memcpy(avctx->extradata, side, side_size);
        avctx->extradata_size = side_size;
    }

bailout:
    err = mediacodec_forget_dummy(avctx, format);
    if (ret >= 0)
        ret = err;
    av_packet_free(&pkt);
    return ret;
}

static av_cold int mediacodec_close(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;

    stop_collecting(avctx);
    if (s->attached) {      // the window closes with the codec
        AVHWFramesContext *frames = (AVHWFramesContext *)avctx->hw_frames_ctx->data;
        const AVMediaCodecFramesContext *hwctx = frames->hwctx;
        hwctx->attach(frames, NULL);
    }
    if (s->codec) {
        ff_AMediaCodec_stop(s->codec);
        ff_AMediaCodec_delete(s->codec);
        s->codec = NULL;
    }

    if (s->window) {
        ff_mediacodec_surface_unref(s->window, avctx);
        s->window = NULL;
    }

    av_bsf_free(&s->bsf);
    av_frame_free(&s->frame);
    av_freep(&s->extradata);

    mediacodec_uninit_async_state(avctx);

    return 0;
}

static av_cold void mediacodec_flush(AVCodecContext *avctx)
{
    MediaCodecEncContext *s = avctx->priv_data;

    if (s->bsf)
        av_bsf_flush(s->bsf);
    av_frame_unref(s->frame);
    ff_dts_gen_reset(&s->dts_gen);
    stop_collecting(avctx);

    s->flush_error = ff_AMediaCodec_flush(s->codec);
    if (s->flush_error < 0) {
        av_log(avctx, AV_LOG_ERROR, "Failed to flush MediaCodec encoder\n");
        return;
    }

    s->eof_sent = 0;
    s->eos = 0;

    if (!s->async_mode)
        return;

    ff_mutex_lock(&s->input_mutex);
    ff_mutex_lock(&s->output_mutex);

    av_fifo_reset2(s->input_index);
    av_fifo_reset2(s->async_output);
    s->nb_sent = s->nb_collected = s->nb_packets = s->nb_b_frames = 0;
    s->encode_status = 0;

    ff_cond_signal(&s->output_cond);
    ff_cond_signal(&s->input_cond);

    ff_mutex_unlock(&s->output_mutex);
    ff_mutex_unlock(&s->input_mutex);

    // MediaCodec delivers input buffers only after start().
    s->flush_error = mediacodec_start(avctx);
    if (s->flush_error >= 0 && s->zero_copy)
        s->flush_error = start_collecting(avctx);
    if (s->flush_error < 0)
        av_log(avctx, AV_LOG_ERROR,
               "Failed to resume MediaCodec after async flush\n");
}

static const AVCodecHWConfigInternal *const mediacodec_hw_configs[] = {
    &(const AVCodecHWConfigInternal) {
        .public          = {
            .pix_fmt     = AV_PIX_FMT_MEDIACODEC,
            .methods     = AV_CODEC_HW_CONFIG_METHOD_AD_HOC |
                           AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX |
                           AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX,
            .device_type = AV_HWDEVICE_TYPE_MEDIACODEC,
        },
        .hwaccel         = NULL,
    },
    NULL
};

static const FFCodecDefault mediacodec_defaults[] = {
    {"g", "-1"},
    {"qmin", "-1"},
    {"qmax", "-1"},
    {NULL},
};

#define OFFSET(x) offsetof(MediaCodecEncContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
#define COMMON_OPTION                                                                                       \
    { "ndk_codec", "Use MediaCodec from NDK",                                                               \
                    OFFSET(use_ndk_codec), AV_OPT_TYPE_BOOL, {.i64 = -1}, -1, 1, VE },                      \
    { "ndk_async", "Try NDK MediaCodec in async mode",                                                      \
                    OFFSET(async_mode), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, VE },                           \
    { "codec_name", "Select codec by name",                                                                 \
                    OFFSET(name), AV_OPT_TYPE_STRING, {0}, 0, 0, VE },                                      \
    { "bitrate_mode", "Bitrate control method",                                                             \
                    OFFSET(bitrate_mode), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE, .unit = "bitrate_mode" },  \
    { "cq", "Constant quality mode",                                                                                \
                    0, AV_OPT_TYPE_CONST, {.i64 = BITRATE_MODE_CQ}, 0, 0, VE, .unit = "bitrate_mode" },             \
    { "vbr", "Variable bitrate mode",                                                                               \
                    0, AV_OPT_TYPE_CONST, {.i64 = BITRATE_MODE_VBR}, 0, 0, VE, .unit = "bitrate_mode" },            \
    { "cbr", "Constant bitrate mode",                                                                               \
                    0, AV_OPT_TYPE_CONST, {.i64 = BITRATE_MODE_CBR}, 0, 0, VE, .unit = "bitrate_mode" },            \
    { "cbr_fd", "Constant bitrate mode with frame drops",                                                           \
                    0, AV_OPT_TYPE_CONST, {.i64 = BITRATE_MODE_CBR_FD}, 0, 0, VE, .unit = "bitrate_mode" },         \
    { "pts_as_dts", "Use PTS as DTS when reorder_delay is auto. It is enabled automatically if "            \
                    "avctx max_b_frames <= 0, since most of Android devices don't output B frames "         \
                    "by default.",                                                                          \
                    OFFSET(pts_as_dts), AV_OPT_TYPE_BOOL, {.i64 = -1}, -1, 1, VE },                         \
    { "operating_rate", "The desired operating rate that the codec will need to operate at, zero for unspecified",    \
                    OFFSET(operating_rate), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, VE },                  \
    { "qp", "Constant quantization parameter for all frames, whatever the bitrate is",                      \
                    OFFSET(qp), AV_OPT_TYPE_INT, {.i64 = -1}, -1, 255, VE },                                \
    { "qp_i_min", "minimum quantization parameter for I frame",                                             \
                    OFFSET(qp_i_min), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                      \
    { "qp_p_min", "minimum quantization parameter for P frame",                                             \
                    OFFSET(qp_p_min), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                      \
    { "qp_b_min", "minimum quantization parameter for B frame",                                             \
                    OFFSET(qp_b_min), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                      \
    { "qp_i_max", "maximum quantization parameter for I frame",                                             \
                    OFFSET(qp_i_max), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                      \
    { "qp_p_max", "maximum quantization parameter for P frame",                                             \
                    OFFSET(qp_p_max), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                      \
    { "qp_b_max", "maximum quantization parameter for B frame",                                             \
                    OFFSET(qp_b_max), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                      \
    { "qp_i_init", "initial quantization parameter for I frame (Qualcomm)",                                 \
                    OFFSET(qp_i_init), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                     \
    { "qp_p_init", "initial quantization parameter for P frame (Qualcomm)",                                 \
                    OFFSET(qp_p_init), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                     \
    { "qp_b_init", "initial quantization parameter for B frame (Qualcomm)",                                 \
                    OFFSET(qp_b_init), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, VE },                     \
    { "bitrate_boost", "Percentage by which VBR may exceed the bitrate, -1 for the default of the codec "   \
                    "(Qualcomm)",                                                                           \
                    OFFSET(bitrate_boost), AV_OPT_TYPE_INT, {.i64 = 0}, -1, 100, VE },                      \
    { "chroma_qp_offset", "Chroma QP offset, lower values spend more bits on chroma (Qualcomm)",            \
                    OFFSET(chroma_qp_offset), AV_OPT_TYPE_INT, {.i64 = CHROMA_QP_OFFSET_AUTO},              \
                    CHROMA_QP_OFFSET_AUTO, 12, VE, .unit = "chroma_qp_offset" },                            \
    { "auto", "0 for SDR, the default of the codec for HDR",                                                \
                    0, AV_OPT_TYPE_CONST, {.i64 = CHROMA_QP_OFFSET_AUTO}, 0, 0, VE, .unit = "chroma_qp_offset" }, \
    { "format_params", "More MediaFormat entries for the codec, a :-separated list of key=value",           \
                    OFFSET(format_params), AV_OPT_TYPE_DICT, {0}, 0, 0, VE },                               \
    FF_DTS_GEN_REORDER_DELAY_OPTION(OFFSET(reorder_delay), VE),                                             \


#define MEDIACODEC_ENCODER_CLASS(name)              \
static const AVClass name ## _mediacodec_class = {  \
    .class_name = #name "_mediacodec",              \
    .item_name  = av_default_item_name,             \
    .option     = name ## _options,                 \
    .version    = LIBAVUTIL_VERSION_INT,            \
};                                                  \

#define DECLARE_MEDIACODEC_ENCODER(short_name, long_name, codec_id, fmts) \
MEDIACODEC_ENCODER_CLASS(short_name)                                    \
const FFCodec ff_ ## short_name ## _mediacodec_encoder = {              \
    .p.name           = #short_name "_mediacodec",                      \
    CODEC_LONG_NAME(long_name " Android MediaCodec encoder"),           \
    .p.type           = AVMEDIA_TYPE_VIDEO,                             \
    .p.id             = codec_id,                                       \
    .p.capabilities   = AV_CODEC_CAP_DR1 | AV_CODEC_CAP_DELAY |         \
                        AV_CODEC_CAP_HARDWARE |                         \
                        AV_CODEC_CAP_ENCODER_FLUSH,                     \
    .priv_data_size   = sizeof(MediaCodecEncContext),                   \
    CODEC_PIXFMTS_ARRAY(fmts),                                          \
    .color_ranges   = AVCOL_RANGE_MPEG | AVCOL_RANGE_JPEG,              \
    .defaults         = mediacodec_defaults,                            \
    .init             = mediacodec_init,                                \
    FF_CODEC_RECEIVE_PACKET_CB(mediacodec_encode),                      \
    .close            = mediacodec_close,                               \
    .flush            = mediacodec_flush,                               \
    .p.priv_class     = &short_name ## _mediacodec_class,               \
    .caps_internal    = FF_CODEC_CAP_INIT_CLEANUP,                      \
    .p.wrapper_name = "mediacodec",                                     \
    .hw_configs     = mediacodec_hw_configs,                            \
};                                                                      \

#if CONFIG_H264_MEDIACODEC_ENCODER

enum MediaCodecAvcLevel {
    AVCLevel1       = 0x01,
    AVCLevel1b      = 0x02,
    AVCLevel11      = 0x04,
    AVCLevel12      = 0x08,
    AVCLevel13      = 0x10,
    AVCLevel2       = 0x20,
    AVCLevel21      = 0x40,
    AVCLevel22      = 0x80,
    AVCLevel3       = 0x100,
    AVCLevel31      = 0x200,
    AVCLevel32      = 0x400,
    AVCLevel4       = 0x800,
    AVCLevel41      = 0x1000,
    AVCLevel42      = 0x2000,
    AVCLevel5       = 0x4000,
    AVCLevel51      = 0x8000,
    AVCLevel52      = 0x10000,
    AVCLevel6       = 0x20000,
    AVCLevel61      = 0x40000,
    AVCLevel62      = 0x80000,
};

static const AVOption h264_options[] = {
    COMMON_OPTION

    FF_AVCTX_PROFILE_OPTION("baseline",             NULL, VIDEO, AV_PROFILE_H264_BASELINE)
    FF_AVCTX_PROFILE_OPTION("constrained_baseline", NULL, VIDEO, AV_PROFILE_H264_CONSTRAINED_BASELINE)
    FF_AVCTX_PROFILE_OPTION("main",                 NULL, VIDEO, AV_PROFILE_H264_MAIN)
    FF_AVCTX_PROFILE_OPTION("extended",             NULL, VIDEO, AV_PROFILE_H264_EXTENDED)
    FF_AVCTX_PROFILE_OPTION("high",                 NULL, VIDEO, AV_PROFILE_H264_HIGH)
    FF_AVCTX_PROFILE_OPTION("high10",               NULL, VIDEO, AV_PROFILE_H264_HIGH_10)
    FF_AVCTX_PROFILE_OPTION("high422",              NULL, VIDEO, AV_PROFILE_H264_HIGH_422)
    FF_AVCTX_PROFILE_OPTION("high444",              NULL, VIDEO, AV_PROFILE_H264_HIGH_444)

    { "level", "Specify level",
                OFFSET(level), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, VE, .unit = "level" },
    { "1",      "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel1  }, 0, 0, VE, .unit = "level" },
    { "1b",     "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel1b }, 0, 0, VE, .unit = "level" },
    { "1.1",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel11 }, 0, 0, VE, .unit = "level" },
    { "1.2",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel12 }, 0, 0, VE, .unit = "level" },
    { "1.3",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel13 }, 0, 0, VE, .unit = "level" },
    { "2",      "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel2  }, 0, 0, VE, .unit = "level" },
    { "2.1",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel21 }, 0, 0, VE, .unit = "level" },
    { "2.2",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel22 }, 0, 0, VE, .unit = "level" },
    { "3",      "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel3  }, 0, 0, VE, .unit = "level" },
    { "3.1",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel31 }, 0, 0, VE, .unit = "level" },
    { "3.2",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel32 }, 0, 0, VE, .unit = "level" },
    { "4",      "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel4  }, 0, 0, VE, .unit = "level" },
    { "4.1",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel41 }, 0, 0, VE, .unit = "level" },
    { "4.2",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel42 }, 0, 0, VE, .unit = "level" },
    { "5",      "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel5  }, 0, 0, VE, .unit = "level" },
    { "5.1",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel51 }, 0, 0, VE, .unit = "level" },
    { "5.2",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel52 }, 0, 0, VE, .unit = "level" },
    { "6.0",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel6  }, 0, 0, VE, .unit = "level" },
    { "6.1",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel61 }, 0, 0, VE, .unit = "level" },
    { "6.2",    "", 0, AV_OPT_TYPE_CONST, { .i64 = AVCLevel62 }, 0, 0, VE, .unit = "level" },
    { NULL, }
};

DECLARE_MEDIACODEC_ENCODER(h264, "H.264", AV_CODEC_ID_H264, pix_fmts_8bit)

#endif  // CONFIG_H264_MEDIACODEC_ENCODER

#if CONFIG_HEVC_MEDIACODEC_ENCODER

enum MediaCodecHevcLevel {
    HEVCMainTierLevel1  = 0x1,
    HEVCHighTierLevel1  = 0x2,
    HEVCMainTierLevel2  = 0x4,
    HEVCHighTierLevel2  = 0x8,
    HEVCMainTierLevel21 = 0x10,
    HEVCHighTierLevel21 = 0x20,
    HEVCMainTierLevel3  = 0x40,
    HEVCHighTierLevel3  = 0x80,
    HEVCMainTierLevel31 = 0x100,
    HEVCHighTierLevel31 = 0x200,
    HEVCMainTierLevel4  = 0x400,
    HEVCHighTierLevel4  = 0x800,
    HEVCMainTierLevel41 = 0x1000,
    HEVCHighTierLevel41 = 0x2000,
    HEVCMainTierLevel5  = 0x4000,
    HEVCHighTierLevel5  = 0x8000,
    HEVCMainTierLevel51 = 0x10000,
    HEVCHighTierLevel51 = 0x20000,
    HEVCMainTierLevel52 = 0x40000,
    HEVCHighTierLevel52 = 0x80000,
    HEVCMainTierLevel6  = 0x100000,
    HEVCHighTierLevel6  = 0x200000,
    HEVCMainTierLevel61 = 0x400000,
    HEVCHighTierLevel61 = 0x800000,
    HEVCMainTierLevel62 = 0x1000000,
    HEVCHighTierLevel62 = 0x2000000,
};

static const AVOption hevc_options[] = {
    COMMON_OPTION

    FF_AVCTX_PROFILE_OPTION("main",   NULL, VIDEO, AV_PROFILE_HEVC_MAIN)
    FF_AVCTX_PROFILE_OPTION("main10", NULL, VIDEO, AV_PROFILE_HEVC_MAIN_10)

    { "level", "Specify tier and level",
                OFFSET(level), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, VE, .unit = "level" },
    { "m1",    "Main tier level 1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel1  },  0, 0, VE,  .unit = "level" },
    { "h1",    "High tier level 1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel1  },  0, 0, VE,  .unit = "level" },
    { "m2",    "Main tier level 2",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel2  },  0, 0, VE,  .unit = "level" },
    { "h2",    "High tier level 2",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel2  },  0, 0, VE,  .unit = "level" },
    { "m2.1",  "Main tier level 2.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel21 },  0, 0, VE,  .unit = "level" },
    { "h2.1",  "High tier level 2.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel21 },  0, 0, VE,  .unit = "level" },
    { "m3",    "Main tier level 3",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel3  },  0, 0, VE,  .unit = "level" },
    { "h3",    "High tier level 3",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel3  },  0, 0, VE,  .unit = "level" },
    { "m3.1",  "Main tier level 3.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel31 },  0, 0, VE,  .unit = "level" },
    { "h3.1",  "High tier level 3.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel31 },  0, 0, VE,  .unit = "level" },
    { "m4",    "Main tier level 4",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel4  },  0, 0, VE,  .unit = "level" },
    { "h4",    "High tier level 4",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel4  },  0, 0, VE,  .unit = "level" },
    { "m4.1",  "Main tier level 4.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel41 },  0, 0, VE,  .unit = "level" },
    { "h4.1",  "High tier level 4.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel41 },  0, 0, VE,  .unit = "level" },
    { "m5",    "Main tier level 5",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel5  },  0, 0, VE,  .unit = "level" },
    { "h5",    "High tier level 5",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel5  },  0, 0, VE,  .unit = "level" },
    { "m5.1",  "Main tier level 5.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel51 },  0, 0, VE,  .unit = "level" },
    { "h5.1",  "High tier level 5.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel51 },  0, 0, VE,  .unit = "level" },
    { "m5.2",  "Main tier level 5.2",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel52 },  0, 0, VE,  .unit = "level" },
    { "h5.2",  "High tier level 5.2",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel52 },  0, 0, VE,  .unit = "level" },
    { "m6",    "Main tier level 6",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel6  },  0, 0, VE,  .unit = "level" },
    { "h6",    "High tier level 6",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel6  },  0, 0, VE,  .unit = "level" },
    { "m6.1",  "Main tier level 6.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel61 },  0, 0, VE,  .unit = "level" },
    { "h6.1",  "High tier level 6.1",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel61 },  0, 0, VE,  .unit = "level" },
    { "m6.2",  "Main tier level 6.2",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCMainTierLevel62 },  0, 0, VE,  .unit = "level" },
    { "h6.2",  "High tier level 6.2",
                0, AV_OPT_TYPE_CONST, { .i64 = HEVCHighTierLevel62 },  0, 0, VE,  .unit = "level" },
    { NULL, }
};

DECLARE_MEDIACODEC_ENCODER(hevc, "H.265", AV_CODEC_ID_HEVC, pix_fmts_10bit)

#endif  // CONFIG_HEVC_MEDIACODEC_ENCODER

#if CONFIG_VP8_MEDIACODEC_ENCODER

enum MediaCodecVP8Level {
    VP8Level_Version0 = 0x01,
    VP8Level_Version1 = 0x02,
    VP8Level_Version2 = 0x04,
    VP8Level_Version3 = 0x08,
};

static const AVOption vp8_options[] = {
    COMMON_OPTION
    { "level", "Specify tier and level",
                OFFSET(level), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, VE, .unit = "level" },
    { "V0",    "Level Version 0",
                0, AV_OPT_TYPE_CONST, { .i64 = VP8Level_Version0 },  0, 0, VE,  .unit = "level" },
    { "V1",    "Level Version 1",
                0, AV_OPT_TYPE_CONST, { .i64 = VP8Level_Version1 },  0, 0, VE,  .unit = "level" },
    { "V2",    "Level Version 2",
                0, AV_OPT_TYPE_CONST, { .i64 = VP8Level_Version2 },  0, 0, VE,  .unit = "level" },
    { "V3",    "Level Version 3",
                0, AV_OPT_TYPE_CONST, { .i64 = VP8Level_Version3 },  0, 0, VE,  .unit = "level" },
    { NULL, }
};

DECLARE_MEDIACODEC_ENCODER(vp8, "VP8", AV_CODEC_ID_VP8, pix_fmts_8bit)

#endif  // CONFIG_VP8_MEDIACODEC_ENCODER

#if CONFIG_VP9_MEDIACODEC_ENCODER

enum MediaCodecVP9Level {
    VP9Level1  = 0x1,
    VP9Level11  = 0x2,
    VP9Level2  = 0x4,
    VP9Level21  = 0x8,
    VP9Level3 = 0x10,
    VP9Level31 = 0x20,
    VP9Level4  = 0x40,
    VP9Level41  = 0x80,
    VP9Level5 = 0x100,
    VP9Level51 = 0x200,
    VP9Level52  = 0x400,
    VP9Level6  = 0x800,
    VP9Level61 = 0x1000,
    VP9Level62 = 0x2000,
};

static const AVOption vp9_options[] = {
    COMMON_OPTION

    FF_AVCTX_PROFILE_OPTION("profile0",   NULL, VIDEO, AV_PROFILE_VP9_0)
    FF_AVCTX_PROFILE_OPTION("profile1",   NULL, VIDEO, AV_PROFILE_VP9_1)
    FF_AVCTX_PROFILE_OPTION("profile2",   NULL, VIDEO, AV_PROFILE_VP9_2)
    FF_AVCTX_PROFILE_OPTION("profile3",   NULL, VIDEO, AV_PROFILE_VP9_3)

    { "level", "Specify tier and level",
                OFFSET(level), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, VE, .unit = "level" },
    { "1",     "Level 1",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level1  },  0, 0, VE,  .unit = "level" },
    { "1.1",   "Level 1.1",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level11 },  0, 0, VE,  .unit = "level" },
    { "2",     "Level 2",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level2  },  0, 0, VE,  .unit = "level" },
    { "2.1",   "Level 2.1",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level21 },  0, 0, VE,  .unit = "level" },
    { "3",     "Level 3",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level3  },  0, 0, VE,  .unit = "level" },
    { "3.1",   "Level 3.1",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level31 },  0, 0, VE,  .unit = "level" },
    { "4",     "Level 4",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level4  },  0, 0, VE,  .unit = "level" },
    { "4.1",   "Level 4.1",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level41 },  0, 0, VE,  .unit = "level" },
    { "5",     "Level 5",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level5  },  0, 0, VE,  .unit = "level" },
    { "5.1",   "Level 5.1",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level51 },  0, 0, VE,  .unit = "level" },
    { "5.2",   "Level 5.2",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level52 },  0, 0, VE,  .unit = "level" },
    { "6",     "Level 6",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level6  },  0, 0, VE,  .unit = "level" },
    { "6.1",   "Level 6.1",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level61 },  0, 0, VE,  .unit = "level" },
    { "6.2",   "Level 6.2",
                0, AV_OPT_TYPE_CONST, { .i64 = VP9Level62 },  0, 0, VE,  .unit = "level" },
    { NULL, }
};

DECLARE_MEDIACODEC_ENCODER(vp9, "VP9", AV_CODEC_ID_VP9, pix_fmts_10bit)

#endif  // CONFIG_VP9_MEDIACODEC_ENCODER

#if CONFIG_MPEG4_MEDIACODEC_ENCODER

enum MediaCodecMpeg4Level {
    MPEG4Level0  = 0x01,
    MPEG4Level0b  = 0x02,
    MPEG4Level1 = 0x04,
    MPEG4Level2  = 0x08,
    MPEG4Level3 = 0x10,
    MPEG4Level3b = 0x18,
    MPEG4Level4 = 0x20,
    MPEG4Level4a  = 0x40,
    MPEG4Level5  = 0x80,
    MPEG4Level6 = 0x100,
};

static const AVOption mpeg4_options[] = {
    COMMON_OPTION

    FF_MPEG4_PROFILE_OPTS

    { "level", "Specify tier and level",
                OFFSET(level), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, VE, .unit = "level" },
    { "0",     "Level 0",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level0  },  0, 0, VE,  .unit = "level" },
    { "0b",    "Level 0b",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level0b },  0, 0, VE,  .unit = "level" },
    { "1",     "Level 1",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level1  },  0, 0, VE,  .unit = "level" },
    { "2",     "Level 2",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level2 },  0, 0, VE,  .unit = "level" },
    { "3",     "Level 3",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level3  },  0, 0, VE,  .unit = "level" },
    { "3b",    "Level 3b",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level3b },  0, 0, VE,  .unit = "level" },
    { "4",     "Level 4",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level4  },  0, 0, VE,  .unit = "level" },
    { "4a",    "Level 4a",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level4a },  0, 0, VE,  .unit = "level" },
    { "5",     "Level 5",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level5  },  0, 0, VE,  .unit = "level" },
    { "6",     "Level 6",
                0, AV_OPT_TYPE_CONST, { .i64 = MPEG4Level6  },  0, 0, VE,  .unit = "level" },
    { NULL, }
};

DECLARE_MEDIACODEC_ENCODER(mpeg4, "MPEG-4", AV_CODEC_ID_MPEG4, pix_fmts_8bit)

#endif  // CONFIG_MPEG4_MEDIACODEC_ENCODER

#if CONFIG_AV1_MEDIACODEC_ENCODER

enum MediaCodecAV1Level {
    AV1Level2  = 0x1,
    AV1Level21 = 0x2,
    AV1Level22 = 0x4,
    AV1Level23 = 0x8,
    AV1Level3  = 0x10,
    AV1Level31 = 0x20,
    AV1Level32 = 0x40,
    AV1Level33 = 0x80,
    AV1Level4  = 0x100,
    AV1Level41 = 0x200,
    AV1Level42 = 0x400,
    AV1Level43 = 0x800,
    AV1Level5  = 0x1000,
    AV1Level51 = 0x2000,
    AV1Level52 = 0x4000,
    AV1Level53 = 0x8000,
    AV1Level6  = 0x10000,
    AV1Level61 = 0x20000,
    AV1Level62 = 0x40000,
    AV1Level63 = 0x80000,
    AV1Level7  = 0x100000,
    AV1Level71 = 0x200000,
    AV1Level72 = 0x400000,
    AV1Level73 = 0x800000,
};

static const AVOption av1_options[] = {
    COMMON_OPTION

    FF_AV1_PROFILE_OPTS

    { "level", "Specify tier and level",
                OFFSET(level), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, VE, .unit = "level" },
    { "2",     "Level 2",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level2  },  0, 0, VE,  .unit = "level" },
    { "2.1",    "Level 2.1",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level21 },  0, 0, VE,  .unit = "level" },
    { "2.2",    "Level 2.2",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level22 },  0, 0, VE,  .unit = "level" },
    { "2.3",    "Level 2.3",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level23 },  0, 0, VE,  .unit = "level" },
    { "3",      "Level 3",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level3  },  0, 0, VE,  .unit = "level" },
    { "3.1",    "Level 3.1",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level31 },  0, 0, VE,  .unit = "level" },
    { "3.2",    "Level 3.2",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level32 },  0, 0, VE,  .unit = "level" },
    { "3.3",    "Level 3.3",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level33 },  0, 0, VE,  .unit = "level" },
    { "4",      "Level 4",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level4  },  0, 0, VE,  .unit = "level" },
    { "4.1",    "Level 4.1",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level41 },  0, 0, VE,  .unit = "level" },
    { "4.2",    "Level 4.2",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level42 },  0, 0, VE,  .unit = "level" },
    { "4.3",    "Level 4.3",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level43 },  0, 0, VE,  .unit = "level" },
    { "5",      "Level 5",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level5  },  0, 0, VE,  .unit = "level" },
    { "5.1",    "Level 5.1",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level51 },  0, 0, VE,  .unit = "level" },
    { "5.2",    "Level 5.2",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level52 },  0, 0, VE,  .unit = "level" },
    { "5.3",    "Level 5.3",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level53 },  0, 0, VE,  .unit = "level" },
    { "6",      "Level 6",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level6  },  0, 0, VE,  .unit = "level" },
    { "6.1",    "Level 6.1",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level61 },  0, 0, VE,  .unit = "level" },
    { "6.2",    "Level 6.2",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level62 },  0, 0, VE,  .unit = "level" },
    { "6.3",    "Level 6.3",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level63 },  0, 0, VE,  .unit = "level" },
    { "7",      "Level 7",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level7  },  0, 0, VE,  .unit = "level" },
    { "7.1",    "Level 7.1",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level71 },  0, 0, VE,  .unit = "level" },
    { "7.2",    "Level 7.2",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level72 },  0, 0, VE,  .unit = "level" },
    { "7.3",    "Level 7.3",
                0, AV_OPT_TYPE_CONST, { .i64 = AV1Level73 },  0, 0, VE,  .unit = "level" },
    { NULL, }
};

DECLARE_MEDIACODEC_ENCODER(av1, "AV1", AV_CODEC_ID_AV1, pix_fmts_10bit)

#endif  // CONFIG_AV1_MEDIACODEC_ENCODER
