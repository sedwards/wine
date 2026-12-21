/*
 * Experimental Wine RDP GPU support.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_RDP_GPU_DMABUF_H
#define __WINE_RDP_GPU_DMABUF_H

#include <va/va.h>

/* Same-display, driver-created NV12 test only. Source is borrowed
 * and must remain alive until the returned surface is destroyed.
 * The caller owns the returned VA surface. Returns VA status. */
VAStatus rdp_vaapi_dmabuf_roundtrip(VADisplay display, VASurfaceID source,
                                  unsigned int width, unsigned int height, int verbose, VASurfaceID *imported);

#endif
