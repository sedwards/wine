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

#ifndef __WINE_RDPDRV_UNIXLIB_H
#define __WINE_RDPDRV_UNIXLIB_H

#include <stdarg.h>
#include "winternl.h"
#include "wine/unixlib.h"

#include "ipc.h"

struct rdp_desktop_start_params
{
    UINT hwnd, width, height;
    char path[RDP_IPC_PATH_MAX];
};

enum rdpdrv_unix_func
{
    rdpdrv_unix_func_probe,
    rdpdrv_unix_func_desktop_start,
    rdpdrv_unix_func_desktop_tick,
    rdpdrv_unix_func_desktop_stop,
    rdpdrv_unix_func_count,
};

#endif
