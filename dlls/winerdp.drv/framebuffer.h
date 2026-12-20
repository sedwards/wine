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

#ifndef __WINE_RDP_FRAMEBUFFER_H
#define __WINE_RDP_FRAMEBUFFER_H

#include <stddef.h>
#include <stdint.h>

/* Independent of Wine and WinPR ABI types. Pixels are top-down,
 * premultiplied BGRA bytes; the final desktop is opaque. */
#define RDP_FB_MAX_DIMENSION 8192
#define RDP_FB_MAX_BYTES (64u * 1024 * 1024)

struct rdp_rect
{
    int32_t left, top, right, bottom;
};

struct rdp_framebuffer
{
    uint32_t width, height;
    size_t stride, size;
    uint8_t *pixels;
    struct rdp_rect damage;
    uint64_t serial;
};

size_t rdp_fb_size(uint32_t width, uint32_t height);
int rdp_fb_init(struct rdp_framebuffer *fb, uint32_t width, uint32_t height);
void rdp_fb_destroy(struct rdp_framebuffer *fb);
void rdp_fb_clear(struct rdp_framebuffer *fb, uint8_t blue, uint8_t green, uint8_t red);
void rdp_fb_clear_damage(struct rdp_framebuffer *fb);
/* Copy an identically sized framebuffer region and accumulate its damage.
 * Does not advance the serial; the caller assigns the source serial. */
int rdp_fb_copy_rect(struct rdp_framebuffer *dst, const struct rdp_framebuffer *src,
                     struct rdp_rect rect);
int rdp_fb_update(struct rdp_framebuffer *fb, struct rdp_rect dirty,
                  const void *bits, size_t size, size_t stride, int bottom_up,
                  const void *shape, size_t shape_size, size_t shape_stride, int shape_bottom_up,
                  int per_pixel_alpha, uint8_t opacity);
void rdp_fb_blit(struct rdp_framebuffer *dst, const struct rdp_framebuffer *src,
                 struct rdp_rect rect, int32_t x, int32_t y);

#endif
