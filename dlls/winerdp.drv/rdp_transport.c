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

/* This file must not include Wine's Win32 headers: WinPR has its own
 * definitions of Windows-compatible types. */
#include <freerdp/listener.h>

#include "rdp_transport.h"

int rdp_transport_probe(void)
{
    freerdp_listener *listener;

    if (!(listener = freerdp_listener_new())) return 0;
    /* Allocation only: Open(), OpenLocal() and peer acceptance are
     * intentionally deferred until authentication and session ownership exist. */
    freerdp_listener_free(listener);
    return 1;
}
