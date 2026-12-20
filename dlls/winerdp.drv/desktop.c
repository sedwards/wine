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

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ntstatus.h"
#include "unixlib.h"
#include "compositor.h"
#include "wine/rdp_driver.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

/* Only the Explorer desktop thread calls the owner entry points. */
static struct rdp_compositor compositor;
static BOOL running;
static struct rdp_transport *transport;

/* Explicit debug opt-in. Create only a new private file, never overwrite.
 * A sequence of numbered files makes it possible to inspect actual frames. */
static void dump_frame(const struct rdp_framebuffer *frame)
{
    const char *prefix = getenv("WINE_RDP_FRAME_DUMP");
    static unsigned int dumps;
    char path[1024], ppm[64];
    unsigned int x, y;
    int fd, n;
    FILE *file;
    const uint8_t *pixel;
    uint8_t *row;
    BOOL ok = TRUE;

    /* Bound disk use during a development run. */
    if (!prefix || !*prefix || dumps >= 16) return;
    n = snprintf(path, sizeof(path), "%s-%03u.ppm", prefix, dumps++);
    if (n < 0 || (size_t)n >= sizeof(path)) return;
    if (!(row = malloc((size_t)frame->width * 3))) return;
    if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600)) == -1)
    {
        free(row);
        return;
    }
    if (!(file = fdopen(fd, "wb")))
    {
        close(fd);
        unlink(path);
        free(row);
        return;
    }
    n = snprintf(ppm, sizeof(ppm), "P6\n%u %u\n255\n", frame->width, frame->height);
    if (fwrite(ppm, 1, n, file) != (size_t)n) ok = FALSE;
    for (y = 0; ok && y < frame->height; ++y)
    {
        pixel = frame->pixels + y * frame->stride;
        for (x = 0; x < frame->width; ++x, pixel += 4)
        {
            row[x * 3] = pixel[2];
            row[x * 3 + 1] = pixel[1];
            row[x * 3 + 2] = pixel[0];
        }
        if (fwrite(row, 3, frame->width, file) != frame->width) ok = FALSE;
    }
    if (fclose(file)) ok = FALSE;
    if (!ok) unlink(path);
    else TRACE("wrote debug desktop frame %s\n", debugstr_a(path));
    free(row);
}

NTSTATUS rdp_desktop_start(void *args)
{
    struct rdp_desktop_start_params *params = args;

    if (running || !params->hwnd || !rdp_fb_size(params->width, params->height))
    {
        ERR("invalid RDP desktop start: running %d hwnd %#x size %ux%u\n",
            running, params->hwnd, params->width, params->height);
        return STATUS_INVALID_PARAMETER;
    }
    if (!rdp_compositor_start(&compositor, ULongToHandle(params->hwnd), params->width, params->height))
        return STATUS_UNSUCCESSFUL;
    if (rdp_transport_requested() && !(transport = rdp_transport_start(params->width, params->height)))
    {
        ERR("RDP listener configuration/start failed; check certificate, key, SAM, user and port\n");
        rdp_compositor_stop(&compositor);
        return STATUS_UNSUCCESSFUL;
    }
    if (transport)
    {
        rdp_transport_publish(transport, &compositor.frame);
        TRACE("NLA RDP listener on 127.0.0.1:%u\n", rdp_transport_port(transport));
    }
    else TRACE("compositor-only mode: no WINE_RDP listener settings supplied\n");
    strcpy(params->path, compositor.ipc.path);
    running = TRUE;
    TRACE("desktop compositor ready %ux%u\n", params->width, params->height);
    return STATUS_SUCCESS;
}

NTSTATUS rdp_desktop_tick(void *args)
{
    struct rdp_input_event event;
    unsigned int i;

    if (!running) return STATUS_UNSUCCESSFUL;
    for (i = 0; i < 512 && rdp_transport_next_input(transport, &event); ++i)
        rdp_dispatch_input(&event, compositor.frame.width, compositor.frame.height);
    if (rdp_compositor_tick(&compositor)) dump_frame(&compositor.frame);
    /* Retry publication even on unchanged ticks if the worker held the lock. */
    rdp_transport_publish(transport, &compositor.frame);
    return STATUS_SUCCESS;
}

NTSTATUS rdp_desktop_background(void *args)
{
    const struct rdp_background_params *params = args;
    struct rdp_framebuffer *fb = &compositor.background;
    struct rdp_rect full = {0, 0, fb->width, fb->height};

    if (!running || !params->bits || params->width != fb->width || params->height != fb->height)
        return STATUS_INVALID_PARAMETER;
    return rdp_fb_update(fb, full, (const void *)(UINT_PTR)params->bits, fb->size, fb->stride,
                         0, NULL, 0, 0, 0, 0, 255) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

NTSTATUS rdp_desktop_stop(void *args)
{
    rdp_transport_stop(transport);
    transport = NULL;
    if (running)
    {
        rdp_release_input();
        rdp_compositor_stop(&compositor);
    }
    running = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS rdp_desktop_control(void *args)
{
    struct rdp_desktop_control_params *params = args;

    params->result = 0;
    if (!running) return STATUS_UNSUCCESSFUL;
    switch (params->operation)
    {
    case WINE_RDP_CTL_STATUS:
        params->result = rdp_transport_port(transport);
        break;
    case WINE_RDP_CTL_START:
        if (!rdp_transport_port(transport))
        {
            rdp_transport_stop(transport);
            transport = NULL;
            rdp_release_input();
            transport = rdp_transport_start(compositor.frame.width, compositor.frame.height);
            if (!transport) return STATUS_UNSUCCESSFUL;
        }
        rdp_transport_publish(transport, &compositor.frame);
        params->result = rdp_transport_port(transport);
        break;
    case WINE_RDP_CTL_STOP:
        rdp_transport_stop(transport);
        transport = NULL;
        rdp_release_input();
        params->result = 1;
        break;
    case WINE_RDP_CTL_DISCONNECT:
        rdp_transport_disconnect(transport);
        params->result = !!transport;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

/* Resolve the endpoint published by Explorer for this Wine desktop.
 * Called outside the scene mutex and never from DllMain. */
BOOL rdp_get_session_path(char path[RDP_IPC_PATH_MAX])
{
    static const WCHAR prop[] = {'_','_','w','i','n','e','_','r','d','p','_','s','e','s','s','i','o','n',0};
    union { ATOM_BASIC_INFORMATION align; char bytes[512]; } buffer;
    ATOM_BASIC_INFORMATION *info = (void *)buffer.bytes;
    unsigned int i, len;
    HWND desktop = NtUserGetDesktopWindow();
    ATOM atom = HandleToULong(NtUserGetProp(desktop, prop));

    path[0] = 0;
    if (!atom || NtQueryInformationAtom(atom, AtomBasicInformation, info, sizeof(buffer), NULL))
        return FALSE;
    len = info->NameLength / sizeof(WCHAR);
    if (!len || len >= RDP_IPC_PATH_MAX) return FALSE;
    for (i = 0; i < len; ++i)
    {
        if (!info->Name[i] || info->Name[i] > 127) return FALSE;
        path[i] = info->Name[i];
    }
    path[len] = 0;
    if (rdp_ipc_valid_path(path)) return TRUE;
    path[0] = 0;
    return FALSE;
}

/* Owner-thread-only view. The FreeRDP worker uses its own copied snapshot. */
const struct rdp_framebuffer *rdp_desktop_get_frame(void)
{
    return running ? &compositor.frame : NULL;
}
