/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 */

#ifndef __WINE_RDP_COMPOSITOR_H
#define __WINE_RDP_COMPOSITOR_H

#include "rdpdrv.h"
#include "shared_surface.h"

struct rdp_compositor
{
    HWND desktop;
    struct rdp_ipc ipc;
    struct rdp_framebuffer frame, scratch, background;
    struct rdp_shared_surface surfaces[RDP_IPC_MAX_SURFACES];
    size_t mapped_bytes;
};

int rdp_compositor_start(struct rdp_compositor *comp, HWND desktop, UINT width, UINT height);
void rdp_compositor_stop(struct rdp_compositor *comp);
int rdp_compositor_tick(struct rdp_compositor *comp);

#endif
