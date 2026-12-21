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
#include "rdp.h"

/* Transitional foreground supervisor; Explorer still owns the listener.
 * Do not run this mode in the SCM service's noninteractive window station. */
static int host_desktop(void)
{
    static const WCHAR * const required[] =
    {
        L"WINE_RDP_CERT", L"WINE_RDP_KEY", L"WINE_RDP_SAM", L"WINE_RDP_USER"
    };
    WCHAR command[] = L"explorer.exe /desktop=shell,1024x768,rdp null.exe";
    WCHAR startup_desktop[] = L"WinSta0\\Default";
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(required); ++i)
    {
        if (!GetEnvironmentVariableW(required[i], NULL, 0))
        {
            fwprintf(stderr, L"Missing required RDP environment variable: %ls\n", required[i]);
            return 1;
        }
    }

    /* Match a normal interactive Explorer launch, rather than inheriting
     * the supervisor's desktop (which may be a service or named virtual
     * desktop). Do not start in shell: Explorer must create/attach that
     * desktop and establish its owner itself. Keep USER32 delay-loaded. */
    si.cb = sizeof(si);
    si.lpDesktop = startup_desktop;
    if (!CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
    {
        fprintf(stderr, "Unable to start RDP Explorer desktop, error %lu\n", GetLastError());
        return 1;
    }
    fprintf(stderr, "RDP Explorer launched on WinSta0\\Default (pid %lu); waiting for desktop host\n", pi.dwProcessId);
    CloseHandle(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0)
    {
        if (!GetExitCodeProcess(pi.hProcess, &code))
        {
            fprintf(stderr, "Unable to query RDP Explorer exit status, error %lu\n", GetLastError());
            code = 1;
        }
        else if (code) fprintf(stderr, "RDP Explorer exited with status %lu\n", code);
    }
    else fprintf(stderr, "Unable to wait for RDP Explorer, error %lu\n", GetLastError());
    CloseHandle(pi.hProcess);
    return code;
}

int rdp_main(int argc, WCHAR *argv[])
{
    HWND desktop;
    DWORD_PTR result = 0;
    UINT operation = WINE_RDP_CTL_START;

    if (argc == 2 && !lstrcmpiW(argv[1], L"/host")) return host_desktop();
    if (argc != 2) goto usage;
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
    puts("Usage: termsv.exe /host | /start | /status | /stop | /disconnect");
    return 1;
}
