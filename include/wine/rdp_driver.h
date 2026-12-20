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

#ifndef __WINE_RDP_DRIVER_H
#define __WINE_RDP_DRIVER_H

/* Private protocol between Explorer, winerdp.drv and termsrv.exe.
 * Control messages have only integer arguments and results. */
#define WINE_RDP_CONTROL_MESSAGE (WM_APP + 0x524)
#define WINE_RDP_CTL_STATUS 0
#define WINE_RDP_CTL_START 1
#define WINE_RDP_CTL_STOP 2
#define WINE_RDP_CTL_DISCONNECT 3

#endif
