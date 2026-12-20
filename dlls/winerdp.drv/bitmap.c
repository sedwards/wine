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

#if 0
#pragma makedep unix
#endif

#ifndef RDP_FRAMEBUFFER_STANDALONE
#include "config.h"
#endif

#include <string.h>

#include "bitmap.h"

static int valid_tile(const struct rdp_framebuffer *frame, uint32_t x, uint32_t y,
                      uint32_t width, uint32_t height)
{
    return frame && frame->pixels && frame->width && frame->height &&
           frame->width <= RDP_FB_MAX_DIMENSION && frame->height <= RDP_FB_MAX_DIMENSION &&
           frame->stride >= (size_t)frame->width * 4 &&
           frame->stride <= frame->size / frame->height &&
           width && height && width <= RDP_TILE_WIDTH && height <= RDP_TILE_HEIGHT &&
           x < frame->width && y < frame->height &&
           width <= frame->width - x && height <= frame->height - y;
}

int rdp_bitmap_tile_changed(const struct rdp_framebuffer *a, const struct rdp_framebuffer *b,
                            uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    uint32_t row;

    if (!valid_tile(a, x, y, width, height) || !valid_tile(b, x, y, width, height)) return 0;
    for (row = y; row < y + height; ++row)
        if (memcmp(a->pixels + (size_t)row * a->stride + x * 4,
                   b->pixels + (size_t)row * b->stride + x * 4, width * 4)) return 1;
    return 0;
}

/* Classic RDP raw bitmaps are bottom-up, with rows aligned to 4 bytes.
 * A BGRA8888 row already satisfies this alignment at every tile width. */
size_t rdp_bitmap_pack_tile(const struct rdp_framebuffer *frame, uint32_t x, uint32_t y,
                            uint32_t width, uint32_t height, uint8_t *dest, size_t capacity)
{
    uint32_t row;
    size_t size;

    if (!dest || !valid_tile(frame, x, y, width, height)) return 0;
    size = (size_t)width * height * 4;
    if (capacity < size) return 0;
    for (row = 0; row < height; ++row)
        memcpy(dest + (size_t)row * width * 4,
               frame->pixels + (size_t)(y + height - 1 - row) * frame->stride + x * 4, width * 4);
    return size;
}
