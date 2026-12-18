/*
 * Android MediaCodec Surface functions
 *
 * Copyright (c) 2016 Matthieu Bouron <matthieu.bouron stupeflix.com>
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

#include <android/native_window.h>
#include <dlfcn.h>
#include <jni.h>
#include <stdint.h>

#include "libavutil/mem.h"
#include "ffjni.h"
#include "mediacodec_surface.h"

FFANativeWindow *ff_mediacodec_surface_ref(void *surface, void *native_window, void *log_ctx)
{
    FFANativeWindow *ret;

    ret = av_mallocz(sizeof(*ret));
    if (!ret)
        return NULL;

    if (surface) {
        JNIEnv *env = NULL;

        env = ff_jni_get_env(log_ctx);
        if (env)
            ret->surface = (*env)->NewGlobalRef(env, surface);
    }

    if (native_window) {
        ANativeWindow_acquire(native_window);
        ret->native_window = native_window;
    }

    if (!ret->surface && !ret->native_window) {
        av_log(log_ctx, AV_LOG_ERROR, "Both surface and native_window are NULL\n");
        av_freep(&ret);
    }

    return ret;
}

/* From media/NdkImage.h and android/hardware_buffer.h */
#define IMAGE_FORMAT_PRIVATE     0x22
#define USAGE_GPU_SAMPLED_IMAGE  (UINT64_C(1) << 8)
#define USAGE_VIDEO_ENCODE       (UINT64_C(1) << 16)

FFANativeWindow *ff_mediacodec_surface_create_placeholder(int width, int height, void *log_ctx)
{
    FFANativeWindow *ret = av_mallocz(sizeof(*ret));
    int32_t (*new_reader)(int32_t width, int32_t height, int32_t format,
                          uint64_t usage, int32_t max_images, void **reader);
    int32_t (*get_window)(void *reader, ANativeWindow **window);
    ANativeWindow *window = NULL;

    if (!ret)
        return NULL;

    ret->libmedia = dlopen("libmediandk.so", RTLD_NOW);
    if (!ret->libmedia)
        goto fail;
    new_reader = dlsym(ret->libmedia, "AImageReader_newWithUsage");
    get_window = dlsym(ret->libmedia, "AImageReader_getWindow");
    if (!new_reader || !get_window)
        goto fail;

    /* A decoder allocates its buffers for the usage of its current window, and
     * keeps them when it moves to another one. Without the flag for encoding,
     * an encoder would later get buffers with two different layouts, which it
     * answers with an error after some frames. */
    if (new_reader(width, height, IMAGE_FORMAT_PRIVATE,
                   USAGE_GPU_SAMPLED_IMAGE | USAGE_VIDEO_ENCODE, 2, &ret->image_reader) ||
        get_window(ret->image_reader, &window) || !window)
        goto fail;

    ANativeWindow_acquire(window);
    ret->native_window = window;

    return ret;

fail:
    av_log(log_ctx, AV_LOG_ERROR, "Cannot create a window for the decoder (needs Android 8)\n");
    ff_mediacodec_surface_unref(ret, log_ctx);
    return NULL;
}

static void release_native_window(FFANativeWindow *window)
{
    if (window->native_window)
        ANativeWindow_release(window->native_window);
    window->native_window = NULL;

    if (window->image_reader) {
        void (*delete_reader)(void *reader) = dlsym(window->libmedia, "AImageReader_delete");
        if (delete_reader)
            delete_reader(window->image_reader);
        window->image_reader = NULL;
    }
    if (window->libmedia)
        dlclose(window->libmedia);
    window->libmedia = NULL;
}

void ff_mediacodec_surface_release_native(void *native_window)
{
    ANativeWindow_release(native_window);
}

void ff_mediacodec_surface_replace(FFANativeWindow *window, void *native_window)
{
    ANativeWindow_acquire(native_window);
    release_native_window(window);
    window->native_window = native_window;
}

int ff_mediacodec_surface_unref(FFANativeWindow *window, void *log_ctx)
{
    if (!window)
        return 0;

    if (window->surface) {
        JNIEnv *env = NULL;

        env = ff_jni_get_env(log_ctx);
        if (env)
            (*env)->DeleteGlobalRef(env, window->surface);
    }

    release_native_window(window);

    av_free(window);

    return 0;
}
