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

#include "ntstatus.h"
#include "unixlib.h"
#include "rdpdrv.h"
#include "rdp_transport.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

static const struct user_driver_funcs rdpdrv_funcs =
{
    .pCreateDesktop = rdp_create_desktop,
    .pUpdateDisplayDevices = rdp_update_display_devices,
    .pCreateWindowSurface = rdp_create_window_surface,
    .pWindowPosChanged = rdp_window_pos_changed,
    .pDestroyWindow = rdp_destroy_window,
};

static NTSTATUS rdpdrv_unix_probe(void *args)
{
    if (!rdp_transport_probe()) return STATUS_NO_MEMORY;

    __wine_set_user_driver(&rdpdrv_funcs, WINE_GDI_DRIVER_VERSION);
    TRACE("RDP software surface driver registered\n");
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    rdpdrv_unix_probe,
    rdp_desktop_start,
    rdp_desktop_tick,
    rdp_desktop_stop,
    rdp_desktop_background,
    rdp_desktop_control,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == rdpdrv_unix_func_count);

#ifdef _WIN64
/* All calls use pointer-free, fixed-width parameters or no parameters. */
const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    rdpdrv_unix_probe,
    rdp_desktop_start,
    rdp_desktop_tick,
    rdp_desktop_stop,
    rdp_desktop_background,
    rdp_desktop_control,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == rdpdrv_unix_func_count);
#endif
