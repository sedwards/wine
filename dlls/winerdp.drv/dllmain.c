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
        ERR("FreeRDP listener allocation failed, status %#lx\n", status);
        return FALSE;
    }

    /* Do not publish a nonfunctional graphics driver or start a listener.
     * This becomes a successful attach when the desktop backend is ready. */
    FIXME("FreeRDP is available, but the RDP graphics driver is not implemented\n");
    return FALSE;
}
