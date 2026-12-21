/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#if 0
#pragma makedep unix
#endif

#ifndef RDP_GPU_STANDALONE
#include "config.h"
#endif

#ifdef HAVE_FREERDP_GFX
#include <stdio.h>
#include <string.h>

/* Keep WinPR and Wine ABI types in separate translation units. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <freerdp/freerdp.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/h264.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "encoder_freerdp.h"

static H264_CONTEXT *freerdp_try_encoder(const struct rdp_encoder_config *config, int hardware)
{
    H264_CONTEXT *encoder = h264_context_new(TRUE);

    if (encoder &&
        (!h264_context_set_option(encoder, H264_CONTEXT_OPTION_HW_ACCEL, hardware) ||
         !h264_context_set_option(encoder, H264_CONTEXT_OPTION_RATECONTROL, H264_RATECONTROL_VBR) ||
         !h264_context_set_option(encoder, H264_CONTEXT_OPTION_BITRATE, config->bitrate) ||
         !h264_context_set_option(encoder, H264_CONTEXT_OPTION_FRAMERATE, config->fps) ||
         !h264_context_set_option(encoder, H264_CONTEXT_OPTION_USAGETYPE,
                                  config->video_content ? H264_CAMERA_VIDEO_REAL_TIME : H264_SCREEN_CONTENT_REAL_TIME) ||
         !h264_context_reset(encoder, config->width, config->height)))
    {
        h264_context_free(encoder);
        encoder = NULL;
    }
    return encoder;
}

static void *freerdp_create(const struct rdp_encoder_config *config)
{
    H264_CONTEXT *encoder = freerdp_try_encoder(config, config->hardware);

    if (!encoder && config->hardware)
    {
        fprintf(stderr, "winerdp: hardware encoder request failed, trying software H.264\n");
        encoder = freerdp_try_encoder(config, 0);
    }
    return encoder;
}

static void freerdp_destroy(void *context)
{
    h264_context_free(context);
}

static unsigned int freerdp_hardware_option(void *context)
{
    return h264_context_get_option(context, H264_CONTEXT_OPTION_HW_ACCEL);
}

static int freerdp_encode(void *context, const struct rdp_encoder_frame *frame, struct rdp_encoder_output *output)
{
    H264_CONTEXT *encoder = context;
    const struct rdp_framebuffer *snapshot = frame->cpu;
    RECTANGLE_16 rect = {frame->rect.left, frame->rect.top, frame->rect.right, frame->rect.bottom};
    int result = -1;
    INT32 encoded;

    if (h264_context_get_option(encoder, H264_CONTEXT_OPTION_BITRATE) != frame->bitrate &&
        !h264_context_set_option(encoder, H264_CONTEXT_OPTION_BITRATE, frame->bitrate)) goto done;
    if (frame->avc444)
    {
        RDPGFX_AVC444_BITMAP_STREAM *avc = &output->avc444;
        RDPGFX_AVC420_BITMAP_STREAM *first = &avc->bitstream[0], *second = &avc->bitstream[1];
        uint64_t first_size, second_size;

        /* AVC444 v1 is supported by RDPGFX 10.x. A chroma-only result
         * comes back in the auxiliary slot but the wire format always
         * uses bitstream[0] for the first (or only) stream. */
        encoded = avc444_compress(encoder, snapshot->pixels, PIXEL_FORMAT_BGRX32,
                                  snapshot->stride, snapshot->width, snapshot->height, 1, &rect,
                                  &avc->LC, &first->data, &first->length, &second->data, &second->length,
                                  &first->meta, &second->meta);
        if (encoded < 0) goto done;
        if (!encoded)
        {
            result = !frame->full && !first->meta.numRegionRects && !second->meta.numRegionRects ? 0 : 2;
            goto done;
        }
        if (avc->LC > 2) goto done;
        if (avc->LC == 2)
        {
            free_h264_metablock(&first->meta);
            *first = *second;
            memset(second, 0, sizeof(*second));
        }
        if (!first->data || !first->length || !first->meta.numRegionRects ||
            (!avc->LC && (!second->data || !second->length || !second->meta.numRegionRects)) ||
            (frame->full && avc->LC))
        {
            result = 2;
            goto done;
        }
        first_size = 4 + 10ULL * first->meta.numRegionRects + first->length;
        second_size = avc->LC ? 0 : 4 + 10ULL * second->meta.numRegionRects + second->length;
        if (first_size >= (1ULL << 30) || first_size + second_size + 4 > RDP_GFX_MAX_FRAME_BYTES) goto done;
        avc->cbAvc420EncodedBitstream1 = (UINT32)first_size;
        output->payload = (size_t)(first_size + second_size + 4);
        result = 1;
    }
    else
    {
        encoded = avc420_compress(encoder, snapshot->pixels, PIXEL_FORMAT_BGRX32,
                                  snapshot->stride, snapshot->width, snapshot->height, &rect,
                                  &output->avc.data, &output->avc.length, &output->avc.meta);
        if (encoded < 0) goto done;
        if (!encoded && !output->avc.meta.numRegionRects && !frame->full) result = 0;
        else if (!encoded || !output->avc.length || !output->avc.data || !output->avc.meta.numRegionRects) result = 2;
        else
        {
            uint64_t bytes = 4 + 10ULL * output->avc.meta.numRegionRects + output->avc.length;
            if (bytes > RDP_GFX_MAX_FRAME_BYTES) goto done;
            output->payload = (size_t)bytes;
            result = 1;
        }
    }
done:
    return result;
}

void rdp_encoder_freerdp_release(struct rdp_encoder_output *output)
{
    free_h264_metablock(&output->avc.meta);
    free_h264_metablock(&output->avc444.bitstream[0].meta);
    free_h264_metablock(&output->avc444.bitstream[1].meta);
    memset(output, 0, sizeof(*output));
}

const struct rdp_encoder_ops rdp_encoder_freerdp_ops =
{
    RDP_ENCODER_CPU_BGRA,
    freerdp_create,
    freerdp_destroy,
    freerdp_encode,
    freerdp_hardware_option
};
#endif
