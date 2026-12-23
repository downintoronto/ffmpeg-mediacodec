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

#ifndef AVCODEC_MEDIACODECDEC_COMMON_H
#define AVCODEC_MEDIACODECDEC_COMMON_H

#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/types.h>

#include "libavutil/frame.h"
#include "libavutil/pixfmt.h"

#include "avcodec.h"
#include "mediacodec_wrapper.h"

/* Shared by the decoder and its surface frames, which can outlive the decoder.
 * Do not store the AVCodecContext in here: it may be gone when the last frames
 * are rendered or released, possibly on another thread. */
typedef struct MediaCodecDecContext {

    atomic_int refcount;
    atomic_int hw_buffer_count;

    char *codec_name;
    /* Codec asked for by the user, only valid while initializing */
    const char *requested_name;

    FFAMediaCodec *codec;
    FFAMediaFormat *format;
    /* Set once the codec has signalled an output format or produced output.
     * Until then format is the one set up at configure time and its stream
     * info is not applied.
     */
    bool has_output_format;

    void *surface;

    int started;
    int draining;
    int flushing;
    int eos;

    int width;
    int height;
    int stride;
    int slice_height;
    int color_format;
    int crop_top;
    int crop_bottom;
    int crop_left;
    int crop_right;
    int display_width;
    int display_height;

    uint64_t output_buffer_count;

    /* The last packets, to find out later which one a frame comes from. More than a codec
     * can hold at once. */
    struct {
        int64_t pts;            // that the codec got, in microseconds
        int64_t duration;
        bool made_up;           // the packet had no timestamp
        bool discard;           // the frame is not meant to be shown
    } sent[128];
    uint64_t nb_sent;
    bool warned_no_pts;
    ssize_t current_input_buffer;

    bool delay_flush;
    atomic_int serial;

    bool use_ndk_codec;
    /* P010 output was requested from the codec */
    bool p010;
    /* Ask for asynchronous mode, used if queue is set after initializing */
    bool async;
    struct MediaCodecDecQueue *queue;

    /* Output frames that an encoder can render into its own input window */
    bool zero_copy;
    /* Serial of the queue when current_input_buffer was obtained */
    int input_serial;
    /* Timeouts in a row with neither input accepted nor output produced */
    int idle_timeouts;
} MediaCodecDecContext;

int ff_mediacodec_dec_init(AVCodecContext *avctx,
                           MediaCodecDecContext *s,
                           const char *mime,
                           FFAMediaFormat *format);

/** Returns the index of an input buffer, or a negative value without one. */
ssize_t ff_mediacodec_dec_dequeue_input(MediaCodecDecContext *s, int64_t timeout_us);

int ff_mediacodec_dec_send(AVCodecContext *avctx,
                           MediaCodecDecContext *s,
                           AVPacket *pkt,
                           bool wait);

int ff_mediacodec_dec_receive(AVCodecContext *avctx,
                              MediaCodecDecContext *s,
                              AVFrame *frame,
                              bool wait);

int ff_mediacodec_dec_flush(AVCodecContext *avctx,
                            MediaCodecDecContext *s);

int ff_mediacodec_dec_close(AVCodecContext *avctx,
                            MediaCodecDecContext *s);

int ff_mediacodec_dec_is_flushing(AVCodecContext *avctx,
                                  MediaCodecDecContext *s);

typedef struct MediaCodecBuffer {

    MediaCodecDecContext *ctx;
    /* With zero-copy this is protected by the mutex of the queue, and negative
     * while the picture is being decoded again */
    ssize_t index;
    int64_t pts;
    atomic_int released;
    int serial;

} MediaCodecBuffer;

#endif /* AVCODEC_MEDIACODECDEC_COMMON_H */
