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
#include <stdint.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>

#ifdef _WIN32
#define API __declspec(dllexport)
#else
#define API __attribute__((visibility("default")))
#endif

/* Bumped whenever a signature or CaperFrame changes. */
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
} Decoder;

API int caper_codecs_version(void) { return CAPER_CODECS_API; }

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
        if (av_hwframe_transfer_data(decoder->software, picture, 0) < 0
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
