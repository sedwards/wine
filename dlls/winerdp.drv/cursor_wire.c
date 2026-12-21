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
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cursor.h"
#include "ipc.h"

static unsigned int and_stride(unsigned int width) { return (width + 15) / 16 * 2; }
static unsigned int xor_stride(unsigned int width, unsigned int bpp) { return (width * bpp + 15) / 16 * 2; }

int rdp_cursor_valid(const struct rdp_cursor_shape *s)
{
    if (s->magic != RDP_CURSOR_MAGIC || s->kind > RDP_CURSOR_SHAPE) return 0;
    if (s->kind != RDP_CURSOR_SHAPE) return !s->width && !s->height && !s->xor_len && !s->and_len;
    if (!s->width || !s->height || s->width > RDP_CURSOR_MAX || s->height > RDP_CURSOR_MAX ||
        s->hot_x >= s->width || s->hot_y >= s->height || (s->bpp != 24 && s->bpp != 32)) return 0;
    return s->and_len == and_stride(s->width) * s->height &&
           s->xor_len == xor_stride(s->width, s->bpp) * s->height;
}

/* Input DIBs are top-down: BGRA32 or a double-height monochrome AND/XOR
 * bitmap. Preserve legacy XOR semantics with 24bpp when no alpha exists. */
int rdp_cursor_pack(struct rdp_cursor_shape *s, unsigned int width, unsigned int height,
                    unsigned int hot_x, unsigned int hot_y, const uint8_t *color,
                    const uint8_t *mask, unsigned int mask_stride)
{
    unsigned int x, y, row, as, xs, bytes, alpha = 0;
    uint8_t *dst, bit;

    if (!width || !height || width > RDP_CURSOR_MAX || height > RDP_CURSOR_MAX ||
        !mask || mask_stride < (width + 7) / 8) return 0;
    memset(s, 0, sizeof(*s));
    s->magic = RDP_CURSOR_MAGIC;
    s->kind = RDP_CURSOR_SHAPE;
    s->width = width;
    s->height = height;
    s->hot_x = hot_x < width ? hot_x : width / 2;
    s->hot_y = hot_y < height ? hot_y : height / 2;
    if (color)
        for (x = 0; x < width * height; ++x)
            if (color[x * 4 + 3]) { alpha = 1; break; }
    s->bpp = alpha ? 32 : 24;
    bytes = s->bpp / 8;
    as = and_stride(width);
    xs = xor_stride(width, s->bpp);
    s->and_len = as * height;
    s->xor_len = xs * height;
    for (y = 0; y < height; ++y)
    {
        row = height - 1 - y;
        for (x = 0; x < width; ++x)
        {
            bit = 0x80 >> (x % 8);
            dst = s->xor_bits + row * xs + x * bytes;
            if (color)
            {
                memcpy(dst, color + (y * width + x) * 4, bytes);
                /* Alpha cursors use their alpha channel, not legacy AND. */
            }
            else
                memset(dst, mask[(y + height) * mask_stride + x / 8] & bit ? 255 : 0, 3);
            if (!alpha && (mask[y * mask_stride + x / 8] & bit))
                s->and_bits[row * as + x / 8] |= bit;
        }
    }
    return 1;
}

static int cursor_path(const char *endpoint, int position, char path[RDP_IPC_PATH_MAX + 24])
{
    const char *slash = strrchr(endpoint, '/');
    size_t len;
    if (!slash || strcmp(slash, "/socket")) return 0;
    len = slash - endpoint;
    if (len >= RDP_IPC_PATH_MAX) return 0;
    memcpy(path, endpoint, len);
    strcpy(path + len, position ? "/cursor-pos" : "/cursor-shape");
    return 1;
}

static int transfer(int fd, void *data, size_t size, int writing)
{
    unsigned char *ptr = data;
    ssize_t n;
    while (size)
    {
        n = writing ? write(fd, ptr, size) : read(fd, ptr, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        ptr += n;
        size -= n;
    }
    return 1;
}

int rdp_cursor_write(const char *endpoint, int position, const void *data, size_t size)
{
    char path[RDP_IPC_PATH_MAX + 24], tmp[sizeof(path) + 16];
    int fd, ok;
    if (size != (position ? sizeof(struct rdp_cursor_position) : sizeof(struct rdp_cursor_shape)) ||
        !rdp_ipc_valid_path(endpoint) || !cursor_path(endpoint, position, path)) return 0;
    snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
    if ((fd = mkstemp(tmp)) == -1) return 0;
    ok = !fcntl(fd, F_SETFD, FD_CLOEXEC) && transfer(fd, (void *)data, size, 1);
    if (close(fd)) ok = 0;
    if (ok && !rename(tmp, path)) return 1;
    unlink(tmp);
    return 0;
}

int rdp_cursor_read(const char *endpoint, int position, void *data, size_t size)
{
    char path[RDP_IPC_PATH_MAX + 24];
    struct stat st;
    int fd, ok;
    if (size != (position ? sizeof(struct rdp_cursor_position) : sizeof(struct rdp_cursor_shape)) ||
        !cursor_path(endpoint, position, path)) return 0;
    if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) == -1) return 0;
    ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
         !(st.st_mode & 077) && st.st_size == (off_t)size && transfer(fd, data, size, 0);
    close(fd);
    return ok;
}

