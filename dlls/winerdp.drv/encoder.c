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

#include <stdlib.h>
#include "encoder.h"

struct rdp_encoder
{
    const struct rdp_encoder_ops *ops;
    void *context;
};

struct rdp_encoder *rdp_encoder_create(const struct rdp_encoder_ops *ops, const struct rdp_encoder_config *config)
{
    struct rdp_encoder *encoder;

    if (!ops || !ops->create || !ops->destroy || !ops->encode || !config ||
        !(encoder = malloc(sizeof(*encoder)))) return NULL;
    encoder->ops = ops;
    if (!(encoder->context = ops->create(config)))
    {
        free(encoder);
        return NULL;
    }
    return encoder;
}

void rdp_encoder_destroy(struct rdp_encoder *encoder)
{
    if (!encoder) return;
    encoder->ops->destroy(encoder->context);
    free(encoder);
}

int rdp_encoder_encode(struct rdp_encoder *encoder, const struct rdp_encoder_frame *frame,
                       struct rdp_encoder_output *output)
{
    unsigned int type;

    if (!encoder || !frame || !output || (!!frame->cpu == !!frame->gpu)) return -1;
    type = frame->cpu ? RDP_ENCODER_CPU_BGRA : RDP_ENCODER_GPU_DMABUF;
    if (!(encoder->ops->input_types & type)) return -1;
    return encoder->ops->encode(encoder->context, frame, output);
}

unsigned int rdp_encoder_hardware_option(const struct rdp_encoder *encoder)
{
    return encoder && encoder->ops->hardware_option ? encoder->ops->hardware_option(encoder->context) : 0;
}
