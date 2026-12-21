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
#include "ntstatus.h"
#include "rdpdrv.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

static pthread_mutex_t display_mutex = PTHREAD_MUTEX_INITIALIZER;
static UINT display_width = 1024, display_height = 768;
static BOOL desktop_creator, reset_virtual;
static const WCHAR size_prop[] = {'_','_','w','i','n','e','_','r','d','p','_','s','i','z','e',0};

static UINT rdp_refresh_rate(void)
{
    const char *value = getenv("WINE_RDP_FPS");
    char *end;
    unsigned long fps;

    if (value && *value && (fps = strtoul(value, &end, 10)) >= 15 && fps <= 240 && !*end)
        return fps;
    return 60;
}

BOOL rdp_create_desktop(const WCHAR *name, UINT width, UINT height)
{
    if (!rdp_fb_size(width, height))
    {
        WARN("Unsupported RDP desktop size %ux%u\n", width, height);
        RtlSetLastWin32Error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    pthread_mutex_lock(&display_mutex);
    display_width = width;
    display_height = height;
    desktop_creator = TRUE;
    pthread_mutex_unlock(&display_mutex);
    TRACE("RDP desktop %s %ux%u\n", debugstr_w(name), width, height);
    return TRUE;
}

/* Publish dimensions before forcing a refresh so other processes can read
 * the new size instead of their process-local fallback. */
BOOL rdp_display_resize(HWND hwnd, UINT width, UINT height)
{
    DEVMODEW mode = {.dmSize = sizeof(mode)};
    UINT old_width, old_height;
    HANDLE old_size;
    BOOL refreshed;

    if (!hwnd || !rdp_fb_size(width, height)) return FALSE;
    old_size = NtUserGetProp(hwnd, size_prop);
    pthread_mutex_lock(&display_mutex);
    old_width = display_width;
    old_height = display_height;
    display_width = width;
    display_height = height;
    reset_virtual = TRUE;
    pthread_mutex_unlock(&display_mutex);

    refreshed = NtUserSetProp(hwnd, size_prop, ULongToHandle(MAKELONG(width, height))) &&
                __wine_refresh_display_devices();
    pthread_mutex_lock(&display_mutex);
    reset_virtual = FALSE;
    pthread_mutex_unlock(&display_mutex);

    if (refreshed && NtUserEnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS, &mode, 0) &&
        mode.dmPelsWidth == width && mode.dmPelsHeight == height && mode.dmBitsPerPel == 32 &&
        NtUserSetWindowPos(hwnd, 0, 0, 0, width, height, SWP_NOZORDER | SWP_NOACTIVATE))
    {
        TRACE("published RDP display %ux%u\n", width, height);
        return TRUE;
    }

    ERR("failed to publish RDP display %ux%u (reported %ux%u)\n",
        width, height, mode.dmPelsWidth, mode.dmPelsHeight);
    pthread_mutex_lock(&display_mutex);
    display_width = old_width;
    display_height = old_height;
    pthread_mutex_unlock(&display_mutex);
    if (old_size) NtUserSetProp(hwnd, size_prop, old_size);
    else NtUserRemoveProp(hwnd, size_prop);
    __wine_refresh_display_devices();
    return FALSE;
}

UINT rdp_update_display_devices(const struct gdi_device_manager *manager, void *param)
{
    struct pci_id pci_id = {0};
    struct gdi_monitor monitor = {0};
    DEVMODEW mode = {.dmSize = sizeof(mode)};
    BOOL creator, reset;

    pthread_mutex_lock(&display_mutex);
    mode.dmPelsWidth = display_width;
    mode.dmPelsHeight = display_height;
    creator = desktop_creator;
    reset = reset_virtual;
    pthread_mutex_unlock(&display_mutex);

    /* Explorer publishes its physical output before starting child processes.
     * The creating process already knows the dimensions from CreateDesktop. */
    if (!creator)
    {
        HWND desktop = NULL;
        DWORD size;

        /* Do not call GetDesktopWindow here: it can start Explorer while
         * win32u holds its display initialization lock. */
        SERVER_START_REQ(get_desktop_window)
        {
            req->force = FALSE;
            if (!wine_server_call(req)) desktop = wine_server_ptr_handle(reply->top_window);
        }
        SERVER_END_REQ;
        size = desktop ? HandleToULong(NtUserGetProp(desktop, size_prop)) : 0;
        if (rdp_fb_size(LOWORD(size), HIWORD(size)))
        {
            mode.dmPelsWidth = LOWORD(size);
            mode.dmPelsHeight = HIWORD(size);
        }
    }

    mode.dmFields = DM_DISPLAYORIENTATION | DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT |
                    DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY | DM_POSITION;
    mode.dmBitsPerPel = 32;
    mode.dmDisplayFrequency = rdp_refresh_rate();
    monitor.rc_monitor.right = mode.dmPelsWidth;
    monitor.rc_monitor.bottom = mode.dmPelsHeight;
    monitor.rc_work = monitor.rc_monitor;

    manager->add_gpu(NULL, &pci_id, NULL, param);
    manager->add_source("RDP", DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE |
                        DISPLAY_DEVICE_REMOTE | WINE_DISPLAY_DEVICE_FIXED_VIRTUAL |
                        (reset ? WINE_DISPLAY_DEVICE_RESET_VIRTUAL : 0), 96, param);
    manager->add_monitor(&monitor, param);
    manager->add_modes(&mode, 1, &mode, param);
    return STATUS_SUCCESS;
}
