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
#include <stdio.h>
#include <string.h>
#include "cursor.h"
#include "ipc.h"

int main(void)
{
    struct rdp_cursor_shape s, copy;
    struct rdp_ipc ipc;
    struct rdp_cursor_position pos = {123, 7, 9}, read_pos;
    /* 3x2, four-byte DIB rows, AND plane followed by XOR plane. */
    const uint8_t mono[16] = {0x80,0,0,0, 0x20,0,0,0, 0x40,0,0,0, 0x20,0,0,0};
    const uint8_t rgba[8] = {1,2,3,128, 4,5,6,255};
    const uint8_t mask[4] = {0xff,0,0,0};

    assert(!rdp_cursor_pack(&s, 0, 2, 0, 0, NULL, mono, 4));
    assert(!rdp_cursor_pack(&s, 97, 2, 0, 0, NULL, mono, 16));
    assert(rdp_cursor_pack(&s, 3, 2, 99, 99, NULL, mono, 4));
    assert(rdp_cursor_valid(&s) && s.bpp == 24 && s.hot_x == 1 && s.hot_y == 1);
    assert(s.and_len == 4 && s.xor_len == 20);
    assert(s.and_bits[0] == 0x20 && s.and_bits[2] == 0x80);
    assert(s.xor_bits[6] == 255 && s.xor_bits[13] == 255 && s.xor_bits[0] == 0);
    assert(rdp_cursor_pack(&s, 2, 1, 0, 0, rgba, mask, 4));
    assert(rdp_cursor_valid(&s) && s.bpp == 32 && s.xor_len == 8 && !s.and_bits[0]);
    assert(!memcmp(s.xor_bits, rgba, 8));
    ++s.xor_len;
    assert(!rdp_cursor_valid(&s));
    --s.xor_len;
    assert(rdp_ipc_start(&ipc));
    assert(rdp_cursor_write(ipc.path, 0, &s, sizeof(s)));
    assert(rdp_cursor_read(ipc.path, 0, &copy, sizeof(copy)));
    assert(!memcmp(&s, &copy, sizeof(s)));
    assert(rdp_cursor_write(ipc.path, 1, &pos, sizeof(pos)));
    assert(rdp_cursor_read(ipc.path, 1, &read_pos, sizeof(read_pos)));
    assert(read_pos.serial == pos.serial && read_pos.x == 7 && read_pos.y == 9);
    rdp_ipc_stop(&ipc);
    puts("cursor packing and mailbox tests passed");
    return 0;
}
