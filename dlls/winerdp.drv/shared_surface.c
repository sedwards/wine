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
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "shared_surface.h"

int rdp_shared_damage(const struct rdp_shared_header *old, const struct rdp_shared_header *next,
                      uint32_t width, uint32_t height, struct rdp_rect *damage)
{
    const struct rdp_rect *r = &next->damage;

    if (!old->initialized || !next->initialized || next->serial != old->serial + 1 ||
        r->left < 0 || r->top < 0 || r->right <= r->left || r->bottom <= r->top ||
        (uint32_t)r->right > width || (uint32_t)r->bottom > height) return 0;
    *damage = *r;
    return 1;
}

void rdp_shared_init(struct rdp_shared_surface *surface)
{
    memset(surface, 0, sizeof(*surface));
    surface->fd = surface->reader_fd = -1;
}

static int map_surface(struct rdp_shared_surface *surface, int write)
{
    size_t size = rdp_fb_size(surface->message.width, surface->message.height);
    void *map;

    if (!size) return 0;
    surface->length = sizeof(*surface->header) + size;
    map = mmap(NULL, surface->length, PROT_READ | (write ? PROT_WRITE : 0),
               MAP_SHARED, surface->fd, 0);
    if (map == MAP_FAILED) return 0;
    surface->header = map;
    surface->fb.width = surface->message.width;
    surface->fb.height = surface->message.height;
    surface->fb.stride = (size_t)surface->fb.width * 4;
    surface->fb.size = size;
    surface->fb.pixels = (uint8_t *)(surface->header + 1);
    return 1;
}

int rdp_shared_create(struct rdp_shared_surface *surface, const char *path,
                      uint32_t hwnd, uint32_t pid, uint64_t generation,
                      uint32_t width, uint32_t height)
{
    char filename[RDP_IPC_PATH_MAX + 16], *slash;
    size_t size = rdp_fb_size(width, height);
    struct stat st;

    if (!size || !rdp_ipc_valid_path(path)) return 0;
    strcpy(filename, path);
    slash = strrchr(filename, '/');
    strcpy(slash + 1, "surface-XXXXXX");
    if ((surface->fd = mkstemp(filename)) == -1) return 0;
    /* Independent open file descriptions are essential for flock, even
     * when the owner and a producer are in the same Unix process. */
    surface->reader_fd = open(filename, O_RDONLY | O_NOFOLLOW);
    if (unlink(filename) || surface->reader_fd == -1 ||
        fcntl(surface->fd, F_SETFD, FD_CLOEXEC) == -1 ||
        fcntl(surface->reader_fd, F_SETFD, FD_CLOEXEC) == -1 ||
        fstat(surface->fd, &st) || st.st_uid != geteuid() ||
        ftruncate(surface->fd, sizeof(*surface->header) + size)) goto failed;

    surface->message.magic = RDP_IPC_MAGIC;
    surface->message.version = RDP_IPC_VERSION;
    surface->message.hwnd = hwnd;
    surface->message.pid = pid;
    surface->message.generation = generation;
    surface->message.width = width;
    surface->message.height = height;
    if (!map_surface(surface, 1)) goto failed;
    return 1;

failed:
    rdp_shared_close(surface);
    return 0;
}

/* Consumes fd on both success and failure. */
int rdp_shared_open(struct rdp_shared_surface *surface, const struct rdp_surface_message *message, int fd)
{
    struct stat st;
    size_t size = rdp_fb_size(message->width, message->height);

    surface->fd = fd;
    surface->message = *message;
    if (message->version != RDP_IPC_VERSION || !size || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_nlink || (st.st_mode & 0077) || st.st_size != (off_t)(sizeof(*surface->header) + size) ||
        (fcntl(fd, F_GETFL) & O_ACCMODE) != O_RDONLY || !map_surface(surface, 0))
    {
        rdp_shared_close(surface);
        return 0;
    }
    return 1;
}

int rdp_shared_lock(struct rdp_shared_surface *surface, int write)
{
    int ret;
    if (surface->fd == -1) return 0;
    do ret = flock(surface->fd, write ? LOCK_EX : LOCK_SH | LOCK_NB);
    while (ret == -1 && errno == EINTR);
    return !ret;
}

void rdp_shared_unlock(struct rdp_shared_surface *surface)
{
    flock(surface->fd, LOCK_UN);
}

void rdp_shared_close(struct rdp_shared_surface *surface)
{
    if (surface->header) munmap(surface->header, surface->length);
    if (surface->reader_fd != -1) close(surface->reader_fd);
    if (surface->fd != -1) close(surface->fd);
    rdp_shared_init(surface);
}
