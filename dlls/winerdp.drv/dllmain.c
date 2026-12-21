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

#include <stdarg.h>
#include "windef.h"
#include "winbase.h"
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    NTSTATUS status;

    if (reason != DLL_PROCESS_ATTACH) return TRUE;

    DisableThreadLibraryCalls(instance);
    if ((status = __wine_init_unix_call()))
    {
        ERR("Cannot initialize RDP Unix library, status %#lx\n", status);
        return FALSE;
    }

    if ((status = WINE_UNIX_CALL(rdpdrv_unix_func_probe, NULL)))
    {
        ERR("RDP graphics driver initialization failed, status %#lx\n", status);
        return FALSE;
    }

    /* Only the Explorer owner starts a listener; never start one in DllMain. */
    return TRUE;
}

BOOL WINAPI RdpDesktopPrepare(HWND hwnd, UINT width, UINT height)
{
    struct rdp_desktop_start_params params = {HandleToULong(hwnd), width, height, {0}};
    return !WINE_UNIX_CALL(rdpdrv_unix_func_desktop_prepare, &params);
}

BOOL WINAPI RdpDesktopStart(HWND hwnd, UINT width, UINT height, WCHAR *path)
{
    struct rdp_desktop_start_params params = {HandleToULong(hwnd), width, height, {0}};
    unsigned int i;
    NTSTATUS status;

    if ((status = WINE_UNIX_CALL(rdpdrv_unix_func_desktop_start, &params)))
    {
        ERR("RDP Unix desktop start failed, status %#lx\n", status);
        return FALSE;
    }
    for (i = 0; i < RDP_IPC_PATH_MAX; ++i) path[i] = (unsigned char)params.path[i];
    return TRUE;
}

void WINAPI RdpDesktopTick(void)
{
    WINE_UNIX_CALL(rdpdrv_unix_func_desktop_tick, NULL);
}

void WINAPI RdpDesktopStop(void)
{
    WINE_UNIX_CALL(rdpdrv_unix_func_desktop_stop, NULL);
}

BOOL WINAPI RdpDesktopBackground(const void *bits, UINT width, UINT height)
{
    struct rdp_background_params params = {(UINT_PTR)bits, width, height};
    return !WINE_UNIX_CALL(rdpdrv_unix_func_desktop_background, &params);
}

UINT WINAPI RdpDesktopControl(UINT operation)
{
    struct rdp_desktop_control_params params = {operation, 0};
    if (WINE_UNIX_CALL(rdpdrv_unix_func_desktop_control, &params)) return 0;
    return params.result;
}
