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

#include "rdpdrv.h"
#include "shared_surface.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);
WINE_DECLARE_DEBUG_CHANNEL(rdpframe);

#define RDP_SURFACE_BUDGET (128u * 1024 * 1024)

struct rdp_window_surface
{
    struct window_surface header;
    struct list entry;
    struct rdp_framebuffer fb;
    struct rdp_shared_surface shared;
    char path[RDP_IPC_PATH_MAX];
    BOOL registered;
    RECT visible_rect;
    BOOL visible;
    BOOL initialized;
};

/* Process-local publication lock. Wine holds header.mutex during flush
 * and set_clip. Never take that mutex or call back into win32u under
 * scene_mutex. No pointer to a Wine DIB escapes the flush callback. */
static pthread_mutex_t scene_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct list surfaces = LIST_INIT(surfaces); /* bottom to top */
static size_t surface_bytes;
static uint64_t next_generation;

static const struct window_surface_funcs rdp_surface_funcs;

static struct rdp_window_surface *rdp_surface(struct window_surface *surface)
{
    return CONTAINING_RECORD(surface, struct rdp_window_surface, header);
}

/* scene_mutex and (for mapped surfaces) the writer lock are held.
 * The descriptor is sent only after the pixels and metadata are valid.
 * Queue pressure causes the next flush/position callback to retry. */
static BOOL publish_surface(struct rdp_window_surface *ws)
{
    struct rdp_shared_header *header = ws->shared.header;

    if (!header) return TRUE;
    header->rect.left = ws->visible_rect.left;
    header->rect.top = ws->visible_rect.top;
    header->rect.right = ws->visible_rect.right;
    header->rect.bottom = ws->visible_rect.bottom;
    header->visible = ws->visible;
    header->initialized = ws->initialized;
    header->serial = ws->fb.serial;
    header->damage = ws->fb.damage;
    if (!ws->registered && ws->initialized && ws->visible)
    {
        ws->registered = rdp_ipc_send(ws->path, &ws->shared.message, ws->shared.reader_fd);
        if (!ws->registered) WARN("RDP surface registration deferred for hwnd %p\n", ws->header.hwnd);
        return ws->registered;
    }
    return TRUE;
}

static void publish_geometry(struct rdp_window_surface *ws)
{
    if (!ws->shared.header || !rdp_shared_lock(&ws->shared, 1)) return;
    publish_surface(ws);
    rdp_shared_unlock(&ws->shared);
}

static void rdp_surface_set_clip(struct window_surface *surface, const RECT *rects, UINT count)
{
    /* Capture unoccluded backing pixels, not just today's exposed region.
     * The compositor must apply desktop-wide stacking and clipping later. */
}

static BOOL rdp_surface_flush(struct window_surface *surface, const RECT *rect, const RECT *dirty,
                              const BITMAPINFO *color_info, const void *color_bits, BOOL shape_changed,
                              const BITMAPINFO *shape_info, const void *shape_bits)
{
    struct rdp_window_surface *ws = rdp_surface(surface);
    const BITMAPINFOHEADER *color = &color_info->bmiHeader;
    struct rdp_rect update = {dirty->left, dirty->top, dirty->right, dirty->bottom};
    size_t shape_size = 0, shape_stride = 0;
    BOOL shape_bottom_up = FALSE, ret;
    UINT height = ws->fb.height;
    BYTE opacity = surface->alpha_bits >> 24;

    if (!height || color->biWidth != (LONG)ws->fb.width ||
        (color->biHeight != (LONG)height && color->biHeight != -(LONG)height) ||
        color->biPlanes != 1 || color->biBitCount != 32 || color->biCompression != BI_RGB)
        return FALSE;

    if (shape_bits)
    {
        const BITMAPINFOHEADER *shape = &shape_info->bmiHeader;
        if (shape->biWidth != (LONG)ws->fb.width ||
            (shape->biHeight != (LONG)height && shape->biHeight != -(LONG)height) ||
            shape->biBitCount != 1 || !shape->biSizeImage || shape->biSizeImage % height)
            return FALSE;
        shape_size = shape->biSizeImage;
        shape_stride = shape_size / height;
        shape_bottom_up = shape->biHeight > 0;
    }

    pthread_mutex_lock(&scene_mutex);
    if (ws->shared.header && !rdp_shared_lock(&ws->shared, 1))
    {
        pthread_mutex_unlock(&scene_mutex);
        return FALSE;
    }
    if (!ws->initialized || shape_changed)
    {
        update.left = update.top = 0;
        update.right = ws->fb.width;
        update.bottom = height;
    }
    rdp_fb_clear_damage(&ws->fb);
    ret = rdp_fb_update(&ws->fb, update, color_bits, color->biSizeImage,
                        color->biSizeImage / height, color->biHeight > 0,
                        shape_bits, shape_size, shape_stride, shape_bottom_up,
                        !!surface->alpha_mask, opacity);
    if (ret)
    {
        ws->initialized = TRUE;
        ret = publish_surface(ws);
    }
    if (ws->shared.header) rdp_shared_unlock(&ws->shared);
    pthread_mutex_unlock(&scene_mutex);

    TRACE_(rdpframe)("hwnd %p dirty %s result %d\n", surface->hwnd, wine_dbgstr_rect(dirty), ret);
    return ret;
}

static void rdp_surface_destroy(struct window_surface *surface)
{
    struct rdp_window_surface *ws = rdp_surface(surface);

    pthread_mutex_lock(&scene_mutex);
    if (ws->fb.pixels)
    {
        list_remove(&ws->entry);
        surface_bytes -= ws->fb.size * 2;
        if (ws->shared.header)
        {
            if (rdp_shared_lock(&ws->shared, 1))
            {
                ws->shared.header->visible = FALSE;
                ws->shared.header->destroyed = TRUE;
                rdp_shared_unlock(&ws->shared);
            }
            rdp_shared_close(&ws->shared);
        }
        else rdp_fb_destroy(&ws->fb);
    }
    pthread_mutex_unlock(&scene_mutex);
}

static const struct window_surface_funcs rdp_surface_funcs =
{
    .size = sizeof(struct rdp_window_surface),
    .set_clip = rdp_surface_set_clip,
    .flush = rdp_surface_flush,
    .destroy = rdp_surface_destroy,
};

BOOL rdp_create_window_surface(HWND hwnd, BOOL layered, const RECT *rect, struct window_surface **surface)
{
    struct window_surface *previous = *surface, *created;
    struct rdp_window_surface *ws;
    BITMAPINFO info = {0};
    int64_t width = (int64_t)rect->right - rect->left;
    int64_t height = (int64_t)rect->bottom - rect->top;
    size_t size;
    uint64_t generation;
    char path[RDP_IPC_PATH_MAX] = {0};
    BOOL have_session;

    /* Resolve before deciding whether to reuse an early private surface. */
    have_session = rdp_get_session_path(path);
    if (previous && previous->funcs == &rdp_surface_funcs &&
        EqualRect(&previous->rect, rect) &&
        (!have_session || (rdp_surface(previous)->shared.header &&
                           !strcmp(rdp_surface(previous)->path, path)))) return TRUE;
    if (width <= 0 || height <= 0 || width > RDP_FB_MAX_DIMENSION || height > RDP_FB_MAX_DIMENSION ||
        !(size = rdp_fb_size(width, height))) return FALSE;

    /* Reserve before allocating both the DIB and its publication cache. */
    pthread_mutex_lock(&scene_mutex);
    if (size > (RDP_SURFACE_BUDGET - surface_bytes) / 2)
    {
        pthread_mutex_unlock(&scene_mutex);
        WARN("RDP surface budget exceeded\n");
        return FALSE;
    }
    surface_bytes += size * 2;
    generation = ++next_generation;
    pthread_mutex_unlock(&scene_mutex);

    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    info.bmiHeader.biSizeImage = size;
    if (!(created = window_surface_create(&rdp_surface_funcs, hwnd, rect, &info, 0))) goto failed;
    ws = rdp_surface(created);
    rdp_shared_init(&ws->shared);
    if (have_session)
    {
        if (!rdp_shared_create(&ws->shared, path, HandleToULong(hwnd),
                               HandleToULong(NtCurrentTeb()->ClientId.UniqueProcess),
                               generation, width, height))
        {
            WARN("Unable to allocate shared RDP surface for hwnd %p\n", hwnd);
            window_surface_release(created);
            goto failed;
        }
        /* The mmap is the retained cache, not a third copy of the DIB. */
        ws->fb = ws->shared.fb;
        strcpy(ws->path, path);
    }
    else if (!rdp_fb_init(&ws->fb, width, height))
    {
        window_surface_release(created);
        goto failed;
    }

    pthread_mutex_lock(&scene_mutex);
    list_add_tail(&surfaces, &ws->entry);
    pthread_mutex_unlock(&scene_mutex);
    if (previous) window_surface_release(previous);
    *surface = created;
    TRACE("created RDP surface %p hwnd %p %s\n", created, hwnd, wine_dbgstr_rect(rect));
    return TRUE;

failed:
    pthread_mutex_lock(&scene_mutex);
    surface_bytes -= size * 2;
    pthread_mutex_unlock(&scene_mutex);
    return FALSE;
}

void rdp_window_pos_changed(HWND hwnd, HWND insert_after, HWND owner_hint, UINT flags,
                            const struct window_rects *rects, struct window_surface *surface)
{
    struct rdp_window_surface *ws, *current = NULL, *after = NULL;
    BOOL was_visible;

    pthread_mutex_lock(&scene_mutex);
    LIST_FOR_EACH_ENTRY(ws, &surfaces, struct rdp_window_surface, entry)
    {
        if (ws->header.hwnd == hwnd)
        {
            if (&ws->header == surface) current = ws;
            else if (ws->visible)
            {
                ws->visible = FALSE;
                publish_geometry(ws);
            }
        }
        if (ws->header.hwnd == insert_after && ws->visible) after = ws;
    }
    if (current)
    {
        was_visible = current->visible;
        current->visible_rect = rects->visible;
        current->visible = !(flags & SWP_HIDEWINDOW) && !IsRectEmpty(&rects->visible);
        /* insert_after is above this window. Unknown anchors can belong
         * to another process; exact desktop stacking requires IPC. */
        if (current->visible && (!was_visible || !(flags & SWP_NOZORDER)))
        {
            list_remove(&current->entry);
            if (insert_after == HWND_BOTTOM) list_add_head(&surfaces, &current->entry);
            else if (after && after != current) list_add_before(&after->entry, &current->entry);
            else list_add_tail(&surfaces, &current->entry);
        }
        publish_geometry(current);
    }
    pthread_mutex_unlock(&scene_mutex);
}

void rdp_destroy_window(HWND hwnd)
{
    struct rdp_window_surface *ws;

    pthread_mutex_lock(&scene_mutex);
    LIST_FOR_EACH_ENTRY(ws, &surfaces, struct rdp_window_surface, entry)
        if (ws->header.hwnd == hwnd)
        {
            ws->visible = FALSE;
            publish_geometry(ws);
        }
    pthread_mutex_unlock(&scene_mutex);
}

/* Rebuild a process-local preview on demand; full repaint avoids stale
 * pixels after moves, hide, or destruction. The desktop owner will
 * eventually compose all processes' snapshots in authoritative z-order. */
void rdp_compose_process_frame(struct rdp_framebuffer *target)
{
    struct rdp_window_surface *ws;

    pthread_mutex_lock(&scene_mutex);
    rdp_fb_clear(target, 0, 0, 0);
    LIST_FOR_EACH_ENTRY(ws, &surfaces, struct rdp_window_surface, entry)
    {
        RECT r = ws->visible_rect;
        int64_t width = (int64_t)r.right - r.left, height = (int64_t)r.bottom - r.top;
        struct rdp_rect src = {0, 0, 0, 0};

        if (!ws->visible || !ws->initialized || width <= 0 || height <= 0) continue;
        src.right = min(width, ws->fb.width);
        src.bottom = min(height, ws->fb.height);
        rdp_fb_blit(target, &ws->fb, src, r.left, r.top);
    }
    pthread_mutex_unlock(&scene_mutex);
}
