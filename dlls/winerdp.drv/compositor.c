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

/* Calculate exact changed bounds, including newly exposed pixels.
 * The desktop thread is the only reader/writer of these two images. */
static int commit_frame(struct rdp_compositor *comp)
{
    struct rdp_framebuffer *frame = &comp->frame, *scratch = &comp->scratch;
    struct rdp_rect changed = {frame->width, frame->height, 0, 0};
    unsigned int x, y;
    uint8_t *a, *b, *tmp;

    for (y = 0; y < frame->height; ++y)
    {
        a = frame->pixels + y * frame->stride;
        b = scratch->pixels + y * scratch->stride;
        if (!memcmp(a, b, frame->stride)) continue;
        if (changed.top > (int)y) changed.top = y;
        changed.bottom = y + 1;
        for (x = 0; x < frame->width; ++x)
        {
            if (!memcmp(a + x * 4, b + x * 4, 4)) continue;
            if (changed.left > (int)x) changed.left = x;
            if (changed.right < (int)x + 1) changed.right = x + 1;
        }
    }
    if (changed.left >= changed.right) return 0;
    tmp = frame->pixels;
    frame->pixels = scratch->pixels;
    scratch->pixels = tmp;
    frame->damage = changed;
    ++frame->serial;
    TRACE("desktop frame %llu damage %d,%d-%d,%d\n", (unsigned long long)frame->serial,
          changed.left, changed.top, changed.right, changed.bottom);
    return 1;
}

int rdp_compositor_tick(struct rdp_compositor *comp)
{
    HWND windows[RDP_MAX_WINDOWS], hwnd;
    struct rdp_shared_surface *surface;
    struct rdp_shared_header *header;
    struct rdp_rect src;
    ULONG count;
    LONG style;
    int64_t width, height;

    prune_surfaces(comp);
    receive_surfaces(comp);
    memcpy(comp->scratch.pixels, comp->background.pixels, comp->background.size);

    /* Ask wineserver for the top-level sibling list, in top-to-bottom order.
     * Its last slot is HWND_BOTTOM; composite in reverse order. */
    if (NtUserBuildHwndList(0, NULL, FALSE, TRUE, 0, RDP_MAX_WINDOWS, windows, &count) ||
        !count || count > RDP_MAX_WINDOWS) return 0;
    while (--count)
    {
        hwnd = windows[count - 1];
        if (!(surface = find_surface(comp, hwnd))) continue;
        style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
        if (!(style & WS_VISIBLE) || (style & WS_MINIMIZE)) continue;
        /* Never call Wine while holding a shared surface lock. If a
         * writer is busy, retain the previous complete desktop frame. */
        if (!rdp_shared_lock(surface, 0)) return 0;
        header = surface->header;
        width = (int64_t)header->rect.right - header->rect.left;
        height = (int64_t)header->rect.bottom - header->rect.top;
        if (header->visible && header->initialized && !header->destroyed && width > 0 && height > 0)
        {
            src.left = src.top = 0;
            src.right = min(width, surface->fb.width);
            src.bottom = min(height, surface->fb.height);
            rdp_fb_blit(&comp->scratch, &surface->fb, src, header->rect.left, header->rect.top);
        }
        rdp_shared_unlock(surface);
    }
    return commit_frame(comp);
}
