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
#include "winuser.h"
#include "wine/rdp_driver.h"
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

/* These handles are managed exclusively by the Explorer owner thread,
 * outside DllMain. Never free Unix session state while a worker is live. */
static HANDLE stop_event, input_thread, compose_thread;
static HDESK owner_desktop;
static HWND owner_window;
static BOOL owner_busy;

struct worker_start
{
    HANDLE ready;
    BOOL attached, input;
};

/* USER calls on a worker can require a synchronous message to Explorer.
 * Service sent messages while joining, but do not dispatch arbitrary posted
 * messages or reenter owner lifecycle operations. */
static DWORD wait_worker(DWORD count, const HANDLE *handles)
{
    MSG msg;
    DWORD result;

    for (;;)
    {
        result = MsgWaitForMultipleObjectsEx(count, handles, INFINITE, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
        if (result < WAIT_OBJECT_0 + count) return result;
        if (result == WAIT_OBJECT_0 + count)
            PeekMessageW(&msg, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        else
        {
            ERR("RDP worker wait failed, error %lu\n", GetLastError());
            return WaitForMultipleObjects(count, handles, FALSE, INFINITE);
        }
    }
}

static UINT compose_fps(void)
{
    WCHAR value[16];
    DWORD len = GetEnvironmentVariableW(L"WINE_RDP_FPS", value, ARRAY_SIZE(value));
    UINT i, fps = 0;

    if (len && len < ARRAY_SIZE(value))
    {
        for (i = 0; i < len && value[i] >= '0' && value[i] <= '9' && fps <= 240; ++i)
            fps = fps * 10 + value[i] - '0';
        if (i == len && fps >= 15 && fps <= 240) return fps;
    }
    return 60;
}

static DWORD WINAPI desktop_worker(void *arg)
{
    struct worker_start *start = arg;
    BOOL input = start->input, attached;
    LARGE_INTEGER frequency, now;
    LONGLONG interval, deadline;
    UINT fps;
    DWORD delay;

    /* CreateThread supplies the TEB and Wine server thread. Explicitly
     * attach before making any USER calls that could create a queue. */
    attached = start->attached = SetThreadDesktop(owner_desktop) && GetDesktopWindow() == owner_window;
    if (!attached) ERR("RDP %s thread could not attach to owner desktop, error %lu\n",
                              input ? "input" : "compositor", GetLastError());
    SetEvent(start->ready);
    /* The caller may now destroy the startup record. */
    if (!attached) return 1;
    SetThreadDescription(GetCurrentThread(), input ? L"wine_rdp_input" : L"wine_rdp_compose");
    TRACE("RDP %s worker attached to desktop %p, thread %#lx\n",
          input ? "input" : "compositor", owner_window, GetCurrentThreadId());
    if (input)
    {
        while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT)
        {
            if (WINE_UNIX_CALL(rdpdrv_unix_func_desktop_input, NULL))
                WaitForSingleObject(stop_event, 20);
        }
        WINE_UNIX_CALL(rdpdrv_unix_func_desktop_input_release, NULL);
        return 0;
    }

    fps = compose_fps();
    if (!QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&now))
    {
        do WINE_UNIX_CALL(rdpdrv_unix_func_desktop_compose, NULL);
        while (WaitForSingleObject(stop_event, (1000 + fps - 1) / fps) == WAIT_TIMEOUT);
        return 0;
    }
    interval = (frequency.QuadPart + fps - 1) / fps;
    deadline = now.QuadPart;
    while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT)
    {
        WINE_UNIX_CALL(rdpdrv_unix_func_desktop_compose, NULL);
        QueryPerformanceCounter(&now);
        if (now.QuadPart - deadline >= interval) deadline = now.QuadPart;
        deadline += interval;
        delay = deadline > now.QuadPart ? (DWORD)(((deadline - now.QuadPart) * 1000 + frequency.QuadPart - 1) / frequency.QuadPart) : 0;
        if (WaitForSingleObject(stop_event, delay) != WAIT_TIMEOUT) break;
        /* The deadline may be reached early because of timer granularity. */
        while (QueryPerformanceCounter(&now) && now.QuadPart < deadline)
            if (WaitForSingleObject(stop_event, 1) != WAIT_TIMEOUT) return 0;
    }
    return 0;
}

static BOOL start_worker(HANDLE *thread, BOOL input)
{
    struct worker_start start = {0};
    HANDLE handles[2];
    BOOL attached;

    start.input = input;
    if (!(start.ready = CreateEventW(NULL, TRUE, FALSE, NULL))) return FALSE;
    if (!(*thread = CreateThread(NULL, 0, desktop_worker, &start, 0, NULL)))
    {
        CloseHandle(start.ready);
        return FALSE;
    }
    handles[0] = start.ready;
    handles[1] = *thread;
    /* A worker that exits before announcing readiness must not hang startup. */
    attached = wait_worker(ARRAY_SIZE(handles), handles) == WAIT_OBJECT_0 && start.attached;
    CloseHandle(start.ready);
    return attached;
}

static void stop_workers(void)
{
    if (stop_event) SetEvent(stop_event);
    if (input_thread)
    {
        wait_worker(1, &input_thread);
        CloseHandle(input_thread);
        input_thread = NULL;
    }
    if (compose_thread)
    {
        wait_worker(1, &compose_thread);
        CloseHandle(compose_thread);
        compose_thread = NULL;
    }
    if (stop_event) CloseHandle(stop_event);
    stop_event = NULL;
}

static BOOL start_workers(void)
{
    if ((stop_event = CreateEventW(NULL, TRUE, FALSE, NULL)) &&
        start_worker(&input_thread, TRUE) && start_worker(&compose_thread, FALSE)) return TRUE;
    ERR("could not start RDP desktop workers\n");
    stop_workers();
    return FALSE;
}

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
    NTSTATUS status = 0;

    if (owner_window || owner_busy) return FALSE;
    owner_busy = TRUE;
    owner_desktop = GetThreadDesktop(GetCurrentThreadId());
    owner_window = hwnd;
    if (!owner_desktop || (status = WINE_UNIX_CALL(rdpdrv_unix_func_desktop_start, &params)))
    {
        ERR("RDP Unix desktop start failed, desktop %p status %#lx\n", owner_desktop, status);
        owner_desktop = NULL;
        owner_window = NULL;
        owner_busy = FALSE;
        return FALSE;
    }
    if (!start_workers())
    {
        WINE_UNIX_CALL(rdpdrv_unix_func_desktop_stop, NULL);
        owner_desktop = NULL;
        owner_window = NULL;
        owner_busy = FALSE;
        return FALSE;
    }
    owner_busy = FALSE;
    for (i = 0; i < RDP_IPC_PATH_MAX; ++i) path[i] = (unsigned char)params.path[i];
    return TRUE;
}

void WINAPI RdpDesktopTick(void)
{
    if (!owner_window || owner_busy) return;
    owner_busy = TRUE;
    WINE_UNIX_CALL(rdpdrv_unix_func_desktop_tick, NULL);
    owner_busy = FALSE;
}

void WINAPI RdpDesktopStop(void)
{
    if (!owner_window || owner_busy) return;
    owner_busy = TRUE;
    stop_workers();
    WINE_UNIX_CALL(rdpdrv_unix_func_desktop_stop, NULL);
    owner_window = NULL;
    owner_desktop = NULL;
    owner_busy = FALSE;
}

BOOL WINAPI RdpDesktopBackground(const void *bits, UINT width, UINT height)
{
    struct rdp_background_params params = {(UINT_PTR)bits, width, height};
    if (!owner_window || owner_busy) return FALSE;
    return !WINE_UNIX_CALL(rdpdrv_unix_func_desktop_background, &params);
}

UINT WINAPI RdpDesktopControl(UINT operation)
{
    struct rdp_desktop_control_params params = {operation, 0};
    struct rdp_desktop_control_params query = {WINE_RDP_CTL_STATUS, 0};
    BOOL restart;
    NTSTATUS status;

    if (!owner_window || owner_busy) return 0;
    owner_busy = TRUE;
    restart = operation == WINE_RDP_CTL_STOP || operation == WINE_RDP_CTL_START;
    if (operation == WINE_RDP_CTL_START &&
        !WINE_UNIX_CALL(rdpdrv_unix_func_desktop_control, &query) && query.result && stop_event)
    {
        owner_busy = FALSE;
        return query.result;
    }
    if (restart) stop_workers();
    status = WINE_UNIX_CALL(rdpdrv_unix_func_desktop_control, &params);
    if (restart && !start_workers())
    {
        /* No worker can access the transport now. Do not leave a listener
         * accepting input that nobody will consume. A later START can retry. */
        query.operation = WINE_RDP_CTL_STOP;
        WINE_UNIX_CALL(rdpdrv_unix_func_desktop_control, &query);
        params.result = 0;
    }
    owner_busy = FALSE;
    return status ? 0 : params.result;
}
