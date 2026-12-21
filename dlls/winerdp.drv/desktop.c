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

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ntstatus.h"
#include "unixlib.h"
#include "compositor.h"
#include "wine/rdp_driver.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

/* Explorer owns lifecycle and display changes. The PE-created compositor
 * thread owns ordinary ticks; the input thread is the only input consumer.
 * Workers are joined before transport or compositor destruction. */
static pthread_mutex_t compositor_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct rdp_compositor compositor;
static BOOL running;
static struct rdp_transport *transport;

static BOOL stats_enabled;
static uint64_t stats_since, stats_ticks, stats_frames, stats_comp_ns, owner_tick_ns;
static uint64_t input_since, stats_input, stats_input_ns, stats_input_max;

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void report_stats(uint64_t now)
{
    double seconds;

    if (!stats_since || now < stats_since) { stats_since = now; return; }
    if (now - stats_since < 1000000000) return;
    seconds = (now - stats_since) / 1e9;
    fprintf(stderr, "winerdp: stats ticks/s %.1f changed/s %.1f composition_ms %.3f owner_tick_age_ms %.3f\n",
            stats_ticks / seconds, stats_frames / seconds,
            stats_ticks ? stats_comp_ns / (1e6 * stats_ticks) : 0.0,
            now >= owner_tick_ns ? (now - owner_tick_ns) / 1e6 : 0.0);
    stats_since = now;
    stats_ticks = stats_frames = stats_comp_ns = 0;
}

static void report_input_stats(uint64_t now)
{
    if (!input_since || now < input_since) { input_since = now; return; }
    if (now - input_since < 1000000000) return;
    fprintf(stderr, "winerdp: input stats events %llu queue_ms %.3f max_ms %.3f\n",
            (unsigned long long)stats_input,
            stats_input ? stats_input_ns / (1e6 * stats_input) : 0.0, stats_input_max / 1e6);
    input_since = now;
    stats_input = stats_input_ns = stats_input_max = 0;
}

NTSTATUS rdp_desktop_prepare(void *args)
{
    const struct rdp_desktop_start_params *params = args;
    return rdp_display_resize(ULongToHandle(params->hwnd), params->width, params->height) ?
           STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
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
    if (rdp_transport_requested() && !(transport = rdp_transport_start(params->width, params->height, compositor.ipc.path)))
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
    stats_enabled = getenv("WINE_RDP_STATS") && !strcmp(getenv("WINE_RDP_STATS"), "1");
    owner_tick_ns = monotonic_ns();
    stats_since = input_since = stats_enabled ? owner_tick_ns : 0;
    stats_ticks = stats_frames = stats_input = stats_comp_ns = stats_input_ns = stats_input_max = 0;
    TRACE("desktop compositor ready %ux%u\n", params->width, params->height);
    return STATUS_SUCCESS;
}

NTSTATUS rdp_desktop_tick(void *args)
{
    uint32_t width, height;

    if (!running) return STATUS_UNSUCCESSFUL;
    /* Do not block Explorer on a compositor query that might require the
     * owner to process a sent message. Retry resize on the next owner tick. */
    if (pthread_mutex_trylock(&compositor_mutex)) return STATUS_SUCCESS;
    owner_tick_ns = monotonic_ns();
    if (rdp_transport_take_resize(transport, &width, &height))
    {
        struct rdp_framebuffer latest = {0};
        BOOL ok = FALSE;

        /* Reserve the transport buffer before altering the visible desktop. */
        if (rdp_fb_init(&latest, width, height))
        {
            ok = rdp_compositor_resize(&compositor, width, height);
        }
        if (ok)
        {
            rdp_fb_clear(&latest, 0, 0, 0);
            rdp_fb_copy_rect(&latest, &compositor.frame,
                             (struct rdp_rect){0, 0, width, height});
            latest.serial = compositor.frame.serial;
            TRACE("RDP desktop resized to %ux%u\n", width, height);
        }
        rdp_transport_finish_resize(transport, ok ? &latest : NULL);
        rdp_fb_destroy(&latest);
    }
    pthread_mutex_unlock(&compositor_mutex);
    return STATUS_SUCCESS;
}

/* This function is called by a Wine-created thread on the owner desktop.
 * Never wait on Explorer's message loop to process input. In particular,
 * caption tracking waits only for mouse messages, not WM_TIMER. */
NTSTATUS rdp_desktop_input(void *args)
{
    struct rdp_input_event event;
    uint32_t width, height;
    uint64_t now, age;

    if (!transport) return STATUS_TIMEOUT;
    if (rdp_transport_next_input(transport, &event, &width, &height))
    {
        if (stats_enabled && event.queued_ns && (now = monotonic_ns()) >= event.queued_ns)
        {
            age = now - event.queued_ns;
            stats_input_ns += age;
            if (age > stats_input_max) stats_input_max = age;
            ++stats_input;
        }
        rdp_dispatch_input(&event, width, height);
    }
    if (stats_enabled) report_input_stats(monotonic_ns());
    return STATUS_SUCCESS;
}

NTSTATUS rdp_desktop_input_release(void *args)
{
    rdp_release_input();
    return STATUS_SUCCESS;
}

NTSTATUS rdp_desktop_compose(void *args)
{
    uint64_t start = 0, now;
    int changed;

    if (!running) return STATUS_UNSUCCESSFUL;
    /* Owner display transactions can dispatch window messages. Do not
     * hold up the compositor worker or its shutdown during a resize. */
    if (pthread_mutex_trylock(&compositor_mutex)) return STATUS_SUCCESS;
    if (stats_enabled) start = monotonic_ns();
    changed = rdp_compositor_tick(&compositor);
    if (stats_enabled)
    {
        now = monotonic_ns();
        if (now >= start) stats_comp_ns += now - start;
        ++stats_ticks;
        stats_frames += !!changed;
        report_stats(now);
    }
    /* Retry publication even on unchanged ticks if the worker held the lock. */
    rdp_transport_publish(transport, &compositor.frame);
    pthread_mutex_unlock(&compositor_mutex);
    return STATUS_SUCCESS;
}

NTSTATUS rdp_desktop_background(void *args)
{
    const struct rdp_background_params *params = args;
    struct rdp_framebuffer *fb = &compositor.background;
    struct rdp_rect full;
    NTSTATUS status = STATUS_INVALID_PARAMETER;

    if (!running || !params->bits) return status;
    if (pthread_mutex_trylock(&compositor_mutex)) return STATUS_DEVICE_BUSY;
    full = (struct rdp_rect){0, 0, fb->width, fb->height};
    if (params->width == fb->width && params->height == fb->height &&
        rdp_fb_update(fb, full, (const void *)(UINT_PTR)params->bits, fb->size, fb->stride,
                      0, NULL, 0, 0, 0, 0, 255)) status = STATUS_SUCCESS;
    pthread_mutex_unlock(&compositor_mutex);
    return status;
}

NTSTATUS rdp_desktop_stop(void *args)
{
    rdp_transport_stop(transport);
    transport = NULL;
    if (running)
    {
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
            transport = rdp_transport_start(compositor.frame.width, compositor.frame.height, compositor.ipc.path);
            if (!transport) return STATUS_UNSUCCESSFUL;
        }
        rdp_transport_publish(transport, &compositor.frame);
        params->result = rdp_transport_port(transport);
        break;
    case WINE_RDP_CTL_STOP:
        rdp_transport_stop(transport);
        transport = NULL;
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

