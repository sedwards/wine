/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_RDP_ENCODER_FREERDP_H
#define __WINE_RDP_ENCODER_FREERDP_H

/* Include after FreeRDP RDPGFX and codec headers, never in Wine PE code. */
#include "encoder.h"

#define RDP_GFX_MAX_FRAME_BYTES (16u * 1024 * 1024)

struct rdp_encoder_output
{
    RDPGFX_AVC420_BITMAP_STREAM avc;
    RDPGFX_AVC444_BITMAP_STREAM avc444;
    size_t payload;
};

extern const struct rdp_encoder_ops rdp_encoder_freerdp_ops;
void rdp_encoder_freerdp_release(struct rdp_encoder_output *output);

#endif
