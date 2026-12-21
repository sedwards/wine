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

#ifndef __WINE_RDPDRV_H
#define __WINE_RDPDRV_H

#include "wine/gdi_driver.h"
#include "framebuffer.h"
#include "ipc.h"
#include "rdp_transport.h"

void rdp_set_cursor(HWND hwnd, HCURSOR handle);
BOOL rdp_set_cursor_pos(INT x, INT y);
BOOL rdp_create_desktop(const WCHAR *name, UINT width, UINT height);
BOOL rdp_display_resize(HWND hwnd, UINT width, UINT height);
UINT rdp_update_display_devices(const struct gdi_device_manager *manager, void *param);
BOOL rdp_create_window_surface(HWND hwnd, BOOL layered, const RECT *rect, struct window_surface **surface);
void rdp_window_pos_changed(HWND hwnd, HWND insert_after, HWND owner_hint, UINT flags,
                            const struct window_rects *rects, struct window_surface *surface);
void rdp_destroy_window(HWND hwnd);

/* Process-local diagnostic compositor. Desktop-wide composition lives in compositor.c. */
void rdp_compose_process_frame(struct rdp_framebuffer *target);

NTSTATUS rdp_desktop_start(void *args);
NTSTATUS rdp_desktop_prepare(void *args);
NTSTATUS rdp_desktop_tick(void *args);
NTSTATUS rdp_desktop_compose(void *args);
NTSTATUS rdp_desktop_input(void *args);
NTSTATUS rdp_desktop_input_release(void *args);
NTSTATUS rdp_desktop_stop(void *args);
NTSTATUS rdp_desktop_background(void *args);
NTSTATUS rdp_desktop_control(void *args);
void rdp_dispatch_input(const struct rdp_input_event *event, UINT width, UINT height);
void rdp_release_input(void);
BOOL rdp_get_session_path(char path[RDP_IPC_PATH_MAX]);

#endif
