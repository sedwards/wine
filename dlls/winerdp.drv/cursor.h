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

#ifndef __WINE_RDP_CURSOR_H
#define __WINE_RDP_CURSOR_H

#include <stdint.h>
#include <stddef.h>

#define RDP_CURSOR_MAGIC 0x43504452u
#define RDP_CURSOR_MAX 96
enum rdp_cursor_kind { RDP_CURSOR_DEFAULT, RDP_CURSOR_HIDDEN, RDP_CURSOR_SHAPE };
/* Fixed-size local mailbox, no pointer or native handle crosses processes.
 * RDP scanlines are bottom-up, padded to two bytes. */
struct rdp_cursor_shape
{
    uint32_t magic, kind, width, height, hot_x, hot_y, bpp, xor_len, and_len;
    uint8_t xor_bits[RDP_CURSOR_MAX * RDP_CURSOR_MAX * 4];
    uint8_t and_bits[RDP_CURSOR_MAX * ((RDP_CURSOR_MAX + 15) / 16 * 2)];
};
struct rdp_cursor_position
{
    uint64_t serial;
    int32_t x, y;
};

int rdp_cursor_pack(struct rdp_cursor_shape *shape, unsigned int width, unsigned int height,
                    unsigned int hot_x, unsigned int hot_y, const uint8_t *color,
                    const uint8_t *mask, unsigned int mask_stride);
int rdp_cursor_valid(const struct rdp_cursor_shape *shape);
int rdp_cursor_write(const char *endpoint, int position, const void *data, size_t size);
int rdp_cursor_read(const char *endpoint, int position, void *data, size_t size);
#endif
