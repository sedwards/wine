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
#include "rdp_transport.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

static NTSTATUS rdpdrv_unix_probe(void *args)
{
    if (!rdp_transport_probe()) return STATUS_NO_MEMORY;

    TRACE("FreeRDP listener allocation succeeded\n");
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    rdpdrv_unix_probe,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == rdpdrv_unix_func_count);

#ifdef _WIN64
/* The probe accepts no arguments or pointers, so the native ABI is sufficient. */
const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    rdpdrv_unix_probe,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == rdpdrv_unix_func_count);
#endif
