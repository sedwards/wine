/*
 * Experimental Wine RDP GPU support.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

/* Deliberately outside Wine's default Makefile. The standalone build
 * uses the system FFmpeg, not Wine's internal ffmpeg sources. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>

#include "encoder_vaapi.h"
#include "gpu_dmabuf.h"
#include "gpu_device.h"

struct rdp_vaapi_encoder
{
    AVBufferRef *device;
    AVCodecContext *codec;
    AVFrame *sw, *hw;
    AVPacket *packet;
    int import_dmabuf;
};

const char *rdp_vaapi_error(int error, char *buffer, size_t size)
{
    if (av_strerror(error, buffer, size) < 0) snprintf(buffer, size, "error %d", error);
    return buffer;
}

void rdp_vaapi_destroy(struct rdp_vaapi_encoder *e)
{
    if (!e) return;
    av_packet_free(&e->packet);
    av_frame_free(&e->hw);
    av_frame_free(&e->sw);
    avcodec_free_context(&e->codec);
    av_buffer_unref(&e->device);
    free(e);
}

static int init_frames(struct rdp_vaapi_encoder *e, const struct rdp_vaapi_config *c)
{
    AVHWFramesContext *frames;
    AVBufferRef *ref;
    int ret;

    if (!(ref = av_hwframe_ctx_alloc(e->device))) return AVERROR(ENOMEM);
    frames = (AVHWFramesContext *)ref->data;
    frames->format = AV_PIX_FMT_VAAPI;
    frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = c->width;
    frames->height = c->height;
    frames->initial_pool_size = 0;
    if ((ret = av_hwframe_ctx_init(ref)) < 0)
    {
        av_buffer_unref(&ref);
        return ret;
    }
    e->codec->hw_frames_ctx = ref;
    return 0;
}

int rdp_vaapi_create(const struct rdp_vaapi_config *c, struct rdp_vaapi_encoder **out)
{
    const AVCodec *codec;
    struct rdp_gpu_device device;
    struct rdp_vaapi_encoder *e;
    AVVAAPIDeviceContext *va;
    AVHWDeviceContext *hw;
    int ret = AVERROR(ENOMEM);

    if (!out) return AVERROR(EINVAL);
    *out = NULL;
    if (!c || !c->render_node || !c->width || !c->height ||
        (c->width & 1) || (c->height & 1) || c->width > 4096 || c->height > 2160 ||
        c->fps < 15 || c->fps > 120 || c->bitrate < 1000000 || c->bitrate > 100000000)
        return AVERROR(EINVAL);
    if (!rdp_gpu_device_probe(c->render_node, &device)) return AVERROR(ENODEV);
    if (!(codec = avcodec_find_encoder_by_name("h264_vaapi"))) return AVERROR_ENCODER_NOT_FOUND;
    if (!(e = calloc(1, sizeof(*e)))) return AVERROR(ENOMEM);
    ret = av_hwdevice_ctx_create(&e->device, AV_HWDEVICE_TYPE_VAAPI, c->render_node, NULL, 0);
    if (ret < 0) goto failed;
    hw = (AVHWDeviceContext *)e->device->data;
    va = hw->hwctx;
    printf("VAAPI selected render node %s (%u:%u)\n", c->render_node, device.major_id, device.minor_id);
    {
        const char *vendor = vaQueryVendorString(va->display);
        printf("VAAPI vendor: %s\n", vendor ? vendor : "unknown");
    }
    ret = AVERROR(ENOMEM);
    if (!(e->codec = avcodec_alloc_context3(codec)) || !(e->sw = av_frame_alloc()) ||
        !(e->hw = av_frame_alloc()) || !(e->packet = av_packet_alloc())) goto failed;
    e->codec->width = c->width;
    e->codec->height = c->height;
    e->codec->time_base = (AVRational){1, c->fps};
    e->codec->framerate = (AVRational){c->fps, 1};
    e->codec->pix_fmt = AV_PIX_FMT_VAAPI;
    e->codec->bit_rate = c->bitrate;
    e->codec->gop_size = c->fps;
    e->codec->max_b_frames = 0;
    e->codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    e->codec->color_range = AVCOL_RANGE_MPEG;
    e->codec->colorspace = AVCOL_SPC_BT709;
    e->codec->color_primaries = AVCOL_PRI_BT709;
    e->codec->color_trc = AVCOL_TRC_BT709;
    /* async_depth is optional on older FFmpeg builds. Do not silently
     * change to a software encoder if the selected VA device fails. */
    if (av_opt_find(e->codec->priv_data, "async_depth", NULL, 0, 0))
    {
        ret = av_opt_set_int(e->codec->priv_data, "async_depth", 1, 0);
        if (ret < 0) goto failed;
    }
    if ((ret = init_frames(e, c)) < 0 || (ret = avcodec_open2(e->codec, codec, NULL)) < 0) goto failed;
    e->sw->format = AV_PIX_FMT_NV12;
    e->sw->width = c->width;
    e->sw->height = c->height;
    if ((ret = av_frame_get_buffer(e->sw, 32)) < 0) goto failed;
    e->import_dmabuf = !!c->import_dmabuf;
    *out = e;
    return 0;
failed:
    rdp_vaapi_destroy(e);
    return ret;
}

/* The encoder can retain an input frame beyond send_frame(). Attach
 * ownership of the imported surface AND the source frame to a buffer
 * reference. The source also retains the VA display/device. Never
 * destroy either surface merely because send_frame() returned. */
struct imported_frame
{
    AVFrame *source;
    VADisplay display;
    VASurfaceID surface;
};

static void release_import(void *opaque, uint8_t *data)
{
    struct imported_frame *owner = opaque;

    (void)data;
    if (owner->surface != VA_INVALID_SURFACE) vaDestroySurfaces(owner->display, &owner->surface, 1);
    av_frame_free(&owner->source);
    free(owner);
}

static int import_nv12(struct rdp_vaapi_encoder *e, AVFrame *source, AVFrame *dst, int verbose)
{
    AVHWDeviceContext *hw = (AVHWDeviceContext *)e->device->data;
    AVVAAPIDeviceContext *va = hw->hwctx;
    struct imported_frame *owner;
    VAStatus status;
    int ret = AVERROR(ENOMEM);

    if (!(owner = calloc(1, sizeof(*owner)))) return ret;
    owner->display = va->display;
    owner->surface = VA_INVALID_SURFACE;
    if (!(owner->source = av_frame_clone(source))) goto failed;
    status = rdp_vaapi_dmabuf_roundtrip(owner->display, (VASurfaceID)(uintptr_t)source->data[3],
                                        source->width, source->height, verbose, &owner->surface);
    if (status != VA_STATUS_SUCCESS)
    {
        fprintf(stderr, "VA DMA-BUF round trip failed: %s\n", vaErrorStr(status));
        ret = AVERROR(EIO);
        goto failed;
    }
    dst->format = AV_PIX_FMT_VAAPI;
    dst->width = source->width;
    dst->height = source->height;
    dst->data[3] = (uint8_t *)(uintptr_t)owner->surface;
    if (!(dst->hw_frames_ctx = av_buffer_ref(source->hw_frames_ctx))) goto failed;
    if ((ret = av_frame_copy_props(dst, source)) < 0) goto failed;
    if (!(dst->buf[0] = av_buffer_create(dst->data[3], sizeof(VASurfaceID), release_import,
                                         owner, AV_BUFFER_FLAG_READONLY)))
    {
        ret = AVERROR(ENOMEM);
        goto failed;
    }
    return 0;
failed:
    av_frame_unref(dst);
    release_import(owner, NULL);
    return ret;
}

int rdp_vaapi_submit_nv12(struct rdp_vaapi_encoder *e, const uint8_t *y, size_t y_stride,
                          const uint8_t *uv, size_t uv_stride, int64_t pts)
{
    unsigned int i, width, height;
    int ret;

    if (!e || !y || !uv) return AVERROR(EINVAL);
    width = e->codec->width;
    height = e->codec->height;
    if (y_stride < width || uv_stride < width ||
        y_stride > SIZE_MAX / height || uv_stride > SIZE_MAX / (height / 2)) return AVERROR(EINVAL);
    if ((ret = av_frame_make_writable(e->sw)) < 0) return ret;
    for (i = 0; i < height; ++i)
        memcpy(e->sw->data[0] + (size_t)i * e->sw->linesize[0], y + i * y_stride, width);
    for (i = 0; i < height / 2; ++i)
        memcpy(e->sw->data[1] + (size_t)i * e->sw->linesize[1], uv + i * uv_stride, width);
    av_frame_unref(e->hw);
    if ((ret = av_hwframe_get_buffer(e->codec->hw_frames_ctx, e->hw, 0)) < 0 ||
        (ret = av_hwframe_transfer_data(e->hw, e->sw, 0)) < 0) return ret;
    e->hw->pts = pts;
    e->hw->color_range = e->codec->color_range;
    e->hw->colorspace = e->codec->colorspace;
    e->hw->color_primaries = e->codec->color_primaries;
    e->hw->color_trc = e->codec->color_trc;
    if (e->import_dmabuf)
    {
        AVFrame *imported = av_frame_alloc();

        if (!imported) return AVERROR(ENOMEM);
        ret = import_nv12(e, e->hw, imported, 0);
        if (ret >= 0) ret = avcodec_send_frame(e->codec, imported);
        av_frame_free(&imported);
        return ret;
    }
    return avcodec_send_frame(e->codec, e->hw);
}

int rdp_vaapi_receive(struct rdp_vaapi_encoder *e, struct rdp_vaapi_packet *p)
{
    int ret;

    if (!e || !p) return AVERROR(EINVAL);
    memset(p, 0, sizeof(*p));
    av_packet_unref(e->packet);
    ret = avcodec_receive_packet(e->codec, e->packet);
    if (ret == AVERROR(EAGAIN)) return 0;
    if (ret == AVERROR_EOF) return 2;
    if (ret < 0) return ret;
    p->data = e->packet->data;
    p->size = e->packet->size;
    p->pts = e->packet->pts;
    p->keyframe = !!(e->packet->flags & AV_PKT_FLAG_KEY);
    return 1;
}

int rdp_vaapi_flush(struct rdp_vaapi_encoder *e)
{
    return e ? avcodec_send_frame(e->codec, NULL) : AVERROR(EINVAL);
}

/* Compare only visible NV12 pixels, not allocator padding. This one
 * diagnostic readback is not part of the live or benchmark encode path. */
int rdp_vaapi_test_dmabuf(struct rdp_vaapi_encoder *e)
{
    AVFrame *source = NULL, *import_frame = NULL, *readback = NULL;
    unsigned int i, plane, width, height;
    int ret = AVERROR(ENOMEM);

    if (!e) return AVERROR(EINVAL);
    width = e->codec->width;
    height = e->codec->height;
    if (!(source = av_frame_alloc()) || !(import_frame = av_frame_alloc()) ||
        !(readback = av_frame_alloc())) goto done;
    if ((ret = av_frame_make_writable(e->sw)) < 0) goto done;
    for (i = 0; i < height; ++i)
        memset(e->sw->data[0] + (size_t)i * e->sw->linesize[0], 16 + i % 200, width);
    for (i = 0; i < height / 2; ++i)
    {
        unsigned int x;
        uint8_t *row = e->sw->data[1] + (size_t)i * e->sw->linesize[1];
        for (x = 0; x < width; x += 2) { row[x] = 80; row[x + 1] = 180; }
    }
    if ((ret = av_hwframe_get_buffer(e->codec->hw_frames_ctx, source, 0)) < 0 ||
        (ret = av_hwframe_transfer_data(source, e->sw, 0)) < 0) goto done;
    if ((ret = import_nv12(e, source, import_frame, 1)) < 0) goto done;
    readback->format = AV_PIX_FMT_NV12;
    readback->width = width;
    readback->height = height;
    if ((ret = av_frame_get_buffer(readback, 32)) < 0 ||
        (ret = av_hwframe_transfer_data(readback, import_frame, 0)) < 0) goto done;
    for (plane = 0; plane < 2; ++plane)
        for (i = 0; i < (plane ? height / 2 : height); ++i)
            if (memcmp(readback->data[plane] + (size_t)i * readback->linesize[plane],
                       e->sw->data[plane] + (size_t)i * e->sw->linesize[plane], width))
            {
                fprintf(stderr, "VA DMA-BUF pixel mismatch: plane %u row %u\n", plane, i);
                ret = AVERROR_INVALIDDATA;
                goto done;
            }
    puts("VA DMA-BUF export, re-import and visible NV12 pixel comparison passed");
    ret = 0;
done:
    av_frame_free(&readback);
    av_frame_free(&import_frame);
    av_frame_free(&source);
    return ret;
}
