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

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "framebuffer.h"
#include "gpu_surface.h"

int rdp_gpu_layout_valid(const struct rdp_gpu_layout *l)
{
    uint64_t ends[RDP_GPU_MAX_PLANES], total = 0;
    uint32_t i, j, rows, row_bytes, used = 0;

    if (!l || l->version != RDP_GPU_LAYOUT_VERSION || !l->generation ||
        !l->width || !l->height || l->width > RDP_FB_MAX_DIMENSION || l->height > RDP_FB_MAX_DIMENSION ||
        !l->object_count || l->object_count > RDP_GPU_MAX_OBJECTS) return 0;
    switch (l->format)
    {
    case RDP_GPU_XRGB8888:
    case RDP_GPU_ARGB8888:
        if (l->plane_count != 1) return 0;
        break;
    case RDP_GPU_NV12:
        if (l->plane_count != 2 || (l->width & 1) || (l->height & 1)) return 0;
        break;
    default:
        return 0;
    }
    for (i = 0; i < l->object_count; ++i)
    {
        if (!l->object_size[i] || l->object_size[i] > RDP_FB_MAX_BYTES - total) return 0;
        total += l->object_size[i];
    }
    for (i = 0; i < l->plane_count; ++i)
    {
        const struct rdp_gpu_plane *p = &l->planes[i];

        rows = i ? l->height / 2 : l->height;
        row_bytes = l->format == RDP_GPU_NV12 ? l->width : l->width * 4;
        if (p->object >= l->object_count || p->modifier != RDP_GPU_MOD_LINEAR ||
            p->stride < row_bytes || p->offset > l->object_size[p->object]) return 0;
        /* Bounds are checked before addition; rows and stride fit uint64_t. */
        if ((uint64_t)p->stride * (rows - 1) + row_bytes > l->object_size[p->object] - p->offset) return 0;
        ends[i] = p->offset + (uint64_t)p->stride * (rows - 1) + row_bytes;
        for (j = 0; j < i; ++j)
            if (p->object == l->planes[j].object && p->offset < ends[j] && l->planes[j].offset < ends[i])
                return 0;
        used |= 1u << p->object;
    }
    return used == (1u << l->object_count) - 1;
}

void rdp_gpu_surface_init(struct rdp_gpu_surface *surface)
{
    unsigned int i;

    memset(surface, 0, sizeof(*surface));
    for (i = 0; i < RDP_GPU_MAX_OBJECTS; ++i) surface->objects[i] = -1;
    surface->acquire_fence = -1;
}

void rdp_gpu_surface_close(struct rdp_gpu_surface *surface)
{
    unsigned int i;

    for (i = 0; i < RDP_GPU_MAX_OBJECTS; ++i)
        if (surface->objects[i] >= 0) close(surface->objects[i]);
    if (surface->acquire_fence >= 0) close(surface->acquire_fence);
    rdp_gpu_surface_init(surface);
}

int rdp_gpu_surface_acquire(struct rdp_gpu_surface *surface, const struct rdp_gpu_layout *layout,
                            const int *objects, size_t count, int acquire_fence)
{
    struct rdp_gpu_surface next;
    struct stat st;
    unsigned int i, j;

    if (!surface || surface->layout.object_count || surface->acquire_fence != -1 ||
        !rdp_gpu_layout_valid(layout) || !objects || count != layout->object_count || acquire_fence < -1) return 0;
    for (i = 0; i < RDP_GPU_MAX_OBJECTS; ++i)
        if (surface->objects[i] != -1) return 0;
    rdp_gpu_surface_init(&next);
    next.layout = *layout;
    for (i = 0; i < count; ++i)
    {
        /* Reject duplicate slots; use one object index for shared planes.
         * Verify the duplicated FD, not the borrowed number after a race. */
        for (j = 0; j < i; ++j) if (objects[i] == objects[j]) goto failed;
        if (objects[i] == acquire_fence || (next.objects[i] = fcntl(objects[i], F_DUPFD_CLOEXEC, 0)) == -1 ||
            fstat(next.objects[i], &st) || st.st_size <= 0 || (uint64_t)st.st_size < layout->object_size[i])
            goto failed;
    }
    if (acquire_fence >= 0 && (next.acquire_fence = fcntl(acquire_fence, F_DUPFD_CLOEXEC, 0)) == -1) goto failed;
    *surface = next;
    return 1;
failed:
    rdp_gpu_surface_close(&next);
    return 0;
}

int rdp_gpu_surface_ready(const struct rdp_gpu_surface *surface)
{
    struct pollfd pfd;
    int ret;

    if (!surface || !surface->layout.object_count) return -1;
    if (surface->acquire_fence == -1) return 1;
    pfd.fd = surface->acquire_fence;
    pfd.events = POLLIN;
    pfd.revents = 0;
    do ret = poll(&pfd, 1, 0); while (ret < 0 && errno == EINTR);
    if (ret < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
    return !!(pfd.revents & POLLIN);
}
