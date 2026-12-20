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

#ifndef __WINE_RDP_IPC_H
#define __WINE_RDP_IPC_H

#include <stdint.h>
#include <stddef.h>

/* Local, same-UID protocol. No native pointers or Wine/WinPR types. */
#define RDP_IPC_MAGIC 0x52445057u
#define RDP_IPC_VERSION 2u
#define RDP_IPC_PATH_MAX 104
#define RDP_IPC_MAX_SURFACES 256
#define RDP_IPC_MAX_BYTES (256u * 1024 * 1024)

struct rdp_surface_message
{
    uint32_t magic, version, hwnd, pid;
    uint64_t generation;
    uint32_t width, height;
};

struct rdp_ipc
{
    int fd;
    char path[RDP_IPC_PATH_MAX];
};

int rdp_ipc_start(struct rdp_ipc *ipc);
void rdp_ipc_stop(struct rdp_ipc *ipc);
int rdp_ipc_valid_path(const char *path);
int rdp_ipc_send(const char *path, const struct rdp_surface_message *message, int fd);
/* 1: valid descriptor received, 0: queue empty, -1: malformed/error. */
int rdp_ipc_receive(struct rdp_ipc *ipc, struct rdp_surface_message *message, int *fd);

#endif
