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

/* Standalone native unit test; see tsserver.md for the command. */
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "framebuffer.h"

int main(void)
{
    struct rdp_framebuffer src, dst;
    struct rdp_rect full = {0, 0, 3, 2}, dirty = {-1, 0, 1, 1};
    const uint8_t dib[] = {
        1, 2, 3, 0,  4, 5, 6, 0,  7, 8, 9, 0,  0, 0, 0, 0,
        10, 20, 30, 0,  40, 50, 60, 0,  70, 80, 90, 0,  0, 0, 0, 0
    };
    const uint8_t shape[] = {0xa0, 0x40};
    const uint8_t premul[] = {50, 25, 0, 128};
    const uint8_t mixed[] = {1,2,3,255, 4,5,6,255, 0,0,0,0, 50,25,0,128, 7,8,9,255};
    const uint8_t expected[] = {1,2,3,255, 4,5,6,255, 100,100,100,255,
                                100,75,50,255, 7,8,9,255};

    assert(!rdp_fb_size(0, 1));
    assert(!rdp_fb_size(UINT_MAX, UINT_MAX));
    assert(!rdp_fb_size(8192, 8192));
    assert(rdp_fb_size(1024, 768) == 3145728);
    assert(rdp_fb_init(&src, 3, 2));
    assert(rdp_fb_init(&dst, 4, 3));
    assert(!rdp_fb_update(&src, full, dib, sizeof(dib) - 1, 16, 0, NULL, 0, 0, 0, 0, 255));
    assert(!src.serial);
    assert(rdp_fb_update(&src, full, dib, sizeof(dib), 16, 1, shape, sizeof(shape), 1, 0, 0, 255));
    assert(src.pixels[0] == 10 && src.pixels[3] == 255);
    assert(src.pixels[7] == 0 && src.pixels[8] == 70);
    assert(src.pixels[src.stride + 4] == 4);
    assert(src.damage.right == 3 && src.damage.bottom == 2);
    rdp_fb_clear_damage(&src);
    assert(rdp_fb_update(&src, dirty, dib, sizeof(dib), 16, 0, NULL, 0, 0, 0, 0, 255));
    assert(src.pixels[0] == 1 && src.pixels[8] == 70);
    assert(src.damage.left == 0 && src.damage.right == 1);
    rdp_fb_clear(&dst, 100, 100, 100);
    rdp_fb_clear_damage(&dst);
    rdp_fb_blit(&dst, &src, full, -1, 1);
    assert(dst.pixels[dst.stride] == 100);
    assert(dst.pixels[dst.stride + 4] == 70);
    assert(dst.damage.left == 0 && dst.damage.top == 1 && dst.damage.right == 2);
    rdp_fb_clear_damage(&dst);
    rdp_fb_blit(&dst, &src, full, INT_MIN, INT_MAX);
    assert(!dst.damage.right);
    rdp_fb_destroy(&src);

    assert(rdp_fb_init(&src, 1, 1));
    full.right = full.bottom = 1;
    assert(rdp_fb_update(&src, full, premul, sizeof(premul), 4, 0, NULL, 0, 0, 0, 1, 128));
    assert(src.pixels[0] == 25 && src.pixels[3] == 64);
    rdp_fb_clear(&dst, 100, 100, 100);
    rdp_fb_blit(&dst, &src, full, 0, 0);
    assert(dst.pixels[0] == 100 && dst.pixels[1] == 88 && dst.pixels[2] == 75 && dst.pixels[3] == 255);
    rdp_fb_destroy(&src);
    rdp_fb_destroy(&dst);
    assert(!src.pixels && !dst.pixels);

    /* Opaque runs separated by transparent and translucent pixels. */
    assert(rdp_fb_init(&src, 5, 1));
    assert(rdp_fb_init(&dst, 5, 1));
    full.right = 5;
    assert(rdp_fb_update(&src, full, mixed, sizeof(mixed), sizeof(mixed), 0,
                         NULL, 0, 0, 0, 1, 255));
    rdp_fb_clear(&dst, 100, 100, 100);
    rdp_fb_blit(&dst, &src, full, 0, 0);
    assert(!memcmp(dst.pixels, expected, sizeof(expected)));
    /* The opaque DIB path must ignore arbitrary source alpha bytes. */
    assert(rdp_fb_update(&src, full, mixed, sizeof(mixed), sizeof(mixed), 0,
                         NULL, 0, 0, 0, 0, 255));
    for (unsigned int i = 0; i < 5; ++i)
    {
        assert(!memcmp(src.pixels + i * 4, mixed + i * 4, 3));
        assert(src.pixels[i * 4 + 3] == 255);
    }
    rdp_fb_destroy(&src);
    rdp_fb_destroy(&dst);
    /* Consecutive publication copies accumulate disjoint dirty bounds.
     * A consumer can copy the union without changing frame serials. */
    assert(rdp_fb_init(&src, 8, 8));
    assert(rdp_fb_init(&dst, 8, 8));
    rdp_fb_clear(&src, 1, 2, 3);
    assert(rdp_fb_copy_rect(&dst, &src, (struct rdp_rect){1, 1, 3, 3}));
    assert(rdp_fb_copy_rect(&dst, &src, (struct rdp_rect){5, 4, 7, 6}));
    assert(dst.damage.left == 1 && dst.damage.top == 1 && dst.damage.right == 7 && dst.damage.bottom == 6);
    assert(dst.serial == 0);
    assert(!memcmp(dst.pixels + dst.stride + 4, src.pixels + src.stride + 4, 8));
    assert(dst.pixels[0] == 0 && dst.pixels[3] == 0);
    assert(!rdp_fb_copy_rect(&dst, &src, (struct rdp_rect){-1, 0, 4, 4}));
    assert(!rdp_fb_copy_rect(&dst, &src, (struct rdp_rect){0, 0, 9, 8}));
    rdp_fb_clear_damage(&dst);
    assert(!dst.damage.right);
    rdp_fb_destroy(&src);
    rdp_fb_destroy(&dst);
    puts("RDP framebuffer tests passed");
    return 0;
}
