/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_RDP_GPU_SURFACE_H
#define __WINE_RDP_GPU_SURFACE_H

#include <stdint.h>
#include <stddef.h>

#define RDP_GPU_MAX_PLANES 4
#define RDP_GPU_MAX_OBJECTS 4
#define RDP_GPU_LAYOUT_VERSION 1
#define RDP_GPU_FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define RDP_GPU_XRGB8888 RDP_GPU_FOURCC('X','R','2','4')
#define RDP_GPU_ARGB8888 RDP_GPU_FOURCC('A','R','2','4')
#define RDP_GPU_NV12 RDP_GPU_FOURCC('N','V','1','2')
#define RDP_GPU_MOD_LINEAR UINT64_C(0)

/* Local descriptor contract only, NOT a serialized IPC structure.
 * Object indices reference the accompanying descriptor array, never
 * process-local FD numbers. Initial validation supports linear layouts. */
struct rdp_gpu_plane
{
    uint32_t object, stride;
    uint64_t offset, modifier;
};

struct rdp_gpu_layout
{
    uint32_t version, width, height, format, plane_count, object_count;
    uint64_t generation;
    uint64_t object_size[RDP_GPU_MAX_OBJECTS];
    struct rdp_gpu_plane planes[RDP_GPU_MAX_PLANES];
};

struct rdp_gpu_surface
{
    struct rdp_gpu_layout layout;
    int objects[RDP_GPU_MAX_OBJECTS];
    int acquire_fence;
};

int rdp_gpu_layout_valid(const struct rdp_gpu_layout *layout);
void rdp_gpu_surface_init(struct rdp_gpu_surface *surface);
/* Duplicate borrowed descriptors into an initialized empty surface.
 * On failure no ownership changes. No DMA-BUF import or fence-type
 * authentication is performed here; an actual importer must verify it. */
int rdp_gpu_surface_acquire(struct rdp_gpu_surface *surface, const struct rdp_gpu_layout *layout,
                            const int *objects, size_t count, int acquire_fence);
void rdp_gpu_surface_close(struct rdp_gpu_surface *surface);
/* Nonblocking acquire check: 1 ready, 0 pending, -1 invalid/error. */
int rdp_gpu_surface_ready(const struct rdp_gpu_surface *surface);

#endif
