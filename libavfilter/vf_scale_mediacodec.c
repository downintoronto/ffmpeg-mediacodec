/*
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

/**
 * @file
 * Scaling and rotation by a MediaCodec encoder
 *
 * MediaCodec frames are not pictures yet, their decoder renders them straight into
 * the window of the encoder. Some encoders can transform what arrives there before
 * they encode it. These filters do not touch any picture, they only write down in
 * the frames context what the encoder has to do.
 */

#include "config_components.h"

#include "libavutil/common.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_mediacodec.h"
#include "libavutil/opt.h"

#include "avfilter.h"
#include "filters.h"
#include "formats.h"
#include "scale_eval.h"
#include "transpose.h"
#include "video.h"

typedef struct MediaCodecTransformContext {
    const AVClass *class;

    /* scale_mediacodec */
    char *w_expr, *h_expr;
    int force_original_aspect_ratio;
    int force_divisible_by;
    int reset_sar;

    /* transpose_mediacodec */
    int dir;
    int passthrough;
} MediaCodecTransformContext;

/* The frames context we put on top of the decoder's keeps a reference to it */
static AVHWFramesContext *source_of(AVHWFramesContext *frames)
{
    return (AVHWFramesContext *)((AVBufferRef *)frames->user_opaque)->data;
}

static int transform_attach(AVHWFramesContext *frames, void *native_window)
{
    AVHWFramesContext *source = source_of(frames);
    return ((AVMediaCodecFramesContext *)source->hwctx)->attach(source, native_window);
}

static int transform_render(AVHWFramesContext *frames, const AVFrame *frame, int64_t timestamp)
{
    AVHWFramesContext *source = source_of(frames);
    return ((AVMediaCodecFramesContext *)source->hwctx)->render(source, frame, timestamp);
}

static void transform_free(AVHWFramesContext *frames)
{
    AVBufferRef *source = frames->user_opaque;
    av_buffer_unref(&source);
}

/**
 * Give the output a frames context of its size that asks for the transformation of
 * the input plus an optional flip and a rotation.
 */
static int transform_config(AVFilterLink *outlink, int hflip, int rotation)
{
    AVFilterContext *avctx = outlink->src;
    AVFilterLink   *inlink = avctx->inputs[0];
    AVBufferRef     *inref = ff_filter_link(inlink)->hw_frames_ctx, *ref;
    const AVHWFramesContext *in;
    const AVMediaCodecFramesContext *in_hwctx;
    AVHWFramesContext *out;
    AVMediaCodecFramesContext *out_hwctx;
    int ret;

    if (!inref) {
        av_log(avctx, AV_LOG_ERROR, "The input has no frames context. "
               "With ffmpeg, set the option zero_copy of the decoder to 1\n");
        return AVERROR(EINVAL);
    }
    in       = (const AVHWFramesContext *)inref->data;
    in_hwctx = in->hwctx;
    if (in->format != AV_PIX_FMT_MEDIACODEC || !in_hwctx->attach || !in_hwctx->render) {
        av_log(avctx, AV_LOG_ERROR, "The decoder renders into a window of its own. "
               "With ffmpeg, set its option zero_copy to 1\n");
        return AVERROR(EINVAL);
    }

    ref = av_hwframe_ctx_alloc(in->device_ref);
    if (!ref)
        return AVERROR(ENOMEM);
    out       = (AVHWFramesContext *)ref->data;
    out_hwctx = out->hwctx;

    out->user_opaque = av_buffer_ref(inref);
    if (!out->user_opaque) {
        av_buffer_unref(&ref);
        return AVERROR(ENOMEM);
    }
    out->free      = transform_free;
    out->format    = in->format;
    out->sw_format = in->sw_format;
    out->width     = outlink->w;
    out->height    = outlink->h;

    out_hwctx->attach         = transform_attach;
    out_hwctx->render         = transform_render;
    out_hwctx->buffer_width   = in_hwctx->buffer_width;
    out_hwctx->buffer_height  = in_hwctx->buffer_height;
    out_hwctx->crop_left      = in_hwctx->crop_left;
    out_hwctx->crop_top       = in_hwctx->crop_top;
    out_hwctx->picture_width  = in_hwctx->picture_width  ? in_hwctx->picture_width  : in->width;
    out_hwctx->picture_height = in_hwctx->picture_height ? in_hwctx->picture_height : in->height;

    /* Flipping after a rotation is the same as flipping before the opposite one */
    out_hwctx->hflip    = in_hwctx->hflip ^ hflip;
    out_hwctx->rotation = ((hflip ? 360 - in_hwctx->rotation : in_hwctx->rotation) + rotation) % 360;

    ret = av_hwframe_ctx_init(ref);
    if (ret < 0) {
        av_buffer_unref(&ref);
        return ret;
    }

    av_buffer_unref(&ff_filter_link(outlink)->hw_frames_ctx);
    ff_filter_link(outlink)->hw_frames_ctx = ref;

    return 0;
}

static int filter_frame(AVFilterLink *inlink, AVFrame *frame)
{
    AVFilterLink *outlink = inlink->dst->outputs[0];
    AVBufferRef *ref = av_buffer_ref(ff_filter_link(outlink)->hw_frames_ctx);

    if (!ref) {
        av_frame_free(&frame);
        return AVERROR(ENOMEM);
    }
    av_buffer_unref(&frame->hw_frames_ctx);
    frame->hw_frames_ctx       = ref;
    frame->width               = outlink->w;
    frame->height              = outlink->h;
    frame->sample_aspect_ratio = outlink->sample_aspect_ratio;
    av_frame_side_data_remove_by_props(&frame->side_data, &frame->nb_side_data,
                                       AV_SIDE_DATA_PROP_SIZE_DEPENDENT);

    return ff_filter_frame(outlink, frame);
}

static const AVFilterPad inputs[] = {
    {
        .name         = "default",
        .type         = AVMEDIA_TYPE_VIDEO,
        .filter_frame = filter_frame,
    },
};

#define OFFSET(x) offsetof(MediaCodecTransformContext, x)
#define FLAGS (AV_OPT_FLAG_FILTERING_PARAM | AV_OPT_FLAG_VIDEO_PARAM)

#if CONFIG_SCALE_MEDIACODEC_FILTER

static int scale_config_output(AVFilterLink *outlink)
{
    AVFilterContext *avctx = outlink->src;
    MediaCodecTransformContext *s = avctx->priv;
    AVFilterLink *inlink = avctx->inputs[0];
    double w_adj = 1.0;
    int w, h, ret;

    ret = ff_scale_eval_dimensions(s, s->w_expr, s->h_expr, inlink, outlink, &w, &h);
    if (ret < 0)
        return ret;

    if (s->reset_sar)
        w_adj = inlink->sample_aspect_ratio.num ? av_q2d(inlink->sample_aspect_ratio) : 1;
    ret = ff_scale_adjust_dimensions(inlink, &w, &h, s->force_original_aspect_ratio,
                                     s->force_divisible_by, w_adj);
    if (ret < 0)
        return ret;

    /* Chroma is subsampled in both directions */
    outlink->w = FFALIGN(w, 2);
    outlink->h = FFALIGN(h, 2);

    if (outlink->w > inlink->w || outlink->h > inlink->h) {
        av_log(avctx, AV_LOG_ERROR, "Cannot scale %dx%d up to %dx%d, encoders only scale down\n",
               inlink->w, inlink->h, outlink->w, outlink->h);
        return AVERROR(EINVAL);
    }

    if (s->reset_sar)
        outlink->sample_aspect_ratio = (AVRational){ 1, 1 };
    else if (inlink->sample_aspect_ratio.num)
        outlink->sample_aspect_ratio = av_mul_q((AVRational){ outlink->h * inlink->w, outlink->w * inlink->h },
                                                inlink->sample_aspect_ratio);

    av_log(avctx, AV_LOG_VERBOSE, "w:%d h:%d -> w:%d h:%d\n", inlink->w, inlink->h, outlink->w, outlink->h);

    return transform_config(outlink, 0, 0);
}

static const AVFilterPad scale_outputs[] = {
    {
        .name         = "default",
        .type         = AVMEDIA_TYPE_VIDEO,
        .config_props = scale_config_output,
    },
};

static const AVOption scale_mediacodec_options[] = {
    { "w", "Output video width",  OFFSET(w_expr), AV_OPT_TYPE_STRING, { .str = "iw" }, .flags = FLAGS },
    { "h", "Output video height", OFFSET(h_expr), AV_OPT_TYPE_STRING, { .str = "ih" }, .flags = FLAGS },
    { "force_original_aspect_ratio", "decrease or increase w/h if necessary to keep the original AR", OFFSET(force_original_aspect_ratio), AV_OPT_TYPE_INT, { .i64 = SCALE_FORCE_OAR_DISABLE }, 0, SCALE_FORCE_OAR_NB-1, FLAGS, .unit = "force_oar" },
        { "disable",  NULL, 0, AV_OPT_TYPE_CONST, { .i64 = SCALE_FORCE_OAR_DISABLE  }, 0, 0, FLAGS, .unit = "force_oar" },
        { "decrease", NULL, 0, AV_OPT_TYPE_CONST, { .i64 = SCALE_FORCE_OAR_DECREASE }, 0, 0, FLAGS, .unit = "force_oar" },
        { "increase", NULL, 0, AV_OPT_TYPE_CONST, { .i64 = SCALE_FORCE_OAR_INCREASE }, 0, 0, FLAGS, .unit = "force_oar" },
    { "force_divisible_by", "enforce that the output resolution is divisible by a defined integer when force_original_aspect_ratio is used", OFFSET(force_divisible_by), AV_OPT_TYPE_INT, { .i64 = 2 }, 1, 256, FLAGS },
    { "reset_sar", "reset SAR to 1 and scale to square pixels if scaling proportionally", OFFSET(reset_sar), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, FLAGS },
    { NULL }
};

AVFILTER_DEFINE_CLASS(scale_mediacodec);

const FFFilter ff_vf_scale_mediacodec = {
    .p.name         = "scale_mediacodec",
    .p.description  = NULL_IF_CONFIG_SMALL("Let a MediaCodec encoder scale the video down."),
    .p.priv_class   = &scale_mediacodec_class,
    .p.flags        = AVFILTER_FLAG_HWDEVICE,
    .priv_size      = sizeof(MediaCodecTransformContext),
    FILTER_INPUTS(inputs),
    FILTER_OUTPUTS(scale_outputs),
    FILTER_SINGLE_PIXFMT(AV_PIX_FMT_MEDIACODEC),
    .flags_internal = FF_FILTER_FLAG_HWFRAME_AWARE,
};
#endif /* CONFIG_SCALE_MEDIACODEC_FILTER */

#if CONFIG_TRANSPOSE_MEDIACODEC_FILTER

static int transpose_config_output(AVFilterLink *outlink)
{
    /* hflip is applied before the rotation */
    static const struct {
        int hflip, rotation;
    } transforms[] = {
        [TRANSPOSE_CCLOCK_FLIP] = { 1, 270 },
        [TRANSPOSE_CLOCK]       = { 0,  90 },
        [TRANSPOSE_CCLOCK]      = { 0, 270 },
        [TRANSPOSE_CLOCK_FLIP]  = { 1,  90 },
        [TRANSPOSE_REVERSAL]    = { 0, 180 },
        [TRANSPOSE_HFLIP]       = { 1,   0 },
        [TRANSPOSE_VFLIP]       = { 1, 180 },
    };
    AVFilterContext *avctx = outlink->src;
    MediaCodecTransformContext *s = avctx->priv;
    AVFilterLink *inlink = avctx->inputs[0];
    int hflip = transforms[s->dir].hflip, rotation = transforms[s->dir].rotation;

    if ((inlink->w >= inlink->h && s->passthrough == TRANSPOSE_PT_TYPE_LANDSCAPE) ||
        (inlink->w <= inlink->h && s->passthrough == TRANSPOSE_PT_TYPE_PORTRAIT))
        hflip = rotation = 0;

    outlink->w = inlink->w;
    outlink->h = inlink->h;
    if (rotation % 180) {
        FFSWAP(int, outlink->w, outlink->h);
        if (inlink->sample_aspect_ratio.num)
            outlink->sample_aspect_ratio = av_div_q((AVRational){ 1, 1 }, inlink->sample_aspect_ratio);
    }
    av_log(avctx, AV_LOG_VERBOSE, "w:%d h:%d -> w:%d h:%d, flip:%d rotation:%d\n",
           inlink->w, inlink->h, outlink->w, outlink->h, hflip, rotation);

    return transform_config(outlink, hflip, rotation);
}

static const AVFilterPad transpose_outputs[] = {
    {
        .name         = "default",
        .type         = AVMEDIA_TYPE_VIDEO,
        .config_props = transpose_config_output,
    },
};

static const AVOption transpose_mediacodec_options[] = {
    { "dir", "set transpose direction", OFFSET(dir), AV_OPT_TYPE_INT, { .i64 = TRANSPOSE_CCLOCK_FLIP }, 0, 6, FLAGS, .unit = "dir" },
        { "cclock_flip", "rotate counter-clockwise with vertical flip", 0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_CCLOCK_FLIP }, .flags = FLAGS, .unit = "dir" },
        { "clock",       "rotate clockwise",                            0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_CLOCK       }, .flags = FLAGS, .unit = "dir" },
        { "cclock",      "rotate counter-clockwise",                    0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_CCLOCK      }, .flags = FLAGS, .unit = "dir" },
        { "clock_flip",  "rotate clockwise with vertical flip",         0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_CLOCK_FLIP  }, .flags = FLAGS, .unit = "dir" },
        { "reversal",    "rotate by half-turn",                         0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_REVERSAL    }, .flags = FLAGS, .unit = "dir" },
        { "hflip",       "flip horizontally",                           0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_HFLIP       }, .flags = FLAGS, .unit = "dir" },
        { "vflip",       "flip vertically",                             0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_VFLIP       }, .flags = FLAGS, .unit = "dir" },
    { "passthrough", "do not apply transposition if the input matches the specified geometry", OFFSET(passthrough), AV_OPT_TYPE_INT, { .i64 = TRANSPOSE_PT_TYPE_NONE }, 0, 2, FLAGS, .unit = "passthrough" },
        { "none",      "always apply transposition",  0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_PT_TYPE_NONE      }, .flags = FLAGS, .unit = "passthrough" },
        { "portrait",  "preserve portrait geometry",  0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_PT_TYPE_PORTRAIT  }, .flags = FLAGS, .unit = "passthrough" },
        { "landscape", "preserve landscape geometry", 0, AV_OPT_TYPE_CONST, { .i64 = TRANSPOSE_PT_TYPE_LANDSCAPE }, .flags = FLAGS, .unit = "passthrough" },
    { NULL }
};

AVFILTER_DEFINE_CLASS(transpose_mediacodec);

const FFFilter ff_vf_transpose_mediacodec = {
    .p.name         = "transpose_mediacodec",
    .p.description  = NULL_IF_CONFIG_SMALL("Let a MediaCodec encoder rotate or flip the video."),
    .p.priv_class   = &transpose_mediacodec_class,
    .p.flags        = AVFILTER_FLAG_HWDEVICE,
    .priv_size      = sizeof(MediaCodecTransformContext),
    FILTER_INPUTS(inputs),
    FILTER_OUTPUTS(transpose_outputs),
    FILTER_SINGLE_PIXFMT(AV_PIX_FMT_MEDIACODEC),
    .flags_internal = FF_FILTER_FLAG_HWFRAME_AWARE,
};
#endif /* CONFIG_TRANSPOSE_MEDIACODEC_FILTER */
