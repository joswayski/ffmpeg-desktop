/*
 * caper-codecs: the video decoders Caper's Windows media helper
 * (caper-media.exe) loads at run time, as one DLL with a small C API:
 * FFmpeg's HEVC, VP9 and VP8 decoders, on the GPU through Direct3D 11 where
 * the graphics card can (as VLC and mpv do) and on every core otherwise.
 *
 * Only LGPL parts of FFmpeg are built in, so this DLL is LGPL-2.1-or-later,
 * like this file. caper-media loads it from beside itself; anyone may swap
 * in their own build of the same API.
 *
 * Frames come out in display order with the packet times they were sent
 * with. A frame's planes stay valid until the next call on its decoder.
 */
#ifdef _WIN32
#define COBJMACROS
#include <d3d11_1.h>
#endif
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#ifdef _WIN32
#include <libavutil/hwcontext_d3d11va.h>
#endif

#ifdef _WIN32
#define API __declspec(dllexport)
#else
#define API __attribute__((visibility("default")))
#endif

/* Bumped whenever a signature or CaperFrame changes. Functions added later
 * (caper_codecs_set_output) leave it alone: callers look them up by name. */
#define CAPER_CODECS_API 1

typedef struct CaperFrame {
    int32_t width, height;
    /* Significant bits per sample (8 to 16). */
    int32_t depth;
    /* 0 monochrome, 1 4:2:0, 2 4:2:2, 3 4:4:4. */
    int32_t layout;
    /* 1: planes[1] holds Cb and Cr interleaved (NV12, or P010 with the
     * significant bits high); 0: one plane each, low bits significant. */
    int32_t semi_planar;
    /* Bytes per sample: 1, or 2 (little endian). */
    int32_t bytes;
    int32_t strides[3];
    const uint8_t *planes[3];
    int64_t pts;
    /* H.273 codes; 2 means unspecified. */
    int32_t full_range, primaries, transfer, matrix;
    /* 1 when the graphics card decoded it. */
    int32_t hardware;
} CaperFrame;

#ifdef _WIN32
/* Shrinking pictures on the graphics card, with Direct3D 11's video
 * processor (as mpv's and VLC's d3d11 outputs scale). */
typedef struct Shrink {
    /* What the processor was made for, and the shrunk pictures' format. */
    UINT in_width, in_height;
    int out_width, out_height;
    DXGI_FORMAT format, out_format;
    /* The pictures' colour space, and how the processor is told it. */
    DXGI_COLOR_SPACE_TYPE space, label;
    ID3D11VideoProcessorEnumerator *enumerator;
    ID3D11VideoProcessor *processor;
    ID3D11VideoContext1 *context;
    /* Shrunk pictures' textures, and the one just made. */
    AVBufferRef *frames;
    AVFrame *frame;
} Shrink;

/* Windows 8.1's ID3D11VideoContext1 and ID3D11VideoProcessorEnumerator1. */
static const IID context1_iid = {0xa7f026da, 0xa5f8, 0x4487, {0xa5, 0x64, 0x15, 0xe3, 0x43, 0x57, 0x65, 0x1e}};
static const IID enumerator1_iid = {0x465217f2, 0x5568, 0x43cf, {0xb5, 0xb9, 0xf6, 0x1d, 0x54, 0x53, 0x1c, 0xa1}};
#endif

typedef struct Decoder {
    AVCodecContext *context;
    AVPacket *packet;
    AVFrame *frame, *software;
    /* A Direct3D 11 device was made, so the GPU may decode. */
    int device;
    /* get_format chose the GPU (1) or the processor (0), -1 before. */
    volatile int hardware;
    /* HEVC: drop the top temporal layer's unreferenced pictures. */
    int skip_top;
    /* The highest HEVC temporal layer seen so far. */
    int top;
    /* caper_codecs_set_output's size; 0 for full size. */
    int out_width, out_height;
#ifdef _WIN32
    Shrink shrink;
    /* Output formats tried and failed (see shrink); all failed: copy
     * pictures whole from now on. */
    int shrink_tries, shrink_failed;
#endif
} Decoder;

API int caper_codecs_version(void) { return CAPER_CODECS_API; }

#ifdef _WIN32
static void shrink_release(Shrink *shrink)
{
    av_frame_free(&shrink->frame);
    av_buffer_unref(&shrink->frames);
    if (shrink->processor)
        ID3D11VideoProcessor_Release(shrink->processor);
    if (shrink->enumerator)
        ID3D11VideoProcessorEnumerator_Release(shrink->enumerator);
    if (shrink->context)
        ID3D11VideoContext1_Release(shrink->context);
    memset(shrink, 0, sizeof *shrink);
}

/* The picture's colour space as DXGI names it. The processor gets it for
 * both its input and its output, so it only resizes: Caper converts colour
 * (and tone maps HDR) itself, as for pictures decoded on the processor. */
static DXGI_COLOR_SPACE_TYPE space_of(const AVFrame *picture)
{
    int full = picture->color_range == AVCOL_RANGE_JPEG;
    if (picture->color_trc == AVCOL_TRC_ARIB_STD_B67)
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020
                    : DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020;
    if (picture->color_trc == AVCOL_TRC_SMPTE2084)
        return DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
    switch (picture->colorspace) {
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020
                    : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601
                    : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
    default:
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
                    : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    }
}

/* How to label `space` to the processor, `index` 0 first. The label is the
 * same on input and output, so the processor converts nothing whichever it
 * is; drivers just accept some labels and not others. 0: the colour space
 * itself. 1: its primaries and matrix with an SDR curve. 2: BT.709 at the
 * same range, which every driver takes (some refuse all BT.2020 labels). */
static DXGI_COLOR_SPACE_TYPE label_of(DXGI_COLOR_SPACE_TYPE space, int index)
{
    int full = space == DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020
               || space == DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020
               || space == DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601
               || space == DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709;
    if (index == 0)
        return space;
    if (index == 1) {
        if (space == DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020)
            return DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020;
        if (space == DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020
            || space == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020)
            return DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
        return space;
    }
    return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
                : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
}

/* With CAPER_CODECS_LOG set, why the card does or does not shrink. */
static void note(const char *format, ...)
{
    static int logging = -1;
    va_list arguments;
    if (logging < 0)
        logging = getenv("CAPER_CODECS_LOG") != NULL;
    if (!logging)
        return;
    va_start(arguments, format);
    fputs("caper-codecs: ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
}

/* The output formats to try for pictures in `format`: the same, then 8-bit
 * NV12, which drivers whose video processor writes no P010 still write (a
 * picture the size of the viewer loses nothing visible at 8 bits). */
static DXGI_FORMAT candidate(DXGI_FORMAT format, int index)
{
    if (index == 0)
        return format;
    return index == 1 && format != DXGI_FORMAT_NV12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_UNKNOWN;
}

/* Makes the processor for pictures in `texture`'s size and format, shrunk to
 * the decoder's output size in `out_format`. 0 when it can. */
static int shrink_setup(Decoder *decoder, AVHWFramesContext *pictures,
                        const D3D11_TEXTURE2D_DESC *texture, DXGI_COLOR_SPACE_TYPE space,
                        DXGI_FORMAT out_format)
{
    Shrink *shrink = &decoder->shrink;
    AVD3D11VADeviceContext *device = pictures->device_ctx->hwctx;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content = {
        .InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE,
        .InputWidth = texture->Width,
        .InputHeight = texture->Height,
        .OutputWidth = decoder->out_width,
        .OutputHeight = decoder->out_height,
        .Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL,
    };
    ID3D11VideoProcessorEnumerator1 *enumerator1 = NULL;
    AVHWFramesContext *frames;
    UINT in_support = 0, out_support = 0;
    BOOL same = FALSE;
    int index;
    HRESULT result;
    shrink_release(shrink);
    result = ID3D11VideoDevice_CreateVideoProcessorEnumerator(device->video_device, &content,
                                                              &shrink->enumerator);
    if (FAILED(result)) {
        note("no video processor for %ux%u to %dx%d (0x%08lx)", texture->Width, texture->Height,
             decoder->out_width, decoder->out_height, (unsigned long)result);
        return -1;
    }
    ID3D11VideoProcessorEnumerator_CheckVideoProcessorFormat(shrink->enumerator, texture->Format,
                                                             &in_support);
    ID3D11VideoProcessorEnumerator_CheckVideoProcessorFormat(shrink->enumerator, out_format,
                                                             &out_support);
    if (!(in_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)
        || !(out_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
        note("video processor reads format %d: %d, writes format %d: %d", texture->Format,
             !!(in_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT), out_format,
             !!(out_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT));
        return -1;
    }
    if (FAILED(ID3D11VideoContext_QueryInterface(device->video_context, &context1_iid,
                                                 (void **)&shrink->context))
        || FAILED(ID3D11VideoProcessorEnumerator_QueryInterface(shrink->enumerator, &enumerator1_iid,
                                                                (void **)&enumerator1))) {
        note("no colour-space interfaces (before Windows 8.1)");
        return -1;
    }
    /* The same label on both sides, so nothing converts. */
    for (index = 0; index < 3 && !same; index++) {
        shrink->label = label_of(space, index);
        if (FAILED(ID3D11VideoProcessorEnumerator1_CheckVideoProcessorFormatConversion(
                enumerator1, texture->Format, shrink->label, out_format, shrink->label, &same)))
            same = FALSE;
    }
    ID3D11VideoProcessorEnumerator1_Release(enumerator1);
    if (!same) {
        note("video processor takes no label for colour %d from format %d to %d", space,
             texture->Format, out_format);
        return -1;
    }
    result = ID3D11VideoDevice_CreateVideoProcessor(device->video_device, shrink->enumerator, 0,
                                                    &shrink->processor);
    if (FAILED(result)) {
        note("video processor not made (0x%08lx)", (unsigned long)result);
        return -1;
    }
    /* Shrunk pictures in textures of their own, reused as they come back. */
    shrink->frames = av_hwframe_ctx_alloc(pictures->device_ref);
    if (!shrink->frames)
        return -1;
    frames = (AVHWFramesContext *)shrink->frames->data;
    frames->format = AV_PIX_FMT_D3D11;
    frames->sw_format = out_format == texture->Format ? pictures->sw_format : AV_PIX_FMT_NV12;
    frames->width = decoder->out_width;
    frames->height = decoder->out_height;
    ((AVD3D11VAFramesContext *)frames->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
    if (av_hwframe_ctx_init(shrink->frames) < 0 || !(shrink->frame = av_frame_alloc())) {
        note("no textures for shrunk pictures in format %d", out_format);
        return -1;
    }
    shrink->in_width = texture->Width;
    shrink->in_height = texture->Height;
    shrink->out_width = decoder->out_width;
    shrink->out_height = decoder->out_height;
    shrink->format = texture->Format;
    shrink->out_format = out_format;
    shrink->space = space;
    note("shrinking %ux%u format %d colour %d to %dx%d format %d colour %d", texture->Width,
         texture->Height, texture->Format, space, decoder->out_width, decoder->out_height,
         out_format, shrink->label);
    return 0;
}

/* Shrinks `picture` into a new shrink->frame with the processor as set up.
 * 0 when it did. */
static int shrink_once(Decoder *decoder, AVFrame *picture, AVD3D11VADeviceContext *device)
{
    Shrink *shrink = &decoder->shrink;
    ID3D11Texture2D *texture = (ID3D11Texture2D *)picture->data[0];
    ID3D11VideoProcessorInputView *input = NULL;
    ID3D11VideoProcessorOutputView *output = NULL;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input_view = {
        .ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D,
        .Texture2D.ArraySlice = (UINT)(intptr_t)picture->data[1],
    };
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC output_view = {
        .ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D,
    };
    D3D11_VIDEO_PROCESSOR_STREAM stream = {.Enable = TRUE};
    /* Only the visible picture: decoded textures carry padding rows. */
    RECT source = {(LONG)picture->crop_left, (LONG)picture->crop_top,
                   (LONG)picture->crop_left + picture->width,
                   (LONG)picture->crop_top + picture->height};
    RECT target = {0, 0, decoder->out_width, decoder->out_height};
    const char *step = "input view";
    HRESULT result;
    av_frame_unref(shrink->frame);
    if (av_hwframe_get_buffer(shrink->frames, shrink->frame, 0) < 0) {
        note("no texture for a shrunk picture in format %d", shrink->out_format);
        return -1;
    }
    device->lock(device->lock_ctx);
    result = ID3D11VideoDevice_CreateVideoProcessorInputView(
        device->video_device, (ID3D11Resource *)texture, shrink->enumerator, &input_view, &input);
    if (SUCCEEDED(result)) {
        step = "output view";
        result = ID3D11VideoDevice_CreateVideoProcessorOutputView(
            device->video_device, (ID3D11Resource *)shrink->frame->data[0], shrink->enumerator,
            &output_view, &output);
    }
    if (SUCCEEDED(result)) {
        ID3D11VideoContext *video = device->video_context;
        step = "resize";
        ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(video, shrink->processor, 0,
                                                              D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        ID3D11VideoContext_VideoProcessorSetStreamSourceRect(video, shrink->processor, 0, TRUE, &source);
        ID3D11VideoContext_VideoProcessorSetStreamDestRect(video, shrink->processor, 0, TRUE, &target);
        ID3D11VideoContext_VideoProcessorSetOutputTargetRect(video, shrink->processor, TRUE, &target);
        /* No denoising or sharpening of the driver's own. */
        ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(video, shrink->processor, 0, FALSE);
        ID3D11VideoContext1_VideoProcessorSetStreamColorSpace1(shrink->context, shrink->processor, 0,
                                                               shrink->label);
        ID3D11VideoContext1_VideoProcessorSetOutputColorSpace1(shrink->context, shrink->processor,
                                                               shrink->label);
        stream.pInputSurface = input;
        result = ID3D11VideoContext_VideoProcessorBlt(video, shrink->processor, output, 0, 1, &stream);
    }
    device->unlock(device->lock_ctx);
    if (input)
        ID3D11VideoProcessorInputView_Release(input);
    if (output)
        ID3D11VideoProcessorOutputView_Release(output);
    if (FAILED(result)) {
        note("%s failed in format %d (0x%08lx)", step, shrink->out_format, (unsigned long)result);
        return -1;
    }
    if (av_frame_copy_props(shrink->frame, picture) < 0)
        return -1;
    shrink->frame->width = decoder->out_width;
    shrink->frame->height = decoder->out_height;
    shrink->frame->crop_left = shrink->frame->crop_top = 0;
    shrink->frame->crop_right = shrink->frame->crop_bottom = 0;
    return 0;
}

/* The decoded `picture` shrunk on the graphics card to the output size, or
 * NULL to copy it whole: no smaller size was asked for, or the card cannot
 * in any output format (it then never tries again for this decoder). */
static AVFrame *shrink(Decoder *decoder, AVFrame *picture)
{
    Shrink *shrink = &decoder->shrink;
    AVHWFramesContext *pictures = (AVHWFramesContext *)picture->hw_frames_ctx->data;
    ID3D11Texture2D *texture = (ID3D11Texture2D *)picture->data[0];
    D3D11_TEXTURE2D_DESC described;
    DXGI_COLOR_SPACE_TYPE space;
    int width = decoder->out_width, height = decoder->out_height;
    if (decoder->shrink_failed || width <= 0 || height <= 0
        || pictures->device_ctx->type != AV_HWDEVICE_TYPE_D3D11VA
        || (int64_t)width * height >= (int64_t)picture->width * picture->height)
        return NULL;
    space = space_of(picture);
    ID3D11Texture2D_GetDesc(texture, &described);
    for (;;) {
        DXGI_FORMAT out_format = candidate(described.Format, decoder->shrink_tries);
        if (out_format == DXGI_FORMAT_UNKNOWN) {
            decoder->shrink_failed = 1;
            shrink_release(shrink);
            note("copying pictures whole");
            return NULL;
        }
        if ((shrink->processor && described.Width == shrink->in_width
             && described.Height == shrink->in_height && described.Format == shrink->format
             && width == shrink->out_width && height == shrink->out_height
             && space == shrink->space && out_format == shrink->out_format)
            || shrink_setup(decoder, pictures, &described, space, out_format) == 0)
            if (shrink_once(decoder, picture, pictures->device_ctx->hwctx) == 0)
                return shrink->frame;
        /* This format fails here: the next one. */
        decoder->shrink_tries++;
        shrink_release(shrink);
    }
}
#endif

static enum AVPixelFormat pick(AVCodecContext *context, const enum AVPixelFormat *formats)
{
    Decoder *decoder = context->opaque;
    const enum AVPixelFormat *at;
    if (decoder->device)
        for (at = formats; *at != AV_PIX_FMT_NONE; at++)
            if (*at == AV_PIX_FMT_D3D11) {
                decoder->hardware = 1;
                return *at;
            }
    /* No GPU decoder for this stream (or its setup failed, in which case
     * FFmpeg asks again without it): the first format the processor makes. */
    for (at = formats; *at != AV_PIX_FMT_NONE; at++) {
        const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(*at);
        if (descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
            decoder->hardware = 0;
            return *at;
        }
    }
    return AV_PIX_FMT_NONE;
}

API void caper_codecs_close(void *handle)
{
    Decoder *decoder = handle;
    if (!decoder)
        return;
#ifdef _WIN32
    shrink_release(&decoder->shrink);
#endif
    avcodec_free_context(&decoder->context);
    av_packet_free(&decoder->packet);
    av_frame_free(&decoder->frame);
    av_frame_free(&decoder->software);
    av_free(decoder);
}

/*
 * A decoder for `codec` ("hevc", "vp9" or "vp8"). `header` is the stream's
 * parameter sets (HEVC: Annex B VPS, SPS and PPS), or empty. `threads`: 0
 * for one per core. `gpu`: try the graphics card first, decoding on one
 * thread there; caper_codecs_hardware then says whether it did.
 */
API void *caper_codecs_open(const char *codec, const uint8_t *header, int header_size,
                            int threads, int gpu)
{
    const AVCodec *found = avcodec_find_decoder_by_name(codec);
    Decoder *decoder;
    if (!found || header_size < 0)
        return NULL;
    decoder = av_mallocz(sizeof *decoder);
    if (!decoder)
        return NULL;
    decoder->hardware = -1;
    decoder->context = avcodec_alloc_context3(found);
    decoder->packet = av_packet_alloc();
    decoder->frame = av_frame_alloc();
    decoder->software = av_frame_alloc();
    if (!decoder->context || !decoder->packet || !decoder->frame || !decoder->software)
        goto fail;
    decoder->context->opaque = decoder;
    decoder->context->get_format = pick;
    /* Packet times are 100 ns units, as Media Foundation's. */
    decoder->context->pkt_timebase = (AVRational){1, 10000000};
    if (header_size > 0) {
        decoder->context->extradata = av_mallocz(header_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!decoder->context->extradata)
            goto fail;
        memcpy(decoder->context->extradata, header, header_size);
        decoder->context->extradata_size = header_size;
    }
#ifdef _WIN32
    if (gpu && av_hwdevice_ctx_create(&decoder->context->hw_device_ctx, AV_HWDEVICE_TYPE_D3D11VA,
                                      NULL, NULL, 0) == 0)
        decoder->device = 1;
#else
    (void)gpu;
#endif
    /* The GPU gains nothing from more threads, which would each hold more
     * pictures in video memory. */
    decoder->context->thread_count = decoder->device ? 1 : (threads > 0 ? threads : 0);
    if (avcodec_open2(decoder->context, found, NULL) < 0)
        goto fail;
    return decoder;
fail:
    caper_codecs_close(decoder);
    return NULL;
}

/* 1 when the graphics card decodes, 0 when the processor does, -1 before
 * the first picture says. */
API int caper_codecs_hardware(void *handle) { return ((Decoder *)handle)->hardware; }

/* Whether an HEVC access unit is a picture of the highest temporal layer
 * seen so far that no other picture refers to (a sub-layer non-reference
 * type), noting its layer. Dropping those keeps the stream decodable. */
static int top_layer_unreferenced(Decoder *decoder, const uint8_t *data, int size)
{
    int at;
    for (at = 0; at + 4 < size; at++) {
        int type, layer;
        if (data[at] || data[at + 1] || data[at + 2] != 1)
            continue;
        type = (data[at + 3] >> 1) & 0x3f;
        layer = (data[at + 4] & 7) - 1;
        if (type >= 32 || layer < 0)
            continue;
        if (layer > decoder->top)
            decoder->top = layer;
        return layer > 0 && layer == decoder->top && type <= 14 && type % 2 == 0;
    }
    return 0;
}

/*
 * One compressed picture (an access unit), or NULL to flush at the end.
 * 0: taken. 1: full, take frames out with caper_codecs_receive and send the
 * same data again. -1: refused (damaged); decoding goes on.
 */
API int caper_codecs_send(void *handle, const uint8_t *data, int size, int64_t pts)
{
    Decoder *decoder = handle;
    int error;
    if (!data) {
        error = avcodec_send_packet(decoder->context, NULL);
        return error == AVERROR(EAGAIN) ? 1 : 0;
    }
    if (size <= 0)
        return -1;
    if (decoder->context->codec_id == AV_CODEC_ID_HEVC
        && top_layer_unreferenced(decoder, data, size) && decoder->skip_top)
        return 0;
    if (av_new_packet(decoder->packet, size) < 0)
        return -1;
    memcpy(decoder->packet->data, data, size);
    decoder->packet->pts = pts;
    error = avcodec_send_packet(decoder->context, decoder->packet);
    av_packet_unref(decoder->packet);
    if (error == AVERROR(EAGAIN))
        return 1;
    return error < 0 ? -1 : 0;
}

/* HEVC: skip (1) the top temporal layer's pictures that nothing refers to,
 * which halves a phone's 60 fps video, or decode every picture again (0).
 * Returns whether the stream has such a layer. */
API int caper_codecs_skip_top_layer(void *handle, int skip)
{
    Decoder *decoder = handle;
    decoder->skip_top = skip;
    return decoder->context->codec_id == AV_CODEC_ID_HEVC && decoder->top > 0;
}

/*
 * Pictures the graphics card decodes come out shrunk there to `width` by
 * `height` (rounded down to even; 0 for full size) when that is smaller,
 * before they are copied: copying a 4K picture to the processor costs more
 * than decoding it. Colour stays as decoded. Pictures decoded on the
 * processor, or that the card cannot shrink, keep their size, so read the
 * size of each. Added after version 1; look it up by name.
 */
API void caper_codecs_set_output(void *handle, int width, int height)
{
    Decoder *decoder = handle;
    decoder->out_width = width > 0 ? width & ~1 : 0;
    decoder->out_height = height > 0 ? height & ~1 : 0;
}

/* Forgets buffered pictures, for a seek. The parameter sets stay. */
API void caper_codecs_reset(void *handle) { avcodec_flush_buffers(((Decoder *)handle)->context); }

/*
 * The next picture. 1: `out` describes it. 0: send more first. -1: all
 * pictures are out (after a flush). -2: this picture failed; call again.
 * -3: a picture format Caper does not read (RGB or 4:4:0 VP9).
 */
API int caper_codecs_receive(void *handle, CaperFrame *out)
{
    Decoder *decoder = handle;
    AVFrame *picture = decoder->frame;
    const AVPixFmtDescriptor *descriptor;
    int error, index;
    av_frame_unref(decoder->frame);
    av_frame_unref(decoder->software);
    error = avcodec_receive_frame(decoder->context, decoder->frame);
    if (error == AVERROR(EAGAIN))
        return 0;
    if (error == AVERROR_EOF)
        return -1;
    if (error < 0)
        return -2;
    memset(out, 0, sizeof *out);
    if (picture->hw_frames_ctx) {
        AVFrame *source = picture;
#ifdef _WIN32
        AVFrame *shrunk = shrink(decoder, picture);
        if (shrunk)
            source = shrunk;
#endif
        if (av_hwframe_transfer_data(decoder->software, source, 0) < 0
            || av_frame_copy_props(decoder->software, picture) < 0)
            return -2;
        picture = decoder->software;
        out->hardware = 1;
    }
    descriptor = av_pix_fmt_desc_get(picture->format);
    if (!descriptor || (descriptor->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_ALPHA))
        || (descriptor->flags & AV_PIX_FMT_FLAG_BE) || descriptor->comp[0].depth > 16)
        return -3;
    if (descriptor->nb_components == 1)
        out->layout = 0;
    else if (descriptor->log2_chroma_w == 1 && descriptor->log2_chroma_h == 1)
        out->layout = 1;
    else if (descriptor->log2_chroma_w == 1 && descriptor->log2_chroma_h == 0)
        out->layout = 2;
    else if (descriptor->log2_chroma_w == 0 && descriptor->log2_chroma_h == 0)
        out->layout = 3;
    else
        return -3;
    out->semi_planar = descriptor->nb_components == 3
                       && descriptor->comp[1].plane == descriptor->comp[2].plane;
    if (out->semi_planar && (out->layout != 1 || descriptor->comp[1].offset != 0))
        return -3; /* NV21 and the like. */
    out->width = picture->width;
    out->height = picture->height;
    out->depth = descriptor->comp[0].depth;
    out->bytes = descriptor->comp[0].depth > 8 ? 2 : 1;
    for (index = 0; index < 3; index++) {
        out->planes[index] = picture->data[index];
        out->strides[index] = picture->linesize[index];
    }
    if (out->strides[0] <= 0 || (out->layout && out->strides[1] <= 0))
        return -3;
    out->pts = picture->pts != AV_NOPTS_VALUE ? picture->pts : picture->best_effort_timestamp;
    out->full_range = picture->color_range == AVCOL_RANGE_JPEG;
    out->primaries = picture->color_primaries;
    out->transfer = picture->color_trc;
    out->matrix = picture->colorspace;
    return 1;
}
