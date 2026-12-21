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

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ntstatus.h"
#include "compositor.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);
WINE_DECLARE_DEBUG_CHANNEL(rdpframe);

#define RDP_MAX_WINDOWS 4096
#define RDP_MAX_MESSAGES 64

static void remove_surface(struct rdp_compositor *comp, struct rdp_shared_surface *surface)
{
    if (surface->fd == -1) return;
    comp->mapped_bytes -= surface->length;
    rdp_shared_close(surface);
}

static struct rdp_shared_surface *find_surface(struct rdp_compositor *comp, HWND hwnd)
{
    unsigned int i;
    for (i = 0; i < RDP_IPC_MAX_SURFACES; ++i)
        if (comp->surfaces[i].fd != -1 && comp->surfaces[i].message.hwnd == HandleToULong(hwnd))
            return &comp->surfaces[i];
    return NULL;
}

static BOOL window_matches(struct rdp_compositor *comp, const struct rdp_surface_message *msg)
{
    HWND hwnd = ULongToHandle(msg->hwnd);
    DWORD pid = 0;

    return NtUserGetWindowThread(hwnd, &pid) && pid == msg->pid &&
           NtUserGetAncestor(hwnd, GA_PARENT) == comp->desktop;
}

static void prune_surfaces(struct rdp_compositor *comp)
{
    struct rdp_shared_surface *surface;
    unsigned int i;
    BOOL destroyed;

    for (i = 0; i < RDP_IPC_MAX_SURFACES; ++i)
    {
        surface = &comp->surfaces[i];
        if (surface->fd == -1) continue;
        if (!window_matches(comp, &surface->message))
        {
            remove_surface(comp, surface);
            continue;
        }
        if (!rdp_shared_lock(surface, 0)) continue;
        destroyed = surface->header->destroyed;
        rdp_shared_unlock(surface);
        if (destroyed) remove_surface(comp, surface);
    }
}

static void receive_surfaces(struct rdp_compositor *comp)
{
    struct rdp_shared_surface incoming, *slot;
    struct rdp_surface_message msg;
    unsigned int i, j;
    int fd, ret;

    for (i = 0; i < RDP_MAX_MESSAGES; ++i)
    {
        ret = rdp_ipc_receive(&comp->ipc, &msg, &fd);
        if (!ret) break;
        if (ret < 0) continue;
        if (!window_matches(comp, &msg))
        {
            close(fd);
            continue;
        }
        slot = find_surface(comp, ULongToHandle(msg.hwnd));
        if (slot && slot->message.pid == msg.pid && slot->message.generation >= msg.generation)
        {
            close(fd);
            continue;
        }
        if (!slot)
        {
            for (j = 0; j < RDP_IPC_MAX_SURFACES; ++j)
                if (comp->surfaces[j].fd == -1) { slot = &comp->surfaces[j]; break; }
        }
        if (!slot)
        {
            close(fd);
            continue;
        }
        rdp_shared_init(&incoming);
        if (!rdp_shared_open(&incoming, &msg, fd)) continue;
        if (incoming.length > RDP_IPC_MAX_BYTES - comp->mapped_bytes + slot->length)
        {
            rdp_shared_close(&incoming);
            continue;
        }
        remove_surface(comp, slot);
        *slot = incoming;
        comp->mapped_bytes += slot->length;
        TRACE("accepted surface hwnd %#x pid %#x %ux%u\n", msg.hwnd, msg.pid, msg.width, msg.height);
    }
}

int rdp_compositor_start(struct rdp_compositor *comp, HWND desktop, UINT width, UINT height)
{
    unsigned int i;

    memset(comp, 0, sizeof(*comp));
    comp->ipc.fd = -1;
    for (i = 0; i < RDP_IPC_MAX_SURFACES; ++i) rdp_shared_init(&comp->surfaces[i]);
    if (!rdp_fb_init(&comp->frame, width, height) ||
        !rdp_fb_init(&comp->scratch, width, height) ||
        !rdp_fb_init(&comp->background, width, height))
    {
        ERR("failed to allocate RDP compositor buffers for %ux%u\n", width, height);
        rdp_compositor_stop(comp);
        return 0;
    }
    if (!rdp_ipc_start(&comp->ipc))
    {
        ERR("failed to initialize RDP compositor IPC: %s\n", strerror(errno));
        rdp_compositor_stop(comp);
        return 0;
    }
    comp->desktop = desktop;
    rdp_fb_clear(&comp->frame, 0, 0, 0);
    rdp_fb_clear(&comp->background, 0, 0, 0);
    return 1;
}

/* Allocate first and retain the IPC endpoint and application surfaces.
 * The desktop owner changes the mode with ordinary composition excluded. */
int rdp_compositor_resize(struct rdp_compositor *comp, UINT width, UINT height)
{
    struct rdp_framebuffer frame = {0}, scratch = {0}, background = {0};

    if (comp->frame.width == width && comp->frame.height == height) return 1;
    if (!rdp_fb_init(&frame, width, height) ||
        !rdp_fb_init(&scratch, width, height) ||
        !rdp_fb_init(&background, width, height)) goto failed;
    rdp_fb_clear(&frame, 0, 0, 0);
    rdp_fb_clear(&background, 0, 0, 0);
    if (!rdp_display_resize(comp->desktop, width, height)) goto failed;

    frame.serial = comp->frame.serial + 1;
    rdp_fb_destroy(&comp->frame);
    rdp_fb_destroy(&comp->scratch);
    rdp_fb_destroy(&comp->background);
    comp->frame = frame;
    comp->scratch = scratch;
    comp->background = background;
    comp->scene_valid = FALSE;
    return 1;

failed:
    rdp_fb_destroy(&background);
    rdp_fb_destroy(&scratch);
    rdp_fb_destroy(&frame);
    return 0;
}

void rdp_compositor_stop(struct rdp_compositor *comp)
{
    unsigned int i;

    rdp_ipc_stop(&comp->ipc);
    for (i = 0; i < RDP_IPC_MAX_SURFACES; ++i) remove_surface(comp, &comp->surfaces[i]);
    rdp_fb_destroy(&comp->background);
    rdp_fb_destroy(&comp->scratch);
    rdp_fb_destroy(&comp->frame);
    comp->desktop = NULL;
}

static BOOL rect_empty(struct rdp_rect r)
{
    return r.left >= r.right || r.top >= r.bottom;
}

static void union_damage(struct rdp_rect *dst, struct rdp_rect r)
{
    if (rect_empty(r)) return;
    if (rect_empty(*dst)) *dst = r;
    else
    {
        dst->left = min(dst->left, r.left);
        dst->top = min(dst->top, r.top);
        dst->right = max(dst->right, r.right);
        dst->bottom = max(dst->bottom, r.bottom);
    }
}

static struct rdp_rect surface_bounds(const struct rdp_compositor *comp,
                                      const struct rdp_shared_surface *surface,
                                      const struct rdp_shared_header *header)
{
    struct rdp_rect r = {0};
    int64_t right, bottom;

    if (!header->visible || !header->initialized || header->destroyed) return r;
    right = min((int64_t)header->rect.right, (int64_t)header->rect.left + surface->fb.width);
    bottom = min((int64_t)header->rect.bottom, (int64_t)header->rect.top + surface->fb.height);
    r.left = max(0, header->rect.left);
    r.top = max(0, header->rect.top);
    r.right = min(right, comp->frame.width);
    r.bottom = min(bottom, comp->frame.height);
    return r;
}

static BOOL same_geometry(const struct rdp_shared_header *a, const struct rdp_shared_header *b)
{
    return a->visible == b->visible && a->initialized == b->initialized &&
           a->destroyed == b->destroyed && !memcmp(&a->rect, &b->rect, sizeof(a->rect));
}

static BOOL same_header(const struct rdp_shared_header *a, const struct rdp_shared_header *b)
{
    return a->serial == b->serial && same_geometry(a, b);
}

static BOOL same_surface(const struct rdp_scene_entry *a, const struct rdp_scene_entry *b)
{
    return a->order == b->order && a->message.hwnd == b->message.hwnd &&
           a->message.pid == b->message.pid && a->message.generation == b->message.generation;
}

static BOOL same_scene(const struct rdp_scene_entry *a, const struct rdp_scene_entry *b)
{
    return same_surface(a, b) && same_header(&a->header, &b->header);
}

/* Translate validated local damage to screen coordinates with wide
 * arithmetic. Skipped serials, visibility and stacking changes use the
 * conservative old/new window bounds. */
static BOOL scene_damage(const struct rdp_scene_entry *old, const struct rdp_scene_entry *next,
                         struct rdp_rect *r)
{
    struct rdp_rect local;
    int64_t x = next->header.rect.left, y = next->header.rect.top;

    if (!next->order || !same_surface(old, next) || !same_geometry(&old->header, &next->header) ||
        !rdp_shared_damage(&old->header, &next->header, next->message.width, next->message.height, &local))
        return FALSE;
    /* Clamp each edge to the visible bounds before narrowing. */
    r->left = max(next->bounds.left, min((int64_t)next->bounds.right, x + local.left));
    r->top = max(next->bounds.top, min((int64_t)next->bounds.bottom, y + local.top));
    r->right = max(next->bounds.left, min((int64_t)next->bounds.right, x + local.right));
    r->bottom = max(next->bounds.top, min((int64_t)next->bounds.bottom, y + local.bottom));
    return TRUE;
}

/* Only the candidate region is initialized in scratch. Commit it by
 * copying changed rows rather than swapping an incomplete image. */
static int commit_frame(struct rdp_compositor *comp, struct rdp_rect region)
{
    struct rdp_framebuffer *frame = &comp->frame, *scratch = &comp->scratch;
    struct rdp_rect changed = {frame->width, frame->height, 0, 0};
    int x, y;
    uint8_t *a, *b;
    size_t bytes = (region.right - region.left) * 4;

    for (y = region.top; y < region.bottom; ++y)
    {
        a = frame->pixels + y * frame->stride;
        b = scratch->pixels + y * scratch->stride;
        if (!memcmp(a + region.left * 4, b + region.left * 4, bytes)) continue;
        changed.top = min(changed.top, y);
        changed.bottom = y + 1;
        for (x = region.left; x < region.right; ++x)
        {
            if (!memcmp(a + x * 4, b + x * 4, 4)) continue;
            changed.left = min(changed.left, x);
            changed.right = max(changed.right, x + 1);
        }
        memcpy(a + region.left * 4, b + region.left * 4, bytes);
    }
    if (rect_empty(changed)) return 0;
    frame->damage = changed;
    ++frame->serial;
    TRACE_(rdpframe)("desktop frame %llu damage %d,%d-%d,%d\n", (unsigned long long)frame->serial,
          changed.left, changed.top, changed.right, changed.bottom);
    return 1;
}

int rdp_compositor_tick(struct rdp_compositor *comp)
{
    struct rdp_scene_entry next[RDP_IPC_MAX_SURFACES] = {0};
    unsigned int order[RDP_IPC_MAX_SURFACES], used = 0, i, slot;
    HWND windows[RDP_MAX_WINDOWS], hwnd;
    struct rdp_shared_surface *surface;
    struct rdp_rect region = {0}, clip, src;
    ULONG count;
    LONG style;
    int y;
    size_t offset, bytes;

    prune_surfaces(comp);
    receive_surfaces(comp);
    if (NtUserBuildHwndList(0, NULL, FALSE, TRUE, 0, RDP_MAX_WINDOWS, windows, &count) ||
        !count || count > RDP_MAX_WINDOWS) return 0;

    /* Capture metadata in z-order without holding locks across Wine calls.
     * Order is relative to visible registered surfaces, not unrelated HWNDs. */
    while (--count)
    {
        hwnd = windows[count - 1];
        if (!(surface = find_surface(comp, hwnd))) continue;
        style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
        if (!(style & WS_VISIBLE) || (style & WS_MINIMIZE)) continue;
        slot = surface - comp->surfaces;
        if (next[slot].order) continue;
        if (!rdp_shared_lock(surface, 0)) return 0;
        next[slot].message = surface->message;
        next[slot].header = *surface->header;
        next[slot].bounds = surface_bounds(comp, surface, surface->header);
        rdp_shared_unlock(surface);
        if (rect_empty(next[slot].bounds)) continue;
        order[used++] = slot;
        next[slot].order = used;
    }

    if (!comp->scene_valid || comp->background_serial != comp->background.serial)
    {
        region.right = comp->frame.width;
        region.bottom = comp->frame.height;
    }
    else
        for (i = 0; i < RDP_IPC_MAX_SURFACES; ++i)
        {
            if (same_scene(&comp->scene[i], &next[i])) continue;
            if (scene_damage(&comp->scene[i], &next[i], &clip)) union_damage(&region, clip);
            else
            {
                union_damage(&region, comp->scene[i].bounds);
                union_damage(&region, next[i].bounds);
            }
        }
    if (rect_empty(region))
    {
        memcpy(comp->scene, next, sizeof(next));
        comp->background_serial = comp->background.serial;
        comp->scene_valid = TRUE;
        return 0;
    }

    bytes = (region.right - region.left) * 4;
    for (y = region.top; y < region.bottom; ++y)
    {
        offset = (size_t)y * comp->frame.stride + region.left * 4;
        memcpy(comp->scratch.pixels + offset, comp->background.pixels + offset, bytes);
    }

    /* Recompose every intersecting layer, not only the changed surface.
     * Geometry changes invalidate the snapshot. Pixel-only updates
     * can be composed safely under the reader lock. Keep the earlier
     * serial in the scene snapshot so changes outside this candidate
     * region will be invalidated on the next tick. This avoids starvation
     * when a producer renders continuously. */
    for (i = 0; i < used; ++i)
    {
        slot = order[i];
        surface = &comp->surfaces[slot];
        clip = next[slot].bounds;
        clip.left = max(clip.left, region.left);
        clip.top = max(clip.top, region.top);
        clip.right = min(clip.right, region.right);
        clip.bottom = min(clip.bottom, region.bottom);
        if (rect_empty(clip)) continue;
        if (!rdp_shared_lock(surface, 0)) return 0;
        if (!same_geometry(surface->header, &next[slot].header))
        {
            rdp_shared_unlock(surface);
            return 0;
        }
        src.left = clip.left - surface->header->rect.left;
        src.top = clip.top - surface->header->rect.top;
        src.right = clip.right - surface->header->rect.left;
        src.bottom = clip.bottom - surface->header->rect.top;
        rdp_fb_blit(&comp->scratch, &surface->fb, src, clip.left, clip.top);
        rdp_shared_unlock(surface);
    }
    memcpy(comp->scene, next, sizeof(next));
    comp->background_serial = comp->background.serial;
    comp->scene_valid = TRUE;
    return commit_frame(comp, region);
}
