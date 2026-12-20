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

#include <stdlib.h>
#include <string.h>

#include "framebuffer.h"

static int empty(struct rdp_rect r)
{
    return r.left >= r.right || r.top >= r.bottom;
}

static struct rdp_rect bounds(const struct rdp_framebuffer *fb)
{
    struct rdp_rect r = {0, 0, fb->width, fb->height};
    return r;
}

static struct rdp_rect intersect(struct rdp_rect a, struct rdp_rect b)
{
    if (a.left < b.left) a.left = b.left;
    if (a.top < b.top) a.top = b.top;
    if (a.right > b.right) a.right = b.right;
    if (a.bottom > b.bottom) a.bottom = b.bottom;
    return a;
}

static void damage(struct rdp_framebuffer *fb, struct rdp_rect r)
{
    if (empty(r)) return;
    if (empty(fb->damage)) fb->damage = r;
    else
    {
        if (r.left < fb->damage.left) fb->damage.left = r.left;
        if (r.top < fb->damage.top) fb->damage.top = r.top;
        if (r.right > fb->damage.right) fb->damage.right = r.right;
        if (r.bottom > fb->damage.bottom) fb->damage.bottom = r.bottom;
    }
    ++fb->serial;
}

size_t rdp_fb_size(uint32_t width, uint32_t height)
{
    if (!width || !height || width > RDP_FB_MAX_DIMENSION || height > RDP_FB_MAX_DIMENSION)
        return 0;
    if (height > RDP_FB_MAX_BYTES / 4 / width) return 0;
    return (size_t)width * height * 4;
}

/* Initialize an empty framebuffer. Do not call on a live allocation. */
int rdp_fb_init(struct rdp_framebuffer *fb, uint32_t width, uint32_t height)
{
    size_t size = rdp_fb_size(width, height);

    memset(fb, 0, sizeof(*fb));
    if (!size || !(fb->pixels = calloc(1, size))) return 0;
    fb->width = width;
    fb->height = height;
    fb->stride = (size_t)width * 4;
    fb->size = size;
    return 1;
}

void rdp_fb_destroy(struct rdp_framebuffer *fb)
{
    free(fb->pixels);
    memset(fb, 0, sizeof(*fb));
}

void rdp_fb_clear_damage(struct rdp_framebuffer *fb)
{
    memset(&fb->damage, 0, sizeof(fb->damage));
}

int rdp_fb_copy_rect(struct rdp_framebuffer *dst, const struct rdp_framebuffer *src,
                     struct rdp_rect rect)
{
    size_t offset, bytes;
    int y;

    if (!dst->pixels || !src->pixels || dst->width != src->width || dst->height != src->height ||
        dst->stride != src->stride || dst->size != src->size ||
        rect.left < 0 || rect.top < 0 || rect.right > (int32_t)src->width ||
        rect.bottom > (int32_t)src->height || empty(rect)) return 0;
    bytes = (rect.right - rect.left) * 4;
    for (y = rect.top; y < rect.bottom; ++y)
    {
        offset = (size_t)y * dst->stride + rect.left * 4;
        memcpy(dst->pixels + offset, src->pixels + offset, bytes);
    }
    /* Union changes without altering the producer's frame sequence. */
    if (empty(dst->damage)) dst->damage = rect;
    else
    {
        if (rect.left < dst->damage.left) dst->damage.left = rect.left;
        if (rect.top < dst->damage.top) dst->damage.top = rect.top;
        if (rect.right > dst->damage.right) dst->damage.right = rect.right;
        if (rect.bottom > dst->damage.bottom) dst->damage.bottom = rect.bottom;
    }
    return 1;
}

void rdp_fb_clear(struct rdp_framebuffer *fb, uint8_t blue, uint8_t green, uint8_t red)
{
    size_t i;

    for (i = 0; i < fb->size; i += 4)
    {
        fb->pixels[i] = blue;
        fb->pixels[i + 1] = green;
        fb->pixels[i + 2] = red;
        fb->pixels[i + 3] = 255;
    }
    damage(fb, bounds(fb));
}

static unsigned int mul_alpha(unsigned int value, unsigned int alpha)
{
    return (value * alpha + 127) / 255;
}

/* The input is a 32-bpp DIB of the same dimensions as the cache.
 * Per-pixel alpha DIBs use premultiplied components; ordinary DIBs
 * ignore the high byte. A 1-bpp shape mask uses MSB-first pixels. */
int rdp_fb_update(struct rdp_framebuffer *fb, struct rdp_rect dirty,
                  const void *bits, size_t size, size_t stride, int bottom_up,
                  const void *shape, size_t shape_size, size_t shape_stride, int shape_bottom_up,
                  int per_pixel_alpha, uint8_t opacity)
{
    const uint8_t *src, *mask;
    uint8_t *dst;
    int x, y, c;
    unsigned int alpha, value;

    if (!fb->pixels || !bits || stride < fb->stride || stride > size / fb->height) return 0;
    if (shape && (shape_stride < (fb->width + 7) / 8 || shape_stride > shape_size / fb->height))
        return 0;

    dirty = intersect(dirty, bounds(fb));
    if (empty(dirty)) return 1;
    for (y = dirty.top; y < dirty.bottom; ++y)
    {
        src = (const uint8_t *)bits + (bottom_up ? (int)fb->height - 1 - y : y) * stride;
        mask = shape ? (const uint8_t *)shape +
            (shape_bottom_up ? (int)fb->height - 1 - y : y) * shape_stride : NULL;
        dst = fb->pixels + y * fb->stride;
        /* Ordinary GDI and GPU readback DIBs are opaque. Copy their
         * color channels directly and normalize the unused alpha byte.
         * Do not apply this shortcut to shaped or layered windows. */
        if (!mask && !per_pixel_alpha && opacity == 255)
        {
            memcpy(dst + dirty.left * 4, src + dirty.left * 4,
                   (dirty.right - dirty.left) * 4);
            for (x = dirty.left; x < dirty.right; ++x) dst[x * 4 + 3] = 255;
            continue;
        }
        for (x = dirty.left; x < dirty.right; ++x)
        {
            if (mask && !(mask[x / 8] & (0x80 >> (x & 7))))
            {
                memset(dst + x * 4, 0, 4);
                continue;
            }
            alpha = per_pixel_alpha ? src[x * 4 + 3] : 255;
            for (c = 0; c < 3; ++c)
            {
                value = src[x * 4 + c];
                if (value > alpha) value = alpha;
                dst[x * 4 + c] = mul_alpha(value, opacity);
            }
            dst[x * 4 + 3] = mul_alpha(alpha, opacity);
        }
    }
    damage(fb, dirty);
    return 1;
}

/* Composite a source rectangle at (x,y), which is the destination of
 * rect.left/top before clipping. Source and destination must not alias. */
void rdp_fb_blit(struct rdp_framebuffer *dst, const struct rdp_framebuffer *src,
                 struct rdp_rect rect, int32_t x, int32_t y)
{
    struct rdp_rect clipped;
    int64_t dx, dy, left, top, right, bottom;
    int row, col, c, run;
    const uint8_t *s;
    uint8_t *d;
    unsigned int inv, value;

    if (!dst->pixels || !src->pixels || dst->pixels == src->pixels || empty(rect)) return;
    clipped = intersect(rect, bounds(src));
    if (empty(clipped)) return;
    dx = (int64_t)x - rect.left;
    dy = (int64_t)y - rect.top;
    left = dx + clipped.left;
    top = dy + clipped.top;
    right = dx + clipped.right;
    bottom = dy + clipped.bottom;
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > dst->width) right = dst->width;
    if (bottom > dst->height) bottom = dst->height;
    if (left >= right || top >= bottom) return;

    for (row = top; row < bottom; ++row)
    {
        s = src->pixels + (size_t)(row - dy) * src->stride + (size_t)(left - dx) * 4;
        d = dst->pixels + row * dst->stride + (size_t)left * 4;
        for (col = left; col < right; ++col, s += 4, d += 4)
        {
            if (!s[3]) continue;
            if (s[3] == 255)
            {
                /* Copy contiguous opaque pixels in bulk, retaining
                 * the premultiplied blend for mixed-alpha pixels. */
                for (run = 1; run < right - col && s[run * 4 + 3] == 255; ++run) {}
                memcpy(d, s, (size_t)run * 4);
                col += run - 1;
                s += (run - 1) * 4;
                d += (run - 1) * 4;
                continue;
            }
            inv = 255 - s[3];
            for (c = 0; c < 4; ++c)
            {
                value = s[c] + mul_alpha(d[c], inv);
                d[c] = value > 255 ? 255 : value;
            }
        }
    }
    clipped.left = left;
    clipped.top = top;
    clipped.right = right;
    clipped.bottom = bottom;
    damage(dst, clipped);
}
