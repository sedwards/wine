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

#include "config.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rdpdrv.h"
#include "ntgdi.h"
#include "cursor.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

static BOOL read_cursor_bitmap(HDC dc, HBITMAP bitmap, unsigned int width,
                               unsigned int height, unsigned int bpp, void *bits)
{
    struct { BITMAPINFOHEADER header; RGBQUAD colors[2]; } info = {0};

    info.header.biSize = sizeof(info.header);
    info.header.biWidth = width;
    info.header.biHeight = -(LONG)height;
    info.header.biPlanes = 1;
    info.header.biBitCount = bpp;
    info.header.biCompression = BI_RGB;
    return NtGdiGetDIBitsInternal(dc, bitmap, 0, height, bits, (BITMAPINFO *)&info,
                                DIB_RGB_COLORS, 0, 0) == height;
}

void rdp_set_cursor(HWND hwnd, HCURSOR handle)
{
    char path[RDP_IPC_PATH_MAX];
    struct rdp_cursor_shape shape = { .magic = RDP_CURSOR_MAGIC, .kind = RDP_CURSOR_DEFAULT };
    ICONINFO info = {0};
    BITMAP bm;
    unsigned int width, height, stride, mask_height;
    uint8_t *mask = NULL, *color = NULL;
    HDC dc = 0;

    if (!rdp_get_session_path(path)) return;
    if (!handle) { shape.kind = RDP_CURSOR_HIDDEN; goto publish; }
    if (!NtUserGetIconInfo(handle, &info, NULL, NULL, NULL, 0)) goto publish;
    if (!NtGdiExtGetObjectW(info.hbmMask, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0)
        goto done;
    width = bm.bmWidth;
    mask_height = bm.bmHeight;
    height = info.hbmColor ? mask_height : mask_height / 2;
    if (!width || !height || width > RDP_CURSOR_MAX || height > RDP_CURSOR_MAX ||
        (!info.hbmColor && mask_height != height * 2)) goto done;
    stride = (width + 31) / 32 * 4;
    if (!(mask = malloc(stride * mask_height)) || !(dc = NtGdiCreateCompatibleDC(0))) goto done;
    if (!read_cursor_bitmap(dc, info.hbmMask, width, mask_height, 1, mask)) goto done;
    if (info.hbmColor)
    {
        if (!(color = malloc(width * height * 4)) ||
            !read_cursor_bitmap(dc, info.hbmColor, width, height, 32, color)) goto done;
    }
    rdp_cursor_pack(&shape, width, height, info.xHotspot, info.yHotspot, color, mask, stride);
done:
    free(color);
    free(mask);
    if (dc) NtGdiDeleteObjectApp(dc);
    if (info.hbmColor) NtGdiDeleteObjectApp(info.hbmColor);
    if (info.hbmMask) NtGdiDeleteObjectApp(info.hbmMask);
publish:
    if (!rdp_cursor_write(path, 0, &shape, sizeof(shape)))
        TRACE("could not publish RDP cursor for hwnd %p\n", hwnd);
}

BOOL rdp_set_cursor_pos(INT x, INT y)
{
    struct rdp_cursor_position pos;
    struct timespec ts;
    char path[RDP_IPC_PATH_MAX];

    /* The server already changed the logical cursor. A client may not
     * support warping (notably Wayland), so never fail the Windows API. */
    if (rdp_get_session_path(path) && !clock_gettime(CLOCK_MONOTONIC, &ts))
    {
        pos.serial = (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
        pos.x = x;
        pos.y = y;
        rdp_cursor_write(path, 1, &pos, sizeof(pos));
    }
    return TRUE;
}
