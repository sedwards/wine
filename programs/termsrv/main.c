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

#include <stdio.h>
#include <windows.h>

#include "wine/rdp_driver.h"

int __cdecl wmain(int argc, WCHAR *argv[])
{
    HWND desktop;
    DWORD_PTR result = 0;
    UINT operation = WINE_RDP_CTL_START;

    if (argc > 2) goto usage;
    if (argc == 2)
    {
        if (!lstrcmpiW(argv[1], L"/status")) operation = WINE_RDP_CTL_STATUS;
        else if (!lstrcmpiW(argv[1], L"/start")) operation = WINE_RDP_CTL_START;
        else if (!lstrcmpiW(argv[1], L"/stop")) operation = WINE_RDP_CTL_STOP;
        else if (!lstrcmpiW(argv[1], L"/disconnect")) operation = WINE_RDP_CTL_DISCONNECT;
        else goto usage;
    }

    desktop = GetDesktopWindow();
    if (!GetPropW(desktop, L"__wine_rdp_session"))
    {
        fprintf(stderr, "This process is not running on a Wine RDP desktop.\n");
        return 1;
    }
    if (!SendMessageTimeoutW(desktop, WINE_RDP_CONTROL_MESSAGE, operation, 0,
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 10000, &result))
    {
        fprintf(stderr, "The RDP desktop owner did not respond.\n");
        return 1;
    }
    if (operation == WINE_RDP_CTL_START || operation == WINE_RDP_CTL_STATUS)
    {
        if (result) printf("Wine RDP listener: 127.0.0.1:%u (NLA)\n", (unsigned int)result);
        else if (operation == WINE_RDP_CTL_START)
        {
            fprintf(stderr, "Unable to start listener; configure credentials in the desktop owner's environment.\n");
            return 1;
        }
        else puts("RDP compositor active; listener stopped.");
    }
    else
    {
        if (!result) return 1;
        puts(operation == WINE_RDP_CTL_STOP ? "RDP listener stopped; desktop preserved." :
                                              "RDP peer disconnect requested.");
    }
    return 0;

usage:
    puts("Usage: termsrv.exe [/start | /status | /stop | /disconnect]");
    return 1;
}
