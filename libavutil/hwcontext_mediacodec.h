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

#ifndef AVUTIL_HWCONTEXT_MEDIACODEC_H
#define AVUTIL_HWCONTEXT_MEDIACODEC_H

#include <stdint.h>

#include "frame.h"
#include "hwcontext.h"

/**
 * MediaCodec details.
 *
 * Allocated as AVHWDeviceContext.hwctx
 */
typedef struct AVMediaCodecDeviceContext {
    /**
     * android/view/Surface handle, to be filled by the user.
     *
     * This is the default surface used by decoders on this device.
     */
    void *surface;

    /**
     * Pointer to ANativeWindow.
     *
     * It both surface and native_window is NULL, try to create it
     * automatically if create_window is true and OS support
     * createPersistentInputSurface.
     *
     * It can be used as output surface for decoder and input surface for
     * encoder.
     */
    void *native_window;

    /**
     * Enable createPersistentInputSurface automatically.
     *
     * Disabled by default.
     *
     * It can be enabled by setting this flag directly, or by setting
     * AVDictionary of av_hwdevice_ctx_create(), with "create_window" as key.
     * The second method is useful for ffmpeg cmdline, e.g., we can enable it
     * via:
     *   -init_hw_device mediacodec=mediacodec,create_window=1
     */
    int create_window;
} AVMediaCodecDeviceContext;

/**
 * Access to the pictures of MediaCodec frames.
 *
 * These frames are not pictures in memory. Their producer, usually a decoder,
 * holds each picture until it is rendered into an Android window, which can be
 * done once.
 *
 * Allocated as AVHWFramesContext.hwctx. The producer sets the callbacks before
 * av_hwframe_ctx_init(). They can be called from any thread, as long as the
 * caller holds a reference to the frames context. They are NULL if the producer
 * renders into the window of its device context.
 */
typedef struct AVMediaCodecFramesContext {
    /**
     * Choose the window that all frames are rendered into. This has to be done
     * once, before the first frame is rendered, and may take a moment.
     *
     * Call it again with NULL before the window is closed. The frames cannot be
     * rendered after that, and the producer drops them.
     *
     * @param native_window ANativeWindow, for example the input surface of an
     *                      encoder, or NULL. The producer keeps its own reference.
     * @return 0 on success, AVERROR(EBUSY) if there is a window already, or
     *         another negative error code
     */
    int (*attach)(AVHWFramesContext *ctx, void *native_window);

    /**
     * Render a frame into the window.
     *
     * @param timestamp timestamp for the consumer of the window, in nanoseconds
     * @return 0 on success, AVERROR(EEXIST) if the frame was rendered before, or
     *         another negative error code
     */
    int (*render)(AVHWFramesContext *ctx, const AVFrame *frame, int64_t timestamp);

    /**
     * The size of the buffers that are rendered, and where in them the picture
     * starts. They can be larger than the picture, usually with padding to the right
     * and below it. Anything that uses the window without a transformation can
     * ignore this, Android passes the crop along with each buffer. 0 if unknown.
     */
    int buffer_width;
    int buffer_height;
    int crop_left;
    int crop_top;

    /**
     * The size of the pictures as they are rendered, or 0 if it is the size of
     * the frames context.
     *
     * Otherwise whoever uses the window has to turn these pictures into what the
     * frames context describes, or refuse the frames. First scale them to the size
     * of the frames context, with width and height swapped if rotation is 90 or
     * 270, then apply hflip, then rotation.
     */
    int picture_width;
    int picture_height;

    /**
     * Flip the pictures horizontally, before the rotation.
     */
    int hflip;

    /**
     * Rotate the pictures clockwise, by 0, 90, 180 or 270 degrees.
     */
    int rotation;
} AVMediaCodecFramesContext;

#endif /* AVUTIL_HWCONTEXT_MEDIACODEC_H */
