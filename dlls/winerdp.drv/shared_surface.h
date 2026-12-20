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

#ifndef __WINE_RDP_SHARED_SURFACE_H
#define __WINE_RDP_SHARED_SURFACE_H

#include "framebuffer.h"
#include "ipc.h"

/* Immutable dimensions/identity are in the descriptor message. The
 * following fixed-size header and pixels are protected by flock. */
struct rdp_shared_header
{
    uint64_t serial;
    struct rdp_rect rect;
    struct rdp_rect damage; /* local pixel bounds for the immediately preceding serial */
    uint32_t visible, initialized, destroyed, reserved;
};

struct rdp_shared_surface
{
    int fd, reader_fd;
    size_t length;
    struct rdp_surface_message message;
    struct rdp_shared_header *header;
    struct rdp_framebuffer fb; /* borrowed pixels; never rdp_fb_destroy() */
};

/* Only consecutive serials with valid local bounds can use partial damage. */
int rdp_shared_damage(const struct rdp_shared_header *old, const struct rdp_shared_header *next,
                      uint32_t width, uint32_t height, struct rdp_rect *damage);
void rdp_shared_init(struct rdp_shared_surface *surface);
int rdp_shared_create(struct rdp_shared_surface *surface, const char *path,
                      uint32_t hwnd, uint32_t pid, uint64_t generation,
                      uint32_t width, uint32_t height);
int rdp_shared_open(struct rdp_shared_surface *surface, const struct rdp_surface_message *message, int fd);
int rdp_shared_lock(struct rdp_shared_surface *surface, int write);
void rdp_shared_unlock(struct rdp_shared_surface *surface);
void rdp_shared_close(struct rdp_shared_surface *surface);

#endif
