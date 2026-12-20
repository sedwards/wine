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

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "bitmap.h"

int main(void)
{
    struct rdp_framebuffer a = {0}, b = {0};
    uint8_t pixels[4 * 4 * 3], other[4 * 4 * 3], packed[64];
    unsigned int i;

    for (i = 0; i < sizeof(pixels); ++i) pixels[i] = i;
    memcpy(other, pixels, sizeof(other));
    a.width = b.width = 3;
    a.height = b.height = 3;
    a.stride = b.stride = 16; /* exercise padded source rows */
    a.size = b.size = sizeof(pixels);
    a.pixels = pixels;
    b.pixels = other;
    assert(!rdp_bitmap_tile_changed(&a, &b, 1, 0, 2, 3));
    other[16 + 4] ^= 1;
    assert(rdp_bitmap_tile_changed(&a, &b, 1, 0, 2, 3));
    assert(!rdp_bitmap_tile_changed(&a, &b, 0, 0, 1, 3));
    memset(packed, 0xaa, sizeof(packed));
    assert(rdp_bitmap_pack_tile(&a, 1, 0, 2, 3, packed, sizeof(packed)) == 24);
    assert(!memcmp(packed, pixels + 36, 8));
    assert(!memcmp(packed + 8, pixels + 20, 8));
    assert(!memcmp(packed + 16, pixels + 4, 8));
    assert(packed[24] == 0xaa);
    assert(!rdp_bitmap_pack_tile(&a, 1, 0, 2, 3, packed, 23));
    assert(!rdp_bitmap_pack_tile(&a, UINT_MAX, 0, 1, 1, packed, sizeof(packed)));
    assert(!rdp_bitmap_pack_tile(&a, 2, 0, 2, 1, packed, sizeof(packed)));
    assert(!rdp_bitmap_pack_tile(&a, 0, 0, 0, 1, packed, sizeof(packed)));
    a.size--;
    assert(!rdp_bitmap_pack_tile(&a, 0, 0, 1, 1, packed, sizeof(packed)));
    puts("RDP bitmap tile tests passed");
    return 0;
}
