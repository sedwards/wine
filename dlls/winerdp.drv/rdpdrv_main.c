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

#include <stdlib.h>
#include <string.h>
#include "ntstatus.h"
#include "unixlib.h"
#include "rdpdrv.h"
#include "rdp_transport.h"
#include "wine/debug.h"
#include "wine/opengl_driver.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

static BOOL gpu_requested(void)
{
    const char *value = getenv("WINE_RDP_GPU");
    /* RDP is a graphics driver, not a 2D-only transport. Probe host
     * rendering by default; allow an explicit compatibility opt-out. */
    return !value || strcmp(value, "0");
}

static void rdp_client_destroy(struct client_surface *surface) {}
static void rdp_client_detach(struct client_surface *surface) {}
static void rdp_client_update(struct client_surface *surface) {}
static void rdp_client_present(struct client_surface *surface, HDC hdc) {}

static const struct client_surface_funcs rdp_client_funcs =
{
    .size = sizeof(struct client_surface),
    .destroy = rdp_client_destroy,
    .detach = rdp_client_detach,
    .update = rdp_client_update,
    .present = rdp_client_present,
};

static struct client_surface *rdp_create_client_surface(HWND hwnd, int format, BOOL raw)
{
    struct client_surface *surface = client_surface_create(&rdp_client_funcs, hwnd, format, raw);

    if (surface) surface->readback = gpu_requested();
    return surface;
}

static void rdp_init_egl_platform(struct egl_platform *platform)
{
    platform->type = EGL_PLATFORM_SURFACELESS_MESA;
    platform->native_display = 0;
    platform->headless = TRUE;
    platform->force_pbuffer_formats = TRUE;
}

static UINT rdp_opengl_init(UINT version, const struct opengl_funcs *funcs,
                            const struct opengl_driver_funcs **driver)
{
    static struct opengl_driver_funcs rdp_gl_driver;

    if (version != WINE_OPENGL_DRIVER_VERSION) return STATUS_REVISION_MISMATCH;
    __wine_enable_gdi_pixel_formats();
    if (!gpu_requested())
    {
        WARN("RDP OpenGL explicitly disabled by WINE_RDP_GPU=0\n");
        return STATUS_NOT_IMPLEMENTED;
    }
    if (!funcs->egl_handle || !*driver)
    {
        ERR("RDP OpenGL requires a successfully loaded host EGL backend\n");
        return STATUS_NOT_IMPLEMENTED;
    }
    /* Keep Wine's EGL/FBO implementation, but request a headless
     * display (including EGL device-platform fallback). The resulting
     * drawable feeds the same window surface as GDI. */
    rdp_gl_driver = **driver;
    rdp_gl_driver.p_init_egl_platform = rdp_init_egl_platform;
    *driver = &rdp_gl_driver;
    TRACE("RDP EGL/FBO presentation requested\n");
    return STATUS_SUCCESS;
}

/* Wine's server owns focus, activation and the stacking order. Unlike
 * X11/Wayland, there is no host top-level window to focus. Never call
 * SetForegroundWindow again from this notification: doing so can cause
 * reentrant activation or steal focus from a modal child. */
static void rdp_activate_window(HWND hwnd, HWND previous)
{
    TRACE("RDP foreground activated %p, previous %p\n", hwnd, previous);
}

static const struct user_driver_funcs rdpdrv_funcs =
{
    .dc_funcs.pCreateDC = __wine_create_software_display_dc,
    .dc_funcs.priority = GDI_PRIORITY_GRAPHICS_DRV,
    .pSetCursor = rdp_set_cursor,
    .pSetCursorPos = rdp_set_cursor_pos,
    .pActivateWindow = rdp_activate_window,
    .pCreateDesktop = rdp_create_desktop,
    .pUpdateDisplayDevices = rdp_update_display_devices,
    .pCreateWindowSurface = rdp_create_window_surface,
    .pCreateClientSurface = rdp_create_client_surface,
    .pOpenGLInit = rdp_opengl_init,
    .pWindowPosChanged = rdp_window_pos_changed,
    .pDestroyWindow = rdp_destroy_window,
};

static NTSTATUS rdpdrv_unix_probe(void *args)
{
    if (!rdp_transport_probe()) return STATUS_NO_MEMORY;

    if (!__wine_register_user_driver(&rdpdrv_funcs, WINE_GDI_DRIVER_VERSION))
    {
        ERR("RDP graphics registration failed (GDI driver ABI %u); check build and prior driver selection\n",
            WINE_GDI_DRIVER_VERSION);
        return STATUS_UNSUCCESSFUL;
    }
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
    rdp_desktop_prepare,
    rdp_desktop_compose,
    rdp_desktop_input,
    rdp_desktop_input_release,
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
    rdp_desktop_prepare,
    rdp_desktop_compose,
    rdp_desktop_input,
    rdp_desktop_input_release,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == rdpdrv_unix_func_count);
#endif
