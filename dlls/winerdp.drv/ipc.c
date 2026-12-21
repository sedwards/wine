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

#ifndef RDP_FRAMEBUFFER_STANDALONE
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "ipc.h"

static int socket_cloexec(void)
{
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd != -1 && fcntl(fd, F_SETFD, FD_CLOEXEC) == -1)
    {
        close(fd);
        return -1;
    }
    return fd;
}

/* The socket lives in a private random directory. Reject arbitrary paths
 * obtained from desktop properties before using them for IPC or mkstemp. */
int rdp_ipc_valid_path(const char *path)
{
    char prefix[48], dir[RDP_IPC_PATH_MAX];
    struct stat st;
    size_t len, n;
    unsigned int i;

    snprintf(prefix, sizeof(prefix), "/tmp/wine-rdp-%lu-", (unsigned long)geteuid());
    n = strlen(prefix);
    len = strlen(path);
    if (len != n + 6 + sizeof("/socket") - 1 || len >= sizeof(dir) ||
        strncmp(path, prefix, n) || strcmp(path + n + 6, "/socket")) return 0;
    for (i = 0; i < 6; ++i)
    {
        char c = path[n + i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9'))) return 0;
    }
    memcpy(dir, path, n + 6);
    dir[n + 6] = 0;
    if (lstat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0777) != 0700) return 0;
    if (lstat(path, &st) || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) return 0;
    return 1;
}

int rdp_ipc_start(struct rdp_ipc *ipc)
{
    struct sockaddr_un addr = {0};
    char dir[RDP_IPC_PATH_MAX];
    int saved_errno;

    ipc->fd = -1;
    ipc->path[0] = 0;
    snprintf(dir, sizeof(dir), "/tmp/wine-rdp-%lu-XXXXXX", (unsigned long)geteuid());
    if (!mkdtemp(dir)) return 0;
    if (strlen(dir) + sizeof("/socket") > sizeof(ipc->path))
    {
        errno = ENAMETOOLONG;
        goto failed;
    }
    strcpy(ipc->path, dir);
    strcat(ipc->path, "/socket");
    if (strlen(ipc->path) >= sizeof(addr.sun_path))
    {
        errno = ENAMETOOLONG;
        goto failed;
    }
    if ((ipc->fd = socket_cloexec()) == -1) goto failed;
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, ipc->path);
    if (bind(ipc->fd, (struct sockaddr *)&addr, sizeof(addr)) ||
        chmod(ipc->path, 0600)) goto failed;
    return 1;

failed:
    saved_errno = errno;
    if (ipc->fd != -1) close(ipc->fd);
    if (ipc->path[0]) unlink(ipc->path);
    rmdir(dir);
    ipc->fd = -1;
    ipc->path[0] = 0;
    errno = saved_errno;
    return 0;
}

void rdp_ipc_stop(struct rdp_ipc *ipc)
{
    char *slash;

    if (ipc->fd == -1) return;
    close(ipc->fd);
    unlink(ipc->path);
    if ((slash = strrchr(ipc->path, '/')))
    {
        char cursor_path[RDP_IPC_PATH_MAX + 24];
        *slash = 0;
        snprintf(cursor_path, sizeof(cursor_path), "%s/cursor-shape", ipc->path);
        unlink(cursor_path);
        snprintf(cursor_path, sizeof(cursor_path), "%s/cursor-pos", ipc->path);
        unlink(cursor_path);
        rmdir(ipc->path);
    }
    ipc->fd = -1;
    ipc->path[0] = 0;
}

int rdp_ipc_send(const char *path, const struct rdp_surface_message *message, int fd)
{
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control;
    struct sockaddr_un addr = {0};
    struct iovec iov = {(void *)message, sizeof(*message)};
    struct msghdr msg = {0};
    struct cmsghdr *cmsg;
    int sock, ret;

    if (!rdp_ipc_valid_path(path) || strlen(path) >= sizeof(addr.sun_path)) return 0;
    if ((sock = socket_cloexec()) == -1) return 0;
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, path);
    memset(&control, 0, sizeof(control));
    msg.msg_name = &addr;
    msg.msg_namelen = sizeof(addr);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);
    cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
    ret = sendmsg(sock, &msg, MSG_DONTWAIT) == sizeof(*message);
    close(sock);
    return ret;
}

int rdp_ipc_receive(struct rdp_ipc *ipc, struct rdp_surface_message *message, int *fd)
{
    union { struct cmsghdr align; char bytes[CMSG_SPACE(8 * sizeof(int))]; } control;
    struct iovec iov = {message, sizeof(*message)};
    struct msghdr msg = {0};
    struct cmsghdr *cmsg;
    ssize_t ret;
    unsigned int count = 0, i, n;
    int value;

    *fd = -1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);
    ret = recvmsg(ipc->fd, &msg, MSG_DONTWAIT);
    if (ret < 0)
    {
        if (errno == EAGAIN) return 0;
#if EWOULDBLOCK != EAGAIN
        if (errno == EWOULDBLOCK) return 0;
#endif
        return -1;
    }

    for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg))
    {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
            cmsg->cmsg_len < CMSG_LEN(0)) continue;
        n = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (i = 0; i < n; ++i)
        {
            memcpy(&value, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(value));
            if (!count++) *fd = value;
            else close(value);
        }
    }
    if (ret != (ssize_t)sizeof(*message) || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
        count != 1 || message->magic != RDP_IPC_MAGIC ||
        message->version != RDP_IPC_VERSION || !message->hwnd || !message->pid ||
        !message->generation || fcntl(*fd, F_SETFD, FD_CLOEXEC) == -1)
    {
        if (*fd != -1) close(*fd);
        *fd = -1;
        return -1;
    }
    return 1;
}
