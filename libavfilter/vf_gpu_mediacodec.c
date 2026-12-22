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
 * Crop, rotate, flip, scale and shaders for MediaCodec frames, with OpenGL ES
 *
 * MediaCodec frames are not pictures yet, their consumer (an encoder) asks for them to be
 * rendered into its window, one by one. This filter puts itself in between: the decoder
 * renders into an image reader, and from there the GPU draws into the window of the
 * encoder. All of that happens in the render() callback of the output's frames context, on
 * the thread of the consumer. The filter itself only passes on frames that refer to those
 * of the decoder. That is why the state belongs to the frames context: it can be needed
 * after the filter is gone.
 *
 * The pictures stay YUV on the way, if the GPU can draw into YUV windows. Without scaling
 * they are copied exactly. Scaling is done along the rows first and then along the columns,
 * with weights that are calculated here. Luma and chroma are scaled separately, like planes
 * in memory. What is stored in between has 16 bits. Shaders of the user get RGB.
 */

#include <dlfcn.h>
#include <math.h>
#include <stdatomic.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <media/NdkImageReader.h>

#include "libavutil/avassert.h"
#include "libavutil/avstring.h"
#include "libavutil/bprint.h"
#include "libavutil/csp.h"
#include "libavutil/eval.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_mediacodec.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"
#include "libavutil/thread.h"
#include "libavutil/time.h"

#include "avfilter.h"
#include "filters.h"
#include "scale_eval.h"
#include "textutils.h"
#include "video.h"

/* How long to wait for a picture of the decoder, in 1/10 seconds */
#define MAX_IMAGE_WAIT 100
/* Pictures that the GPU can work on while the next one arrives. If it always had to finish
 * one first, it would hardly be busy, and Android would leave it at its lowest clock. */
#define MAX_PENDING 2

enum Scaler {
    SCALER_BILINEAR,
    SCALER_LANCZOS,
    SCALER_SPLINE36,
};

enum Surface {
    SURFACE_AUTO,
    SURFACE_YUV,
    SURFACE_RGB,
};

#define EGL_FUNCTIONS(F)                                            \
    F(ClientWaitSyncKHR,          CLIENTWAITSYNCKHR)                \
    F(CreateContext,              CREATECONTEXT)                    \
    F(CreateImageKHR,             CREATEIMAGEKHR)                   \
    F(CreateSyncKHR,              CREATESYNCKHR)                    \
    F(CreateWindowSurface,        CREATEWINDOWSURFACE)              \
    F(DestroyContext,             DESTROYCONTEXT)                   \
    F(DestroyImageKHR,            DESTROYIMAGEKHR)                  \
    F(DestroySurface,             DESTROYSURFACE)                   \
    F(DestroySyncKHR,             DESTROYSYNCKHR)                   \
    F(GetConfigAttrib,            GETCONFIGATTRIB)                  \
    F(GetConfigs,                 GETCONFIGS)                       \
    F(GetCurrentContext,          GETCURRENTCONTEXT)                \
    F(GetCurrentDisplay,          GETCURRENTDISPLAY)                \
    F(GetCurrentSurface,          GETCURRENTSURFACE)                \
    F(GetDisplay,                 GETDISPLAY)                       \
    F(GetError,                   GETERROR)                         \
    F(GetNativeClientBufferANDROID, GETNATIVECLIENTBUFFERANDROID)   \
    F(Initialize,                 INITIALIZE)                       \
    F(MakeCurrent,                MAKECURRENT)                      \
    F(PresentationTimeANDROID,    PRESENTATIONTIMEANDROID)          \
    F(QueryString,                QUERYSTRING)                      \
    F(SwapBuffers,                SWAPBUFFERS)                      \
    F(WaitSyncKHR,                WAITSYNCKHR)

#define GL_FUNCTIONS(F)                                             \
    F(ActiveTexture,              ACTIVETEXTURE)                    \
    F(AttachShader,               ATTACHSHADER)                     \
    F(BindFramebuffer,            BINDFRAMEBUFFER)                  \
    F(BindTexture,                BINDTEXTURE)                      \
    F(CheckFramebufferStatus,     CHECKFRAMEBUFFERSTATUS)           \
    F(CompileShader,              COMPILESHADER)                    \
    F(CreateProgram,              CREATEPROGRAM)                    \
    F(CreateShader,               CREATESHADER)                     \
    F(DeleteProgram,              DELETEPROGRAM)                    \
    F(DeleteShader,               DELETESHADER)                     \
    F(DeleteTextures,             DELETETEXTURES)                   \
    F(Disable,                    DISABLE)                          \
    F(DrawArrays,                 DRAWARRAYS)                       \
    F(EGLImageTargetTexture2DOES, EGLIMAGETARGETTEXTURE2DOES)       \
    F(FramebufferTexture2D,       FRAMEBUFFERTEXTURE2D)             \
    F(GenFramebuffers,            GENFRAMEBUFFERS)                  \
    F(GenTextures,                GENTEXTURES)                      \
    F(GetError,                   GETERROR)                         \
    F(GetProgramInfoLog,          GETPROGRAMINFOLOG)                \
    F(GetProgramiv,               GETPROGRAMIV)                     \
    F(GetShaderInfoLog,           GETSHADERINFOLOG)                 \
    F(GetShaderiv,                GETSHADERIV)                      \
    F(GetString,                  GETSTRING)                        \
    F(GetUniformLocation,         GETUNIFORMLOCATION)               \
    F(LinkProgram,                LINKPROGRAM)                      \
    F(ShaderSource,               SHADERSOURCE)                     \
    F(TexImage2D,                 TEXIMAGE2D)                       \
    F(TexParameteri,              TEXPARAMETERI)                    \
    F(TexStorage2D,               TEXSTORAGE2D)                     \
    F(Uniform1f,                  UNIFORM1F)                        \
    F(Uniform1i,                  UNIFORM1I)                        \
    F(Uniform2f,                  UNIFORM2F)                        \
    F(Uniform3fv,                 UNIFORM3FV)                       \
    F(Uniform4i,                  UNIFORM4I)                        \
    F(UniformMatrix3fv,           UNIFORMMATRIX3FV)                 \
    F(UseProgram,                 USEPROGRAM)                       \
    F(Viewport,                   VIEWPORT)

/* Which way the columns and rows of a picture run in another one. From a position there to
 * one here: swap x and y, then count x and y from the other end. */
typedef struct Orientation {
    int swap, neg_x, neg_y;
} Orientation;

typedef struct Program {
    GLuint id;
    GLint area, time, frame, to_rgb, yuv_offset;
} Program;

/* How to scale one plane in one direction */
typedef struct Weights {
    int nb;             // pixels of the source for each of the output
    GLuint tex;         // 0 if all pixels have the same weights, which are in the shader then
    float *same;
    int first, step;    // to find the first pixel of the source in this case
} Weights;

/* Everything that draws. Belongs to the frames context of the output. */
typedef struct GPURenderer {
    const AVClass *class;

    /* The frames that are drawn, with a reference to the first frames context */
    AVBufferRef *source;
    int width, height;          // of the output
    int in_bits, out_bits;

    /* The part of the source to use, in fractions of its size */
    double x, y, w, h;
    Orientation orientation;    // from the output to the source
    int scaler, dither, full_range;
    int center_x, center_y;     // chroma is centered between two pixels of luma
    char *shader;
    float shader_param;

    /* What the programs and textures were made for */
    int src_width, src_height;
    enum AVColorSpace colorspace;
    int inner_width, inner_height;      // size of the output before it is rotated
    int first_row, nb_rows;
    int area[4];                        // first and last column and row that are used
    int scaled;

    void *libegl, *libmedia;
#define FUNCTION(name, upper) PFNEGL ## upper ## PROC name;
    struct { EGL_FUNCTIONS(FUNCTION) } egl;
#undef FUNCTION
#define FUNCTION(name, upper) PFNGL ## upper ## PROC name;
    struct { GL_FUNCTIONS(FUNCTION) } gl;
#undef FUNCTION
    struct {
        media_status_t (*newWithUsage)(int32_t width, int32_t height, int32_t format, uint64_t usage,
                                       int32_t max_images, AImageReader **reader);
        void           (*delete)(AImageReader *reader);
        media_status_t (*getWindow)(AImageReader *reader, ANativeWindow **window);
        media_status_t (*setImageListener)(AImageReader *reader, AImageReader_ImageListener *listener);
        media_status_t (*acquireNextImageAsync)(AImageReader *reader, AImage **image, int *fence);
    } reader;
    struct {
        void           (*deleteAsync)(AImage *image, int fence);
        media_status_t (*getHardwareBuffer)(const AImage *image, AHardwareBuffer **buffer);
        media_status_t (*getTimestamp)(const AImage *image, int64_t *timestamp);
        media_status_t (*getCropRect)(const AImage *image, AImageCropRect *rect);
    } image;

    EGLDisplay display;
    EGLConfig  config;
    EGLContext context;
    EGLSurface surface;
    int yuv_surface;
    int half_floats;                    // instead of 16-bit integers, if the GPU cannot use those

    /* What was current before we were */
    EGLDisplay old_display;
    EGLContext old_context;
    EGLSurface old_draw, old_read;

    /* In the order in which they run, the last one draws into the window */
    Program luma_rows, chroma_rows, chroma, picture, custom;
    GLuint fbo;
    GLuint luma_rows_tex, chroma_rows_tex, chroma_tex, picture_tex;
    Weights weights[2][2];              // for x and y, each for luma and chroma

    AImageReader *image_reader;
    ANativeWindow *reader_window;
    int attached;               ///< the source renders into reader_window
    AVMutex mutex;
    AVCond  cond;
    int nb_images;                      // that have arrived but were not acquired

    /* What the GPU may still read, the oldest first. The newest one stays until the next
     * arrives, so that it can be drawn again. */
    struct PendingImage {
        AImage *image;
        EGLImageKHR egl_image;
        GLuint tex;
        int crop_left, crop_top;
        EGLSyncKHR sync;
    } pending[MAX_PENDING];
    int nb_pending;
    uint64_t last_number;               // of the newest one, see SourceFrame

    int64_t first_timestamp, nb_frames;
} GPURenderer;

/* What the frames of the output refer to */
typedef struct SourceFrame {
    AVFrame *frame;
    uint64_t number;                    // to recognize a frame that is rendered twice
} SourceFrame;

typedef struct GPUMediaCodecContext {
    const AVClass *class;

    char *w_expr, *h_expr;
    char *crop_expr[4];
    int force_original_aspect_ratio;
    int force_divisible_by;
    int rotate, hflip, vflip;
    int scaler;
    char *shader;
    float shader_param;
    int bits, dither;
    int surface;

    uint64_t nb_frames;
} GPUMediaCodecContext;

static const AVClass renderer_class = {
    .class_name = "gpu_mediacodec",
    .item_name  = av_default_item_name,
    .version    = LIBAVUTIL_VERSION_INT,
};

/* ------------------------------------------------------------------------------------- */

static const char vertex_shader[] =
    "#version 300 es\n"
    "void main() {\n"       // one triangle that covers everything
    "    gl_Position = vec4(vec2(gl_VertexID & 1, gl_VertexID >> 1) * 4.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char glsl_source[] =
    "uniform highp __samplerExternal2DY2YEXT source;\n"
    "uniform ivec4 area;\n"         // first and last column and row
    "vec3 pixel_at(int x, int y) {\n"
    "    return texelFetch(source, clamp(ivec2(x, y), area.xy, area.zw), 0).xyz;\n"
    "}\n"
    "float source_luma(int x, int y)   { return pixel_at(x, y).x; }\n"
    "vec2  source_chroma(int x, int y) { return pixel_at(2 * x, 2 * y).yz; }\n";

/* The passes that scale. The columns of the source become those of the output first, while
 * all rows stay. scale() comes from add_scale_function(). */
static const char glsl_main_luma_rows[] =
    "out vec4 color;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    color = vec4(scale(p.x, p.y + FIRST_ROW), 0.0, 0.0, 1.0);\n"
    "}\n";

static const char glsl_main_chroma_rows[] =
    "out vec4 color;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    color = vec4(scale(p.x, p.y + FIRST_ROW / 2), 0.0, 1.0);\n"
    "}\n";

static const char glsl_chroma_rows[] =
    "uniform highp sampler2D chroma_rows;\n"
    "vec2 row_chroma(int y, int x) {\n"
    "    return texelFetch(chroma_rows, ivec2(x, clamp(y - FIRST_ROW / 2, 0, NB_CHROMA_ROWS - 1)), 0).xy;\n"
    "}\n";

static const char glsl_main_chroma[] =
    "out vec4 color;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    color = vec4(scale(p.y, p.x), 0.0, 1.0);\n"
    "}\n";

static const char glsl_luma_rows[] =
    "uniform highp sampler2D luma_rows;\n"
    "float row_luma(int y, int x) {\n"
    "    return texelFetch(luma_rows, ivec2(x, clamp(y - FIRST_ROW, 0, NB_ROWS - 1)), 0).x;\n"
    "}\n";

/* picture() returns a pixel of the output, given its position from the top left */
static const char glsl_orient[] =
    "ivec2 orient(ivec2 p, ivec2 size) {\n"
    "    if (SWAP)  p = p.yx;\n"
    "    if (NEG_X) p.x = size.x - 1 - p.x;\n"
    "    if (NEG_Y) p.y = size.y - 1 - p.y;\n"
    "    return p;\n"
    "}\n";

static const char glsl_picture_copied[] =
    "vec3 picture(ivec2 p) {\n"
    "    ivec2 l = orient(p, INNER) + area.xy, c = orient(p >> 1, INNER >> 1) + (area.xy >> 1);\n"
    "    return vec3(source_luma(l.x, l.y), source_chroma(c.x, c.y));\n"
    "}\n";

static const char glsl_picture_scaled[] =
    "uniform highp sampler2D chroma;\n"
    "vec3 picture(ivec2 p) {\n"
    "    ivec2 l = orient(p, INNER);\n"
    "    return vec3(scale(l.y, l.x), texelFetch(chroma, orient(p >> 1, INNER >> 1), 0).xy);\n"
    "}\n";

/* RGB needs chroma for every pixel */
static const char glsl_picture_for_rgb[] =
    "uniform highp sampler2D chroma;\n"
    "vec3 picture(ivec2 p) {\n"
    "    ivec2 l = orient(p, INNER);\n"
    "    return vec3(scale(l.y, l.x), texture(chroma, (vec2(l) * 0.5 + CHROMA_OFFSET) / vec2(INNER >> 1)).xy);\n"
    "}\n";

/* Colors are codes from here on, so 64 to 940 for the luma of 10-bit video */
static const char glsl_store_yuv[] =
    "layout(yuv) out vec4 color;\n"
    "float threshold(ivec2 p) {\n"  // an 8x8 Bayer matrix
    "    int x = p.x ^ p.y, y = p.y;\n"
    "    return DITHER ? (float((x & 1) << 5 | (y & 1) << 4 | (x & 2) << 2 | (y & 2) << 1 |\n"
    "                           (x & 4) >> 1 | (y & 4) >> 2) + 0.5) / 64.0 : 0.5;\n"
    "}\n"
    "void store(vec3 yuv, ivec2 p) {\n"
    "    yuv = floor(yuv + vec3(threshold(p), vec2(threshold(p >> 1))));\n"
    "    color = vec4(yuv / OUT_MAX, 1.0);\n"
    "}\n";

static const char glsl_store_rgb[] =
    "out vec4 color;\n"
    "uniform mat3 out_to_rgb;\n"
    "uniform vec3 out_offset;\n"
    "void store(vec3 yuv, ivec2 p) { color = vec4(out_to_rgb * (yuv - out_offset), 1.0); }\n";

static const char glsl_main_store[] =
    "void main() {\n"               // windows have their first row at the bottom
    "    ivec2 p = ivec2(int(gl_FragCoord.x), SIZE.y - 1 - int(gl_FragCoord.y));\n"
    "    store(picture(p) * IN_MAX * IN_TO_OUT, p);\n"
    "}\n";

static const char glsl_main_rgb[] =
    "out vec4 color;\n"
    "uniform mat3 to_rgb;\n"
    "uniform vec3 yuv_offset;\n"
    "void main() {\n"
    "    color = TO_TEXTURE(vec4(to_rgb * (picture(ivec2(gl_FragCoord.xy)) * IN_MAX - yuv_offset), 1.0));\n"
    "}\n";

static const char glsl_custom[] =
    "uniform highp sampler2D image;\n"
    "uniform vec2 size;\n"
    "uniform vec2 texel;\n"
    "uniform float time;\n"
    "uniform float frame;\n"
    "uniform float param;\n"
    "vec4 pixel(vec2 uv) { return FROM_TEXTURE(texture(image, uv)); }\n"
    "#line 1\n";

static const char glsl_main_custom[] =
    "\nuniform mat3 from_rgb;\n"
    "uniform vec3 store_offset;\n"
    "vec3 yuv_at(vec2 p) { return from_rgb * process(p / vec2(SIZE)).rgb + store_offset; }\n"
    "void main() {\n"      // four pixels share the chroma of the position where its sample is
    "    ivec2 p = ivec2(int(gl_FragCoord.x), SIZE.y - 1 - int(gl_FragCoord.y));\n"
    "    store(vec3(yuv_at(vec2(p) + 0.5).x, yuv_at(vec2(p & ~1) + CHROMA_POSITION).yz), p);\n"
    "}\n";

static const struct {
    const char *name, *code;
} builtin_shaders[] = {
    { "gray",
      "vec4 process(vec2 uv) {\n"
      "    return vec4(vec3(dot(pixel(uv).rgb, vec3(0.2126, 0.7152, 0.0722))), 1.0);\n"
      "}\n" },
    { "invert",
      "vec4 process(vec2 uv) {\n"
      "    return vec4(1.0 - pixel(uv).rgb, 1.0);\n"
      "}\n" },
    { "sharpen",
      "vec4 process(vec2 uv) {\n"
      "    vec4 c = pixel(uv);\n"
      "    vec4 n = pixel(uv + vec2(texel.x, 0.0)) + pixel(uv - vec2(texel.x, 0.0)) +\n"
      "             pixel(uv + vec2(0.0, texel.y)) + pixel(uv - vec2(0.0, texel.y));\n"
      "    return clamp(c + param * (4.0 * c - n), 0.0, 1.0);\n"
      "}\n" },
};

/* ------------------------------------------------------------------------------------- */

static int load_functions(GPURenderer *r)
{
    /* Other systems on top of Android, like Termux, have libraries with the same name */
    static const char *const names[] = { "/system/lib64/libEGL.so", "/system/lib/libEGL.so", "libEGL.so" };
    PFNEGLGETPROCADDRESSPROC get;
    const char *missing = NULL;

    for (int i = 0; i < FF_ARRAY_ELEMS(names) && !r->libegl; i++)
        r->libegl = dlopen(names[i], RTLD_NOW);
    r->libmedia = dlopen("libmediandk.so", RTLD_NOW);
    if (!r->libegl || !r->libmedia || !(get = (PFNEGLGETPROCADDRESSPROC)dlsym(r->libegl, "eglGetProcAddress"))) {
        av_log(r, AV_LOG_ERROR, "Cannot load the libraries for OpenGL ES\n");
        return AVERROR_EXTERNAL;
    }

#define LOAD(name, upper)                                                                   \
    if (!(r->egl.name = (PFNEGL ## upper ## PROC)get("egl" #name)))                         \
        missing = "egl" #name;
    EGL_FUNCTIONS(LOAD)
#undef LOAD
#define LOAD(name, upper)                                                                   \
    if (!(r->gl.name = (PFNGL ## upper ## PROC)get("gl" #name)))                            \
        missing = "gl" #name;
    GL_FUNCTIONS(LOAD)
#undef LOAD
#define LOAD(object, prefix, name)                                                          \
    if (!(r->object.name = dlsym(r->libmedia, prefix #name)))                               \
        missing = prefix #name;
    LOAD(reader, "AImageReader_", newWithUsage)
    LOAD(reader, "AImageReader_", delete)
    LOAD(reader, "AImageReader_", getWindow)
    LOAD(reader, "AImageReader_", setImageListener)
    LOAD(reader, "AImageReader_", acquireNextImageAsync)
    LOAD(image,  "AImage_",       deleteAsync)
    LOAD(image,  "AImage_",       getHardwareBuffer)
    LOAD(image,  "AImage_",       getTimestamp)
    LOAD(image,  "AImage_",       getCropRect)
#undef LOAD

    if (missing) {
        av_log(r, AV_LOG_ERROR, "%s() is missing, this needs Android 8\n", missing);
        return AVERROR(ENOSYS);
    }

    return 0;
}

/* Android shares the thread's context with everyone, so leave it as it was */
static int make_current(GPURenderer *r)
{
    r->old_display = r->egl.GetCurrentDisplay();
    r->old_context = r->egl.GetCurrentContext();
    r->old_draw    = r->egl.GetCurrentSurface(EGL_DRAW);
    r->old_read    = r->egl.GetCurrentSurface(EGL_READ);

    if (!r->egl.MakeCurrent(r->display, r->surface, r->surface, r->context)) {
        av_log(r, AV_LOG_ERROR, "Cannot use the OpenGL ES context, error 0x%x\n", r->egl.GetError());
        return AVERROR_EXTERNAL;
    }

    return 0;
}

static void restore_current(GPURenderer *r)
{
    if (r->old_context != EGL_NO_CONTEXT)
        r->egl.MakeCurrent(r->old_display, r->old_draw, r->old_read, r->old_context);
    else
        r->egl.MakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

/* Which windows an encoder takes is not documented. These are known to work. */
static int is_good_yuv_config(int format, int bits)
{
    return bits == 10 ? format == 0x36          // AHARDWAREBUFFER_FORMAT_YCbCr_P010
                     || format == 0x7fa30c0a    // the same on older devices of Qualcomm
                      : format == 0x114;        // Qualcomm's NV21 for video codecs
}

static int choose_config(GPURenderer *r, enum Surface surface)
{
    EGLConfig *configs;
    EGLint nb_configs = 0;

    if (!r->egl.GetConfigs(r->display, NULL, 0, &nb_configs) || nb_configs <= 0 ||
        !(configs = av_malloc_array(nb_configs, sizeof(*configs))))
        return AVERROR(ENOMEM);
    r->egl.GetConfigs(r->display, configs, nb_configs, &nb_configs);

    for (int yuv = surface != SURFACE_RGB; yuv >= (surface == SURFACE_YUV) && !r->config; yuv--) {
        for (int i = 0; i < nb_configs && !r->config; i++) {
#define GET(attribute) (r->egl.GetConfigAttrib(r->display, configs[i], attribute, &value) ? value : -1)
            EGLint value;

            if (!(GET(EGL_SURFACE_TYPE) & EGL_WINDOW_BIT) || !(GET(EGL_RENDERABLE_TYPE) & EGL_OPENGL_ES3_BIT_KHR) ||
                GET(EGL_SAMPLES) > 0 || GET(EGL_DEPTH_SIZE) > 0 || GET(EGL_STENCIL_SIZE) > 0)
                continue;
            if (yuv ? GET(EGL_COLOR_BUFFER_TYPE) == EGL_YUV_BUFFER_EXT &&
                      GET(EGL_YUV_PLANE_BPP_EXT) == (r->out_bits == 10 ? EGL_YUV_PLANE_BPP_10_EXT : EGL_YUV_PLANE_BPP_8_EXT) &&
                      is_good_yuv_config(GET(EGL_NATIVE_VISUAL_ID), r->out_bits)
                    : GET(EGL_COLOR_BUFFER_TYPE) == EGL_RGB_BUFFER && GET(EGL_RECORDABLE_ANDROID) == EGL_TRUE &&
                      GET(EGL_RED_SIZE) == r->out_bits && GET(EGL_ALPHA_SIZE) == (r->out_bits == 10 ? 2 : 8)) {
                r->config      = configs[i];
                r->yuv_surface = yuv;
            }
#undef GET
        }
    }
    av_free(configs);

    if (!r->config) {
        av_log(r, AV_LOG_ERROR, "The GPU cannot draw %d-bit video for an encoder\n", r->out_bits);
        return AVERROR(ENOSYS);
    }

    return 0;
}

static int create_context(GPURenderer *r, enum Surface surface, int log_level)
{
    static const EGLint attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    static const char *const needed_egl[] = {
        "EGL_KHR_surfaceless_context", "EGL_ANDROID_native_fence_sync", "EGL_ANDROID_presentation_time",
    };
    static const char *const needed_gl[] = {
        "GL_OES_EGL_image_external_essl3", "GL_EXT_YUV_target",
    };
    const char *extensions;
    int ret;

    r->display = r->egl.GetDisplay(EGL_DEFAULT_DISPLAY);
    /* Never terminated, it is the same display for everyone in the process */
    if (r->display == EGL_NO_DISPLAY || !r->egl.Initialize(r->display, NULL, NULL)) {
        av_log(r, AV_LOG_ERROR, "Cannot initialize EGL, error 0x%x\n", r->egl.GetError());
        return AVERROR_EXTERNAL;
    }

    extensions = r->egl.QueryString(r->display, EGL_EXTENSIONS);
    for (int i = 0; i < FF_ARRAY_ELEMS(needed_egl); i++)
        if (!extensions || !strstr(extensions, needed_egl[i])) {
            av_log(r, AV_LOG_ERROR, "The GPU driver has no %s\n", needed_egl[i]);
            return AVERROR(ENOSYS);
        }

    ret = choose_config(r, surface);
    if (ret < 0)
        return ret;

    r->context = r->egl.CreateContext(r->display, r->config, EGL_NO_CONTEXT, attributes);
    if (r->context == EGL_NO_CONTEXT) {
        av_log(r, AV_LOG_ERROR, "Cannot create an OpenGL ES 3 context, error 0x%x\n", r->egl.GetError());
        return AVERROR_EXTERNAL;
    }

    ret = make_current(r);
    if (ret < 0)
        return ret;
    extensions = (const char *)r->gl.GetString(GL_EXTENSIONS);
    for (int i = 0; i < FF_ARRAY_ELEMS(needed_gl) && ret >= 0; i++)
        if (!extensions || !strstr(extensions, needed_gl[i])) {
            av_log(r, AV_LOG_ERROR, "The GPU driver has no %s\n", needed_gl[i]);
            ret = AVERROR(ENOSYS);
        }

    if (ret >= 0) {
        r->half_floats = !strstr(extensions, "GL_EXT_texture_norm16");
        r->gl.Disable(GL_DITHER);
        r->gl.GenFramebuffers(1, &r->fbo);
        av_log(r, log_level, "Rendering on %s, %d bits in, %d-bit %s out\n",
               r->gl.GetString(GL_RENDERER), r->in_bits, r->out_bits, r->yuv_surface ? "YUV" : "RGB");
    }
    restore_current(r);

    return ret;
}

/* ------------------------------------------------------------------------------------- */

static double kernel(int scaler, double x)
{
    x = fabs(x);
    switch (scaler) {
    case SCALER_LANCZOS:
        return x < 1e-9 ? 1.0 : x < 3.0 ? 3.0 * sin(M_PI * x) * sin(M_PI * x / 3.0) / (M_PI * M_PI * x * x) : 0.0;
    case SCALER_SPLINE36:
        if (x < 1.0)
            return ((13.0 / 11.0 * x - 453.0 / 209.0) * x - 3.0 / 209.0) * x + 1.0;
        if (x < 2.0)
            return ((-6.0 / 11.0 * (x - 1.0) + 270.0 / 209.0) * (x - 1.0) - 156.0 / 209.0) * (x - 1.0);
        if (x < 3.0)
            return ((1.0 / 11.0 * (x - 2.0) - 45.0 / 209.0) * (x - 2.0) + 26.0 / 209.0) * (x - 2.0);
        return 0.0;
    default:
        return FFMAX(1.0 - x, 0.0);
    }
}

/**
 * Calculate the weights for one direction and plane.
 *
 * @param start where output pixel 0 is in the plane of the source
 * @param step  distance between two output pixels there
 */
static int make_weights(GPURenderer *r, Weights *w, int size, double start, double step)
{
    const double stretch = FFMAX(step, 1.0);    // wider when scaling down, against aliasing
    const double radius  = (r->scaler == SCALER_BILINEAR ? 1.0 : 3.0) * stretch;
    const int nb         = FFALIGN((int)ceil(2.0 * radius - 1e-6), 4);
    const int stride     = 4 + nb;
    int is_same = fabs(step - rint(step)) < 1e-9;
    float *table;

    /* A texture where every row has the first pixel to use, and then the weights of this one
     * and the following in steps of 4 */
    table = av_calloc(size, stride * sizeof(*table));
    if (!table)
        return AVERROR(ENOMEM);

    for (int i = 0; i < size; i++) {
        const double center = start + i * step;
        const int first     = (int)ceil(center - radius + 1e-6);
        float *row = table + (size_t)i * stride;
        double sum = 0.0;

        row[0] = first;
        for (int n = 0; n < nb; n++)
            sum += kernel(r->scaler, (first + n - center) / stretch);
        for (int n = 0; n < nb; n++)
            row[4 + n] = kernel(r->scaler, (first + n - center) / stretch) / sum;
    }

    if (is_same) {
        int begin = 0, end = nb;

        while (begin < end - 1 && fabs(table[4 + begin]) < 1e-7)
            begin++;
        while (end > begin + 1 && fabs(table[4 + end - 1]) < 1e-7)
            end--;
        w->nb    = end - begin;
        w->first = table[0] + begin;
        w->step  = lrint(step);
        w->same  = av_memdup(table + 4 + begin, w->nb * sizeof(*w->same));
        av_free(table);
        return w->same ? 0 : AVERROR(ENOMEM);
    }

    w->nb = nb;
    r->gl.GenTextures(1, &w->tex);
    r->gl.BindTexture(GL_TEXTURE_2D, w->tex);
    if (r->half_floats) {                   // these are too coarse for weights
        r->gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, stride / 4, size, 0, GL_RGBA, GL_FLOAT, table);
    } else {                                // but integers are precise enough, and faster
        int16_t *integers = (int16_t *)table;
        for (int i = 0; i < size * stride; i++)
            integers[i] = av_clip_int16(lrintf(table[i] * (i % stride ? 32767.0f : 1.0f)));
        r->gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16_SNORM_EXT, stride / 4, size, 0, GL_RGBA, GL_SHORT, integers);
    }
    r->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    r->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    av_free(table);

    return 0;
}

/* The weights for luma and chroma in one direction */
static int make_axis(GPURenderer *r, int dir, int size, double start, double length, int center)
{
    const double step = length / size;
    const int turned  = r->orientation.swap || r->orientation.neg_x || r->orientation.neg_y;
    int ret;

    ret = make_weights(r, &r->weights[dir][0], size, start + 0.5 * step - 0.5, step);
    if (ret < 0)
        return ret;

    /* The first of two pixels has the same position as the chroma, or chroma is in the middle.
     * Turned planes are only copied, like in memory, unless they become RGB. */
    if (center || turned && !r->shader)
        return make_weights(r, &r->weights[dir][1], size / 2, start / 2.0 + 0.5 * step - 0.5, step);
    return make_weights(r, &r->weights[dir][1], size / 2, (start + 0.5 * step - 0.5) / 2.0, step);
}

/* A function that returns pixel i of the output from row or column j of the source */
static void add_scale_function(const GPURenderer *r, AVBPrint *code, const Weights *w,
                               const char *type, const char *pixel)
{
    if (w->tex) {
        av_bprintf(code, "uniform highp sampler2D weights;\n"
                   "%s scale(int i, int j) {\n"
                   "    int n = int(round(texelFetch(weights, ivec2(0, i), 0).x * %d.0));\n"
                   "    %s sum = %s(0.0);\n"
                   "    for (int k = 1; k <= %d; k++, n += 4) {\n"
                   "        vec4 w = texelFetch(weights, ivec2(k, i), 0);\n"
                   "        sum += w.x * %s(n, j) + w.y * %s(n + 1, j) + w.z * %s(n + 2, j) + w.w * %s(n + 3, j);\n"
                   "    }\n"
                   "    return sum;\n"
                   "}\n", type, r->half_floats ? 1 : 32767, type, type, w->nb / 4, pixel, pixel, pixel, pixel);
        return;
    }

    av_bprintf(code, "%s scale(int i, int j) {\n    int n = i * %d + %d;\n    return ", type, w->step, w->first);
    for (int k = 0; k < w->nb; k++)
        av_bprintf(code, "%s%.9e * %s(n + %d, j)", k ? " +\n           " : "", w->same[k], pixel, k);
    av_bprintf(code, ";\n}\n");
}

static int make_texture(GPURenderer *r, GLuint *tex, int components, int width, int height)
{
    static const GLenum formats[2][3] = { { GL_R16_EXT, GL_RG16_EXT, GL_RGBA16_EXT }, { GL_R16F, GL_RG16F, GL_RGBA16F } };
    int ret = 0;

    r->gl.GenTextures(1, tex);
    r->gl.BindTexture(GL_TEXTURE_2D, *tex);
    r->gl.TexStorage2D(GL_TEXTURE_2D, 1, formats[r->half_floats][components / 2], width, height);
    r->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    r->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    r->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    r->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    r->gl.BindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    r->gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
    if (r->gl.GetError() || r->gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        av_log(r, AV_LOG_ERROR, "The GPU cannot draw into a texture of %dx%d with 16 bits\n", width, height);
        ret = AVERROR(ENOSYS);
    }
    r->gl.BindFramebuffer(GL_FRAMEBUFFER, 0);

    return ret;
}

/* The parts are source code, NULL stands for the function that scales */
static int make_program(GPURenderer *r, Program *program, const char *const *parts, int nb_parts,
                        const Weights *weights, const char *type, const char *pixel)
{
    const int is_custom = program == &r->custom;
    AVBPrint code;
    char log[2048] = "";
    GLint ok = 0;
    int ret = 0;

    av_bprint_init(&code, 0, AV_BPRINT_SIZE_UNLIMITED);
    av_bprintf(&code, "#version 300 es\n"
               "#extension GL_OES_EGL_image_external_essl3 : require\n"
               "#extension GL_EXT_YUV_target : require\n"
               "precision highp float;\n"
               "precision highp int;\n"
               "#define SIZE ivec2(%d, %d)\n"
               "#define INNER ivec2(%d, %d)\n"
               "#define FIRST_ROW %d\n"
               "#define NB_ROWS %d\n"
               "#define NB_CHROMA_ROWS %d\n",
               r->width, r->height, r->inner_width, r->inner_height, r->first_row, r->nb_rows, (r->nb_rows + 1) / 2);
    av_bprintf(&code, "#define SWAP %s\n#define NEG_X %s\n#define NEG_Y %s\n#define DITHER %s\n",
               r->orientation.swap  ? "true" : "false", r->orientation.neg_x ? "true" : "false",
               r->orientation.neg_y ? "true" : "false",
               r->dither && r->in_bits > r->out_bits ? "true" : "false");
    av_bprintf(&code, "#define IN_MAX %d.0\n"
               "#define OUT_MAX %d.0\n"
               "#define IN_TO_OUT %.10f\n",
               (1 << r->in_bits) - 1, (1 << r->out_bits) - 1,
               r->full_range ? (double)((1 << r->out_bits) - 1) / ((1 << r->in_bits) - 1)
                             : ldexp(1.0, r->out_bits - r->in_bits));
    /* Integers are between 0 and 1, but colors can be outside of that */
    av_bprintf(&code, "#define TO_TEXTURE(x) %s\n#define FROM_TEXTURE(x) %s\n"
               "#define CHROMA_POSITION vec2(%s, %s)\n"
               "#define CHROMA_OFFSET vec2(%s, %s)\n",
               r->half_floats ? "(x)" : "((x) * 0.25 + 0.25)", r->half_floats ? "(x)" : "((x) * 4.0 - 1.0)",
               r->center_x ? "1.0" : "0.5", r->center_y ? "1.0" : "0.5",
               r->center_x ? "0.25" : "0.5", r->center_y ? "0.25" : "0.5");
    for (int i = 0; i < nb_parts; i++) {
        if (parts[i])
            av_bprint_append_data(&code, parts[i], strlen(parts[i]));
        else
            add_scale_function(r, &code, weights, type, pixel);
    }
    if (!av_bprint_is_complete(&code)) {
        av_bprint_finalize(&code, NULL);
        return AVERROR(ENOMEM);
    }

    program->id = r->gl.CreateProgram();
    for (int i = 0; i < 2; i++) {
        const char *source = i ? code.str : vertex_shader;
        GLuint shader = r->gl.CreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);

        r->gl.ShaderSource(shader, 1, &source, NULL);
        r->gl.CompileShader(shader);
        r->gl.GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok)
            r->gl.GetShaderInfoLog(shader, sizeof(log), NULL, log);
        r->gl.AttachShader(program->id, shader);
        r->gl.DeleteShader(shader);
        if (!ok)
            break;
    }
    if (ok) {
        r->gl.LinkProgram(program->id);
        r->gl.GetProgramiv(program->id, GL_LINK_STATUS, &ok);
        if (!ok)
            r->gl.GetProgramInfoLog(program->id, sizeof(log), NULL, log);
    }
    if (!ok) {
        av_log(r, AV_LOG_ERROR, "%s:\n%s\n", is_custom ? "Error in the shader" : "Cannot compile a shader", log);
        ret = is_custom ? AVERROR(EINVAL) : AVERROR_EXTERNAL;
    } else {
        r->gl.UseProgram(program->id);          // the texture units, 0 is what the others do not say
        r->gl.Uniform1i(r->gl.GetUniformLocation(program->id, "weights"), 1);
        r->gl.Uniform1i(r->gl.GetUniformLocation(program->id, "chroma"), 2);
        program->area       = r->gl.GetUniformLocation(program->id, "area");
        program->time       = r->gl.GetUniformLocation(program->id, "time");
        program->frame      = r->gl.GetUniformLocation(program->id, "frame");
        program->to_rgb     = r->gl.GetUniformLocation(program->id, "to_rgb");
        program->yuv_offset = r->gl.GetUniformLocation(program->id, "yuv_offset");
        r->gl.Uniform2f(r->gl.GetUniformLocation(program->id, "size"), r->width, r->height);
        r->gl.Uniform2f(r->gl.GetUniformLocation(program->id, "texel"), 1.0 / r->width, 1.0 / r->height);
        r->gl.Uniform1f(r->gl.GetUniformLocation(program->id, "param"), r->shader_param);
    }
    av_bprint_finalize(&code, NULL);

    return ret;
}

/* The matrix from the codes of YUV to RGB between 0 and 1 or back, and the offset of YUV */
static void color_matrix(const GPURenderer *r, int bits, float to_rgb[9], float from_rgb[9], float offset[3])
{
    const AVLumaCoefficients *luma = av_csp_luma_coeffs_from_avcsp(r->colorspace);
    const double one     = 1 << (bits - 8), max = (1 << bits) - 1;
    const double range_y = r->full_range ? max : 219.0 * one, range_c = r->full_range ? max : 224.0 * one;
    double kr, kg, kb;

    if (!luma)
        luma = av_csp_luma_coeffs_from_avcsp(AVCOL_SPC_BT709);
    kr = av_q2d(luma->cr);
    kg = av_q2d(luma->cg);
    kb = av_q2d(luma->cb);

    offset[0] = r->full_range ? 0.0 : 16.0 * one;
    offset[1] = offset[2] = 128.0 * one;

    /* Columns first: Y, Cb, Cr */
    to_rgb[0] = to_rgb[1] = to_rgb[2] = 1.0 / range_y;
    to_rgb[3] = 0.0;
    to_rgb[4] = -2.0 * (1.0 - kb) * kb / kg / range_c;
    to_rgb[5] = 2.0 * (1.0 - kb) / range_c;
    to_rgb[6] = 2.0 * (1.0 - kr) / range_c;
    to_rgb[7] = -2.0 * (1.0 - kr) * kr / kg / range_c;
    to_rgb[8] = 0.0;

    /* Columns first: R, G, B */
    from_rgb[0] = kr * range_y;
    from_rgb[1] = -kr / (2.0 * (1.0 - kb)) * range_c;
    from_rgb[2] = 0.5 * range_c;
    from_rgb[3] = kg * range_y;
    from_rgb[4] = -kg / (2.0 * (1.0 - kb)) * range_c;
    from_rgb[5] = -kg / (2.0 * (1.0 - kr)) * range_c;
    from_rgb[6] = kb * range_y;
    from_rgb[7] = 0.5 * range_c;
    from_rgb[8] = -kb / (2.0 * (1.0 - kr)) * range_c;
}

static void set_colors(GPURenderer *r, Program *program)
{
    float to_rgb[9], from_rgb[9], offset[3];

    r->gl.UseProgram(program->id);
    color_matrix(r, r->in_bits, to_rgb, from_rgb, offset);
    r->gl.UniformMatrix3fv(program->to_rgb, 1, GL_FALSE, to_rgb);
    r->gl.Uniform3fv(program->yuv_offset, 1, offset);
    color_matrix(r, r->out_bits, to_rgb, from_rgb, offset);
    r->gl.UniformMatrix3fv(r->gl.GetUniformLocation(program->id, "out_to_rgb"), 1, GL_FALSE, to_rgb);
    r->gl.Uniform3fv(r->gl.GetUniformLocation(program->id, "out_offset"), 1, offset);
    r->gl.UniformMatrix3fv(r->gl.GetUniformLocation(program->id, "from_rgb"), 1, GL_FALSE, from_rgb);
    r->gl.Uniform3fv(r->gl.GetUniformLocation(program->id, "store_offset"), 1, offset);
}

static double round_if_close(double x)
{
    return fabs(x - rint(x)) < 1e-4 ? rint(x) : x;
}

static void free_drawing(GPURenderer *r)
{
    Program *const programs[] = { &r->luma_rows, &r->chroma_rows, &r->chroma, &r->picture, &r->custom };
    GLuint *const textures[]  = { &r->luma_rows_tex, &r->chroma_rows_tex, &r->chroma_tex, &r->picture_tex };

    for (int i = 0; i < FF_ARRAY_ELEMS(programs); i++) {
        r->gl.DeleteProgram(programs[i]->id);
        programs[i]->id = 0;
    }
    for (int i = 0; i < FF_ARRAY_ELEMS(textures); i++) {
        r->gl.DeleteTextures(1, textures[i]);
        *textures[i] = 0;
    }
    for (int i = 0; i < 4; i++) {
        Weights *w = &r->weights[i / 2][i % 2];
        r->gl.DeleteTextures(1, &w->tex);
        w->tex = 0;
        av_freep(&w->same);
    }
}

/* Get everything ready for sources of this size. The context has to be current. */
static int set_source(GPURenderer *r, int width, int height, enum AVColorSpace colorspace)
{
    const char *store = r->yuv_surface ? glsl_store_yuv : glsl_store_rgb;
    double x, y, w, h;
    int ret;

    if (r->src_width != width || r->src_height != height) {
        if (r->src_width)
            av_log(r, AV_LOG_VERBOSE, "The size of the video changes from %dx%d to %dx%d\n",
                   r->src_width, r->src_height, width, height);
        r->src_width = 0;
        free_drawing(r);

        x = round_if_close(r->x * width);
        y = round_if_close(r->y * height);
        w = round_if_close(r->w * width);
        h = round_if_close(r->h * height);
        r->inner_width  = r->orientation.swap ? r->height : r->width;
        r->inner_height = r->orientation.swap ? r->width  : r->height;
        r->scaled  = r->shader || w != r->inner_width || h != r->inner_height || fmod(x, 2.0) || fmod(y, 2.0);
        r->area[0] = x;
        r->area[1] = y;
        r->area[2] = FFMIN((int)ceil(x + w), width)  - 1;
        r->area[3] = FFMIN((int)ceil(y + h), height) - 1;
        r->first_row = r->area[1] & ~1;         // even, so that chroma rows can be found
        r->nb_rows   = r->area[3] + 1 - r->first_row;

#define MAKE_PROGRAM(program, w, type, pixel, ...) do {                                             \
            const char *const parts[] = { __VA_ARGS__ };                                            \
            ret = make_program(r, program, parts, FF_ARRAY_ELEMS(parts), w, type, pixel);           \
            if (ret < 0)                                                                            \
                return ret;                                                                         \
        } while (0)

        if (r->scaled) {
            if ((ret = make_axis(r, 0, r->inner_width,  x, w, r->center_x)) < 0 ||
                (ret = make_axis(r, 1, r->inner_height, y, h, r->center_y)) < 0 ||
                (ret = make_texture(r, &r->luma_rows_tex, 1, r->inner_width, r->nb_rows)) < 0 ||
                (ret = make_texture(r, &r->chroma_rows_tex, 2, r->inner_width / 2, (r->nb_rows + 1) / 2)) < 0 ||
                (ret = make_texture(r, &r->chroma_tex, 2, r->inner_width / 2, r->inner_height / 2)) < 0)
                return ret;
            MAKE_PROGRAM(&r->luma_rows,   &r->weights[0][0], "float", "source_luma",   glsl_source, NULL, glsl_main_luma_rows);
            MAKE_PROGRAM(&r->chroma_rows, &r->weights[0][1], "vec2",  "source_chroma", glsl_source, NULL, glsl_main_chroma_rows);
            MAKE_PROGRAM(&r->chroma,      &r->weights[1][1], "vec2",  "row_chroma",    glsl_chroma_rows, NULL, glsl_main_chroma);
        }
        if (r->shader) {
            ret = make_texture(r, &r->picture_tex, 4, r->width, r->height);
            if (ret < 0)
                return ret;
            MAKE_PROGRAM(&r->picture, &r->weights[1][0], "float", "row_luma",
                         glsl_luma_rows, NULL, glsl_orient, glsl_picture_for_rgb, glsl_main_rgb);
            MAKE_PROGRAM(&r->custom, NULL, NULL, NULL, store, glsl_custom, r->shader, glsl_main_custom);
        } else if (r->scaled) {
            MAKE_PROGRAM(&r->picture, &r->weights[1][0], "float", "row_luma",
                         store, glsl_luma_rows, NULL, glsl_orient, glsl_picture_scaled, glsl_main_store);
        } else {
            MAKE_PROGRAM(&r->picture, NULL, NULL, NULL, store, glsl_source, glsl_orient, glsl_picture_copied, glsl_main_store);
        }
#undef MAKE_PROGRAM
        r->src_width  = width;
        r->src_height = height;
        r->colorspace = AVCOL_SPC_NB;           // set the colors, too
        av_log(r, AV_LOG_DEBUG, "Using %gx%g at %g,%g of %dx%d, %s, weights %d %d %d %d\n", w, h, x, y,
               width, height, r->scaled ? "scaled" : "copied", r->weights[0][0].nb, r->weights[0][1].nb,
               r->weights[1][0].nb, r->weights[1][1].nb);
    }

    if (r->colorspace != colorspace) {
        r->colorspace = colorspace;
        set_colors(r, &r->picture);
        if (r->shader)
            set_colors(r, &r->custom);
    }

    return 0;
}

/* ------------------------------------------------------------------------------------- */

static void on_image(void *opaque, AImageReader *reader)
{
    GPURenderer *r = opaque;

    ff_mutex_lock(&r->mutex);
    r->nb_images++;
    ff_cond_signal(&r->cond);
    ff_mutex_unlock(&r->mutex);
}

/* A reader drops pictures that nobody collects, so there must never be more than one on the
 * way. That is the case if every picture is collected before the next one is rendered. */
static int collect_image(GPURenderer *r, int64_t timestamp, AImage **image, int *fence)
{
    int64_t got = timestamp;
    int timeouts = 0;

    do {
        ff_mutex_lock(&r->mutex);
        while (!r->nb_images && timeouts < MAX_IMAGE_WAIT) {
            const int64_t end = av_gettime() + 100000;
            const struct timespec ts = { .tv_sec = end / 1000000, .tv_nsec = end % 1000000 * 1000 };
            if (ff_cond_timedwait(&r->cond, &r->mutex, &ts))
                timeouts++;
        }
        if (!r->nb_images) {
            ff_mutex_unlock(&r->mutex);
            av_log(r, AV_LOG_ERROR, "The picture at %"PRId64" us did not arrive\n", timestamp / 1000);
            return AVERROR_EXTERNAL;
        }
        r->nb_images--;
        ff_mutex_unlock(&r->mutex);

        *fence = -1;
        if (r->reader.acquireNextImageAsync(r->image_reader, image, fence) != AMEDIA_OK) {
            av_log(r, AV_LOG_ERROR, "Cannot get the picture at %"PRId64" us\n", timestamp / 1000);
            return AVERROR_EXTERNAL;
        }
        r->image.getTimestamp(*image, &got);
        if (got != timestamp) {
            av_log(r, AV_LOG_WARNING, "Got the picture at %"PRId64" us instead of %"PRId64"\n", got / 1000, timestamp / 1000);
            r->image.deleteAsync(*image, *fence);
        }
    } while (got != timestamp);

    return 0;
}

/* Give the oldest picture back to the decoder, as soon as the GPU has read it. Its texture has
 * to stay until then as well. Changing or deleting it earlier works, but the driver would wait
 * until the GPU has finished everything. */
static void release_oldest(GPURenderer *r)
{
    if (r->pending[0].sync != EGL_NO_SYNC_KHR) {
        r->egl.ClientWaitSyncKHR(r->display, r->pending[0].sync, 0, 1000000000);
        r->egl.DestroySyncKHR(r->display, r->pending[0].sync);
    }
    r->gl.DeleteTextures(1, &r->pending[0].tex);
    r->egl.DestroyImageKHR(r->display, r->pending[0].egl_image);
    r->image.deleteAsync(r->pending[0].image, -1);
    r->nb_pending--;
    memmove(r->pending, r->pending + 1, r->nb_pending * sizeof(*r->pending));
}

static void draw(GPURenderer *r, const Program *program, GLuint target, int width, int height)
{
    r->gl.BindFramebuffer(GL_FRAMEBUFFER, target ? r->fbo : 0);
    if (target)
        r->gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    r->gl.Viewport(0, 0, width, height);
    r->gl.UseProgram(program->id);
    r->gl.DrawArrays(GL_TRIANGLES, 0, 3);
}

static void bind_texture(GPURenderer *r, int unit, GLenum type, GLuint tex)
{
    r->gl.ActiveTexture(GL_TEXTURE0 + unit);
    r->gl.BindTexture(type, tex);
}

static void use_source(GPURenderer *r, const Program *program, int crop_left, int crop_top)
{
    r->gl.UseProgram(program->id);
    r->gl.Uniform4i(program->area, r->area[0] + crop_left, r->area[1] + crop_top,
                    r->area[2] + crop_left, r->area[3] + crop_top);
}

/* Draw the source texture, which has the picture at crop_left and crop_top */
static void draw_picture(GPURenderer *r, int crop_left, int crop_top)
{
    if (r->scaled) {
        use_source(r, &r->luma_rows, crop_left, crop_top);
        bind_texture(r, 1, GL_TEXTURE_2D, r->weights[0][0].tex);
        draw(r, &r->luma_rows, r->luma_rows_tex, r->inner_width, r->nb_rows);

        use_source(r, &r->chroma_rows, crop_left, crop_top);
        bind_texture(r, 1, GL_TEXTURE_2D, r->weights[0][1].tex);
        draw(r, &r->chroma_rows, r->chroma_rows_tex, r->inner_width / 2, (r->nb_rows + 1) / 2);

        bind_texture(r, 0, GL_TEXTURE_2D, r->chroma_rows_tex);
        bind_texture(r, 1, GL_TEXTURE_2D, r->weights[1][1].tex);
        draw(r, &r->chroma, r->chroma_tex, r->inner_width / 2, r->inner_height / 2);

        bind_texture(r, 0, GL_TEXTURE_2D, r->luma_rows_tex);
        bind_texture(r, 1, GL_TEXTURE_2D, r->weights[1][0].tex);
        bind_texture(r, 2, GL_TEXTURE_2D, r->chroma_tex);
    } else {
        use_source(r, &r->picture, crop_left, crop_top);
    }
    draw(r, &r->picture, r->shader ? r->picture_tex : 0, r->width, r->height);
    if (r->shader) {
        bind_texture(r, 0, GL_TEXTURE_2D, r->picture_tex);
        draw(r, &r->custom, 0, r->width, r->height);
    }
}

/* Draw the picture that arrived last into the window of the consumer */
static int draw_newest(GPURenderer *r, int64_t timestamp)
{
    struct PendingImage *newest = &r->pending[r->nb_pending - 1];
    EGLint error;

    bind_texture(r, 0, GL_TEXTURE_EXTERNAL_OES, newest->tex);
    if (r->shader) {
        if (!r->nb_frames)
            r->first_timestamp = timestamp;
        r->gl.UseProgram(r->custom.id);
        r->gl.Uniform1f(r->custom.time, (timestamp - r->first_timestamp) / 1e9);
        r->gl.Uniform1f(r->custom.frame, r->nb_frames);
    }
    draw_picture(r, newest->crop_left, newest->crop_top);
    error = r->gl.GetError();

    if (newest->sync != EGL_NO_SYNC_KHR)
        r->egl.DestroySyncKHR(r->display, newest->sync);
    newest->sync = r->egl.CreateSyncKHR(r->display, EGL_SYNC_FENCE_KHR, NULL);
    if (error) {
        av_log(r, AV_LOG_ERROR, "Drawing failed, OpenGL ES error 0x%x\n", error);
        return AVERROR_EXTERNAL;
    }

    r->egl.PresentationTimeANDROID(r->display, r->surface, timestamp);
    if (!r->egl.SwapBuffers(r->display, r->surface)) {
        av_log(r, AV_LOG_ERROR, "Cannot pass the picture on, EGL error 0x%x\n", r->egl.GetError());
        return AVERROR_EXTERNAL;
    }
    r->nb_frames++;

    return 0;
}

static int renderer_render(AVHWFramesContext *frames, const AVFrame *frame, int64_t timestamp)
{
    static const EGLint image_attributes[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    GPURenderer *r = frames->user_opaque;
    const SourceFrame *source = (const SourceFrame *)frame->data[0];
    const AVFrame *src = source->frame;
    AVHWFramesContext *src_frames = (AVHWFramesContext *)src->hw_frames_ctx->data;
    const AVMediaCodecFramesContext *src_hwctx = src_frames->hwctx;
    AHardwareBuffer *buffer = NULL;
    AImageCropRect crop = { 0 };
    AImage *image = NULL;
    EGLImageKHR egl_image;
    GLuint tex;
    int fence = -1, ret;

    if (!r->image_reader)
        return AVERROR(EINVAL);

    /* The decoder renders each picture once, but we still have the last one */
    if (r->nb_pending && source->number == r->last_number) {
        ret = make_current(r);
        if (ret < 0)
            return ret;
        ret = draw_newest(r, timestamp);
        restore_current(r);
        return ret;
    }

    ret = src_hwctx->render(src_frames, src, timestamp);
    if (ret < 0)
        return ret;
    ret = collect_image(r, timestamp, &image, &fence);
    if (ret < 0)
        return ret;
    if (r->image.getHardwareBuffer(image, &buffer) != AMEDIA_OK || !buffer) {
        av_log(r, AV_LOG_ERROR, "The picture has no hardware buffer\n");
        r->image.deleteAsync(image, fence);
        return AVERROR_EXTERNAL;
    }
    r->image.getCropRect(image, &crop);

    ret = make_current(r);
    if (ret < 0) {
        r->image.deleteAsync(image, fence);
        return ret;
    }
    if (r->nb_pending == MAX_PENDING)
        release_oldest(r);

    /* The GPU has to wait until the picture is complete, we do not */
    if (fence >= 0) {
        const EGLint attributes[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence, EGL_NONE };
        EGLSyncKHR sync = r->egl.CreateSyncKHR(r->display, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
        if (sync != EGL_NO_SYNC_KHR) {          // it owns the fence now
            r->egl.WaitSyncKHR(r->display, sync, 0);
            r->egl.DestroySyncKHR(r->display, sync);
        } else {
            close(fence);
        }
    }

    ret = set_source(r, src_hwctx->picture_width  ? src_hwctx->picture_width  : src->width,
                     src_hwctx->picture_height ? src_hwctx->picture_height : src->height, src->colorspace);
    if (ret < 0)
        goto fail;

    egl_image = r->egl.CreateImageKHR(r->display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                      r->egl.GetNativeClientBufferANDROID(buffer), image_attributes);
    if (egl_image == EGL_NO_IMAGE_KHR) {
        av_log(r, AV_LOG_ERROR, "The GPU cannot use the picture, error 0x%x\n", r->egl.GetError());
        ret = AVERROR_EXTERNAL;
        goto fail;
    }
    r->gl.GenTextures(1, &tex);
    bind_texture(r, 0, GL_TEXTURE_EXTERNAL_OES, tex);
    r->gl.EGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, egl_image);
    r->gl.TexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    r->gl.TexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    r->last_number = source->number;
    r->pending[r->nb_pending++] = (struct PendingImage) {
        .image     = image,
        .egl_image = egl_image,
        .tex       = tex,
        .crop_left = crop.left,
        .crop_top  = crop.top,
        .sync      = EGL_NO_SYNC_KHR,
    };
    ret = draw_newest(r, timestamp);
    restore_current(r);
    return ret;

fail:
    restore_current(r);
    r->image.deleteAsync(image, -1);
    return ret;
}

static int renderer_attach(AVHWFramesContext *frames, void *native_window)
{
    GPURenderer *r = frames->user_opaque;
    AVHWFramesContext *source = (AVHWFramesContext *)r->source->data;
    const AVMediaCodecFramesContext *hwctx = source->hwctx;
    AImageReader_ImageListener listener = { .context = r, .onImageAvailable = on_image };
    int ret;

    /* Nothing is drawn into the window unless the encoder asks for a frame */
    if (!native_window)
        return 0;
    if (r->surface != EGL_NO_SURFACE)
        return AVERROR(EBUSY);

    /* Not every EGL/eglplatform.h knows that this is a pointer on Android */
    r->surface = r->egl.CreateWindowSurface(r->display, r->config,
                                            (EGLNativeWindowType)(uintptr_t)native_window, NULL);
    if (r->surface == EGL_NO_SURFACE) {
        av_log(r, AV_LOG_ERROR, "Cannot draw into the window of the encoder, EGL error 0x%x\n", r->egl.GetError());
        return AVERROR_EXTERNAL;
    }
    /* The swap interval has to stay at 1. With 0 the window drops frames that the encoder has
     * not taken yet if another one arrives. */

    if (r->reader.newWithUsage(hwctx->picture_width  ? hwctx->picture_width  : source->width,
                               hwctx->picture_height ? hwctx->picture_height : source->height,
                               AIMAGE_FORMAT_PRIVATE, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
                               MAX_PENDING + 2, &r->image_reader) != AMEDIA_OK ||
        r->reader.setImageListener(r->image_reader, &listener) != AMEDIA_OK ||
        r->reader.getWindow(r->image_reader, &r->reader_window) != AMEDIA_OK) {
        av_log(r, AV_LOG_ERROR, "Cannot create an image reader\n");
        return AVERROR_EXTERNAL;
    }

    ret = hwctx->attach(source, r->reader_window);
    r->attached = ret >= 0;
    return ret;
}

static void renderer_free(GPURenderer **pr)
{
    GPURenderer *r = *pr;

    if (!r)
        return;

    if (r->nb_pending && make_current(r) >= 0) {
        while (r->nb_pending)
            release_oldest(r);
        restore_current(r);
    }
    if (r->attached) {
        AVHWFramesContext *source = (AVHWFramesContext *)r->source->data;
        const AVMediaCodecFramesContext *hwctx = source->hwctx;
        hwctx->attach(source, NULL);
    }
    if (r->image_reader)
        r->reader.delete(r->image_reader);
    if (r->context)                     // with everything that was created in it
        r->egl.DestroyContext(r->display, r->context);
    if (r->surface)
        r->egl.DestroySurface(r->display, r->surface);
    for (int i = 0; i < 4; i++)
        av_freep(&r->weights[i / 2][i % 2].same);
    av_buffer_unref(&r->source);
    ff_cond_destroy(&r->cond);
    ff_mutex_destroy(&r->mutex);
    av_freep(&r->shader);
    /* The libraries stay loaded, they have threads of their own */
    av_freep(pr);
}

static void frames_free(AVHWFramesContext *frames)
{
    GPURenderer *r = frames->user_opaque;
    renderer_free(&r);
}

/* ------------------------------------------------------------------------------------- */

static GPURenderer *renderer_alloc(int in_bits, int out_bits)
{
    GPURenderer *r = av_mallocz(sizeof(*r));

    if (r) {
        r->class    = &renderer_class;
        r->in_bits  = in_bits;
        r->out_bits = out_bits;
        ff_mutex_init(&r->mutex, NULL);
        ff_cond_init(&r->cond, NULL);
    }

    return r;
}

/* Find out whether the GPU can do this at all. Without waiting for a video, so that callers
 * can look for another way if it cannot. */
static av_cold int init(AVFilterContext *avctx)
{
    const GPUMediaCodecContext *s = avctx->priv;
    const int bits = s->bits ? s->bits : 8;
    GPURenderer *r;
    int ret;

    if (bits != 8 && bits != 10) {
        av_log(avctx, AV_LOG_ERROR, "The output can have 8 or 10 bits\n");
        return AVERROR(EINVAL);
    }

    r = renderer_alloc(bits, bits);
    if (!r)
        return AVERROR(ENOMEM);
    ret = load_functions(r);
    if (ret >= 0)
        ret = create_context(r, s->surface, AV_LOG_DEBUG);
    renderer_free(&r);

    return ret;
}

/* First b, then a */
static Orientation combine(Orientation a, Orientation b)
{
    return (Orientation) {
        .swap  = a.swap ^ b.swap,
        .neg_x = (b.swap ? a.neg_y : a.neg_x) ^ b.neg_x,
        .neg_y = (b.swap ? a.neg_x : a.neg_y) ^ b.neg_y,
    };
}

/* From the output of a clockwise rotation, and then a flip, to its input */
static Orientation turned(int rotation, int hflip, int vflip)
{
    static const Orientation rotations[4] = { { 0, 0, 0 }, { 1, 0, 1 }, { 0, 1, 1 }, { 1, 1, 0 } };
    const Orientation flips = { 0, hflip, vflip };
    return combine(flips, rotations[rotation / 90]);
}

static int eval_crop(AVFilterContext *avctx, double crop[4])
{
    static const char *const names[] = { "iw", "ih", "cw", "ch", "sar", NULL };
    GPUMediaCodecContext *s = avctx->priv;
    const AVFilterLink *inlink = avctx->inputs[0];
    double values[] = { inlink->w, inlink->h, NAN, NAN,
                        inlink->sample_aspect_ratio.num ? av_q2d(inlink->sample_aspect_ratio) : 1.0 };

    for (int i = 0; i < 4; i++) {
        const int size = i % 2 ? inlink->h : inlink->w;
        int ret = av_expr_parse_and_eval(&crop[i], s->crop_expr[i], names, values, NULL, NULL,
                                         NULL, NULL, NULL, 0, avctx);
        if (ret < 0)
            return ret;
        /* Chroma is subsampled in both directions */
        crop[i] = isnan(crop[i]) ? -1 : 2.0 * floor(crop[i] / 2.0 + 1e-6);
        if (i < 2)
            values[2 + i] = crop[i];
        if (i < 2 ? crop[i] < 2 || crop[i] > size : crop[i] < 0 || crop[i] + crop[i - 2] > size) {
            av_log(avctx, AV_LOG_ERROR, "The area %s:%s:%s:%s to crop is not within %dx%d\n",
                   s->crop_expr[0], s->crop_expr[1], s->crop_expr[2], s->crop_expr[3], inlink->w, inlink->h);
            return AVERROR(EINVAL);
        }
    }

    return 0;
}

static int load_shader(AVFilterContext *avctx, char **code)
{
    GPUMediaCodecContext *s = avctx->priv;
    unsigned char *text = NULL;
    size_t size;
    int ret;

    if (!s->shader)
        return 0;

    for (int i = 0; i < FF_ARRAY_ELEMS(builtin_shaders); i++)
        if (!strcmp(s->shader, builtin_shaders[i].name)) {
            *code = av_strdup(builtin_shaders[i].code);
            return *code ? 0 : AVERROR(ENOMEM);
        }

    ret = ff_load_textfile(avctx, s->shader, &text, &size);
    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "Cannot read the shader %s\n", s->shader);
        return ret;
    }
    *code = (char *)text;

    return 0;
}

static int config_output(AVFilterLink *outlink)
{
    AVFilterContext   *avctx = outlink->src;
    GPUMediaCodecContext  *s = avctx->priv;
    AVFilterLink     *inlink = avctx->inputs[0];
    AVBufferRef *inref = ff_filter_link(inlink)->hw_frames_ctx, *ref = NULL;
    const AVMediaCodecFramesContext *in_hwctx;
    AVMediaCodecFramesContext *out_hwctx;
    AVHWFramesContext *in, *out;
    AVFilterLink turned_link = *inlink;
    Orientation pending, own;
    GPURenderer *r;
    double crop[4], x, y;
    int in_bits, w, h, ret;

    if (!inref) {
        av_log(avctx, AV_LOG_ERROR, "The input has no frames context. "
               "With ffmpeg, set the option zero_copy of the decoder to 1\n");
        return AVERROR(EINVAL);
    }
    in       = (AVHWFramesContext *)inref->data;
    in_hwctx = in->hwctx;
    if (in->format != AV_PIX_FMT_MEDIACODEC || !in_hwctx->attach || !in_hwctx->render) {
        av_log(avctx, AV_LOG_ERROR, "The decoder renders into a window of its own. "
               "With ffmpeg, set its option zero_copy to 1\n");
        return AVERROR(EINVAL);
    }
    if (s->rotate % 90) {
        av_log(avctx, AV_LOG_ERROR, "Can only rotate by multiples of 90 degrees\n");
        return AVERROR(EINVAL);
    }

    /* Crop, rotate, flip, scale */
    ret = eval_crop(avctx, crop);
    if (ret < 0)
        return ret;
    own = turned((s->rotate + 360) % 360, s->hflip, s->vflip);
    turned_link.w = crop[own.swap ? 1 : 0];
    turned_link.h = crop[own.swap ? 0 : 1];
    if (own.swap && inlink->sample_aspect_ratio.num)
        turned_link.sample_aspect_ratio = av_inv_q(inlink->sample_aspect_ratio);
    ret = ff_scale_eval_dimensions(s, s->w_expr, s->h_expr, &turned_link, outlink, &w, &h);
    if (ret >= 0)
        ret = ff_scale_adjust_dimensions(&turned_link, &w, &h, s->force_original_aspect_ratio,
                                         s->force_divisible_by, 1.0);
    if (ret < 0)
        return ret;
    outlink->w = FFALIGN(w, 2);
    outlink->h = FFALIGN(h, 2);
    if (turned_link.sample_aspect_ratio.num)
        outlink->sample_aspect_ratio = av_mul_q((AVRational){ outlink->h * turned_link.w, outlink->w * turned_link.h },
                                                turned_link.sample_aspect_ratio);

    in_bits = av_pix_fmt_desc_get(in->sw_format)->comp[0].depth;
    r       = renderer_alloc(in_bits, s->bits ? s->bits : in_bits);
    if (!r)
        return AVERROR(ENOMEM);
    r->source = av_buffer_ref(inref);
    if (!r->source) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    r->width        = outlink->w;
    r->height       = outlink->h;
    r->scaler       = s->scaler;
    r->dither       = s->dither;
    r->shader_param = s->shader_param;
    r->full_range   = inlink->color_range == AVCOL_RANGE_JPEG;
    r->center_x     = inlink->chroma_location == AVCHROMA_LOC_CENTER || inlink->chroma_location == AVCHROMA_LOC_TOP;
    r->center_y     = inlink->chroma_location != AVCHROMA_LOC_TOPLEFT && inlink->chroma_location != AVCHROMA_LOC_TOP;
    ret = load_shader(avctx, &r->shader);
    if (ret < 0)
        goto fail;

    /* Our consumer cannot see what ours asks for, so do that as well. What we crop is an
     * area of the result, find out where that is in the pictures of the decoder. */
    pending = turned(in_hwctx->picture_width ? in_hwctx->rotation : 0, 0, 0);
    if (in_hwctx->picture_width && in_hwctx->hflip)
        pending = combine(pending, (Orientation){ 0, 1, 0 });
    r->orientation = combine(own, pending);
    x    = crop[2] / inlink->w;
    y    = crop[3] / inlink->h;
    r->w = crop[0] / inlink->w;
    r->h = crop[1] / inlink->h;
    if (pending.swap) {
        FFSWAP(double, x, y);
        FFSWAP(double, r->w, r->h);
    }
    r->x = pending.neg_x ? 1.0 - x - r->w : x;
    r->y = pending.neg_y ? 1.0 - y - r->h : y;

    if ((ret = load_functions(r)) < 0 || (ret = create_context(r, s->surface, AV_LOG_VERBOSE)) < 0)
        goto fail;
    /* Find errors in the shader now, not in the middle of the encoder */
    ret = make_current(r);
    if (ret < 0)
        goto fail;
    ret = set_source(r, in_hwctx->picture_width  ? in_hwctx->picture_width  : in->width,
                     in_hwctx->picture_height ? in_hwctx->picture_height : in->height, inlink->colorspace);
    restore_current(r);
    if (ret < 0)
        goto fail;

    ref = av_hwframe_ctx_alloc(in->device_ref);
    if (!ref) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    out              = (AVHWFramesContext *)ref->data;
    out->format      = AV_PIX_FMT_MEDIACODEC;
    out->sw_format   = r->out_bits == 10 ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
    out->width       = outlink->w;
    out->height      = outlink->h;
    out->user_opaque = r;
    out->free        = frames_free;
    out_hwctx                = out->hwctx;
    out_hwctx->attach        = renderer_attach;
    out_hwctx->render        = renderer_render;
    out_hwctx->buffer_width  = outlink->w;
    out_hwctx->buffer_height = outlink->h;
    r = NULL;                           // belongs to the frames context now
    ret = av_hwframe_ctx_init(ref);
    if (ret < 0)
        goto fail;

    av_buffer_unref(&ff_filter_link(outlink)->hw_frames_ctx);
    ff_filter_link(outlink)->hw_frames_ctx = ref;
    av_log(avctx, AV_LOG_VERBOSE, "w:%d h:%d -> w:%d h:%d\n", inlink->w, inlink->h, outlink->w, outlink->h);

    return 0;

fail:
    av_buffer_unref(&ref);
    renderer_free(&r);
    return ret;
}

static void free_source_frame(void *opaque, uint8_t *data)
{
    SourceFrame *source = (SourceFrame *)data;
    av_frame_free(&source->frame);
    av_free(source);
}

static int filter_frame(AVFilterLink *inlink, AVFrame *in)
{
    AVFilterLink *outlink = inlink->dst->outputs[0];
    GPUMediaCodecContext *s = inlink->dst->priv;
    AVFrame *out = av_frame_alloc();
    SourceFrame *source = av_malloc(sizeof(*source));
    int ret = AVERROR(ENOMEM);

    if (!out || !source)
        goto fail;
    ret = av_frame_copy_props(out, in);
    if (ret < 0)
        goto fail;
    out->format              = AV_PIX_FMT_MEDIACODEC;
    out->width               = outlink->w;
    out->height              = outlink->h;
    out->sample_aspect_ratio = outlink->sample_aspect_ratio;
    av_frame_side_data_remove_by_props(&out->side_data, &out->nb_side_data, AV_SIDE_DATA_PROP_SIZE_DEPENDENT);

    out->hw_frames_ctx = av_buffer_ref(ff_filter_link(outlink)->hw_frames_ctx);
    if (out->hw_frames_ctx)
        out->buf[0] = av_buffer_create((uint8_t *)source, sizeof(*source), free_source_frame, NULL, AV_BUFFER_FLAG_READONLY);
    if (!out->buf[0]) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    source->frame  = in;
    source->number = s->nb_frames++;
    out->data[0]   = (uint8_t *)source; // what renderer_render() draws

    return ff_filter_frame(outlink, out);

fail:
    av_free(source);
    av_frame_free(&out);
    av_frame_free(&in);
    return ret;
}

static const AVFilterPad inputs[] = {
    {
        .name         = "default",
        .type         = AVMEDIA_TYPE_VIDEO,
        .filter_frame = filter_frame,
    },
};

static const AVFilterPad outputs[] = {
    {
        .name         = "default",
        .type         = AVMEDIA_TYPE_VIDEO,
        .config_props = config_output,
    },
};

#define OFFSET(x) offsetof(GPUMediaCodecContext, x)
#define FLAGS (AV_OPT_FLAG_FILTERING_PARAM | AV_OPT_FLAG_VIDEO_PARAM)

static const AVOption gpu_mediacodec_options[] = {
    { "w", "Output video width",  OFFSET(w_expr), AV_OPT_TYPE_STRING, { .str = "iw" }, .flags = FLAGS },
    { "h", "Output video height", OFFSET(h_expr), AV_OPT_TYPE_STRING, { .str = "ih" }, .flags = FLAGS },
    { "force_original_aspect_ratio", "decrease or increase w/h if necessary to keep the original AR", OFFSET(force_original_aspect_ratio), AV_OPT_TYPE_INT, { .i64 = SCALE_FORCE_OAR_DISABLE }, 0, SCALE_FORCE_OAR_NB-1, FLAGS, .unit = "force_oar" },
        { "disable",  NULL, 0, AV_OPT_TYPE_CONST, { .i64 = SCALE_FORCE_OAR_DISABLE  }, 0, 0, FLAGS, .unit = "force_oar" },
        { "decrease", NULL, 0, AV_OPT_TYPE_CONST, { .i64 = SCALE_FORCE_OAR_DECREASE }, 0, 0, FLAGS, .unit = "force_oar" },
        { "increase", NULL, 0, AV_OPT_TYPE_CONST, { .i64 = SCALE_FORCE_OAR_INCREASE }, 0, 0, FLAGS, .unit = "force_oar" },
    { "force_divisible_by", "enforce that the output resolution is divisible by a defined integer when force_original_aspect_ratio is used", OFFSET(force_divisible_by), AV_OPT_TYPE_INT, { .i64 = 2 }, 1, 256, FLAGS },
    { "crop_w", "Width of the area to use",             OFFSET(crop_expr[0]), AV_OPT_TYPE_STRING, { .str = "iw" }, .flags = FLAGS },
    { "crop_h", "Height of the area to use",            OFFSET(crop_expr[1]), AV_OPT_TYPE_STRING, { .str = "ih" }, .flags = FLAGS },
    { "crop_x", "Left edge of the area to use",         OFFSET(crop_expr[2]), AV_OPT_TYPE_STRING, { .str = "(iw-cw)/2" }, .flags = FLAGS },
    { "crop_y", "Top edge of the area to use",          OFFSET(crop_expr[3]), AV_OPT_TYPE_STRING, { .str = "(ih-ch)/2" }, .flags = FLAGS },
    { "rotate", "Rotate clockwise by a multiple of 90 degrees", OFFSET(rotate), AV_OPT_TYPE_INT, { .i64 = 0 }, -270, 270, FLAGS },
    { "hflip",  "Flip horizontally, after rotating",    OFFSET(hflip), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, FLAGS },
    { "vflip",  "Flip vertically, after rotating",      OFFSET(vflip), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, FLAGS },
    { "scaler", "How to scale", OFFSET(scaler), AV_OPT_TYPE_INT, { .i64 = SCALER_LANCZOS }, 0, SCALER_SPLINE36, FLAGS, .unit = "scaler" },
        { "bilinear", "fast and soft",                  0, AV_OPT_TYPE_CONST, { .i64 = SCALER_BILINEAR }, 0, 0, FLAGS, .unit = "scaler" },
        { "lanczos",  "sharp",                          0, AV_OPT_TYPE_CONST, { .i64 = SCALER_LANCZOS  }, 0, 0, FLAGS, .unit = "scaler" },
        { "spline36", "sharp, with weaker halos",       0, AV_OPT_TYPE_CONST, { .i64 = SCALER_SPLINE36 }, 0, 0, FLAGS, .unit = "scaler" },
    { "shader", "gray, invert, sharpen, or a file with a GLSL function vec4 process(vec2 uv)", OFFSET(shader), AV_OPT_TYPE_STRING, { .str = NULL }, .flags = FLAGS },
    { "param",  "Value of param in the shader, the strength of sharpen", OFFSET(shader_param), AV_OPT_TYPE_FLOAT, { .dbl = 0.5 }, -1000, 1000, FLAGS },
    { "bits",   "Bits per sample of the output", OFFSET(bits), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 10, FLAGS, .unit = "bits" },
        { "same", "the same as the input",              0, AV_OPT_TYPE_CONST, { .i64 = 0  }, 0, 0, FLAGS, .unit = "bits" },
        { "8",    NULL,                                 0, AV_OPT_TYPE_CONST, { .i64 = 8  }, 0, 0, FLAGS, .unit = "bits" },
        { "10",   NULL,                                 0, AV_OPT_TYPE_CONST, { .i64 = 10 }, 0, 0, FLAGS, .unit = "bits" },
    { "dither", "Dither if the output has less bits than the input", OFFSET(dither), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, FLAGS },
    { "surface", "Color format of the encoder's window", OFFSET(surface), AV_OPT_TYPE_INT, { .i64 = SURFACE_AUTO }, 0, SURFACE_RGB, FLAGS, .unit = "surface" },
        { "auto", "YUV if possible",                    0, AV_OPT_TYPE_CONST, { .i64 = SURFACE_AUTO }, 0, 0, FLAGS, .unit = "surface" },
        { "yuv",  NULL,                                 0, AV_OPT_TYPE_CONST, { .i64 = SURFACE_YUV  }, 0, 0, FLAGS, .unit = "surface" },
        { "rgb",  NULL,                                 0, AV_OPT_TYPE_CONST, { .i64 = SURFACE_RGB  }, 0, 0, FLAGS, .unit = "surface" },
    { NULL }
};

AVFILTER_DEFINE_CLASS(gpu_mediacodec);

const FFFilter ff_vf_gpu_mediacodec = {
    .p.name         = "gpu_mediacodec",
    .p.description  = NULL_IF_CONFIG_SMALL("Crop, rotate, flip, scale MediaCodec frames and run shaders on the GPU."),
    .p.priv_class   = &gpu_mediacodec_class,
    .p.flags        = AVFILTER_FLAG_HWDEVICE,
    .priv_size      = sizeof(GPUMediaCodecContext),
    .init           = init,
    FILTER_INPUTS(inputs),
    FILTER_OUTPUTS(outputs),
    FILTER_SINGLE_PIXFMT(AV_PIX_FMT_MEDIACODEC),
    .flags_internal = FF_FILTER_FLAG_HWFRAME_AWARE | FF_FILTER_FLAG_DYNAMIC_FRAME_SIZE,
};
