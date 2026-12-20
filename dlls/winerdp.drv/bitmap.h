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

#ifndef __WINE_RDP_BITMAP_H
#define __WINE_RDP_BITMAP_H

#include "framebuffer.h"

#define RDP_TILE_WIDTH 64
#define RDP_TILE_HEIGHT 32

int rdp_bitmap_tile_changed(const struct rdp_framebuffer *a, const struct rdp_framebuffer *b,
                            uint32_t x, uint32_t y, uint32_t width, uint32_t height);
size_t rdp_bitmap_pack_tile(const struct rdp_framebuffer *frame, uint32_t x, uint32_t y,
                            uint32_t width, uint32_t height, uint8_t *dest, size_t capacity);

#endif
