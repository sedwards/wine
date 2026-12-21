/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_RDP_ENCODER_H
#define __WINE_RDP_ENCODER_H

#include "framebuffer.h"

struct rdp_gpu_surface;
struct rdp_encoder_output; /* backend output adapter; transport owns packet framing */
struct rdp_encoder;

#define RDP_ENCODER_CPU_BGRA 1u
#define RDP_ENCODER_GPU_DMABUF 2u

struct rdp_encoder_config
{
    uint32_t width, height;
    unsigned int fps, bitrate;
    int hardware, video_content;
};

struct rdp_encoder_frame
{
    const struct rdp_framebuffer *cpu;
    const struct rdp_gpu_surface *gpu;
    struct rdp_rect rect;
    unsigned int bitrate;
    int full, avc444;
};

/* Single caller at a time. An encoded result may borrow backend storage
 * until the next encode/destroy; the owner must retire it first.
 * Encode return values: -1 error, 0 unchanged, 1 packet, 2 reset needed. */
struct rdp_encoder_ops
{
    unsigned int input_types;
    void *(*create)(const struct rdp_encoder_config *config);
    void (*destroy)(void *context);
    int (*encode)(void *context, const struct rdp_encoder_frame *frame, struct rdp_encoder_output *output);
    unsigned int (*hardware_option)(void *context);
};

struct rdp_encoder *rdp_encoder_create(const struct rdp_encoder_ops *ops, const struct rdp_encoder_config *config);
void rdp_encoder_destroy(struct rdp_encoder *encoder);
int rdp_encoder_encode(struct rdp_encoder *encoder, const struct rdp_encoder_frame *frame,
                       struct rdp_encoder_output *output);
unsigned int rdp_encoder_hardware_option(const struct rdp_encoder *encoder);

#endif
