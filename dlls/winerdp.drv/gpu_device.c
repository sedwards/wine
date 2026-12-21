/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#if 0
#pragma makedep unix
#endif

#ifndef RDP_GPU_STANDALONE
#include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_device.h"

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

int rdp_gpu_device_probe(const char *path, struct rdp_gpu_device *device)
{
    char sysfs[128], *node = NULL, *physical = NULL, *name;
    struct stat st;
    int fd, ok = 0;

    memset(device, 0, sizeof(*device));
    if (!path || !*path || (fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK)) == -1) return 0;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 226) goto done;
    snprintf(sysfs, sizeof(sysfs), "/sys/dev/char/%u:%u", major(st.st_rdev), minor(st.st_rdev));
    if (!(node = realpath(sysfs, NULL))) goto done;
    name = strrchr(node, '/');
    if (!name || strncmp(name + 1, "renderD", 7) ||
        !name[8] || strspn(name + 8, "0123456789") != strlen(name + 8)) goto done;
    snprintf(sysfs, sizeof(sysfs), "/sys/dev/char/%u:%u/device", major(st.st_rdev), minor(st.st_rdev));
    if (!(physical = realpath(sysfs, NULL)) || strlen(physical) >= sizeof(device->physical_path)) goto done;
    device->major_id = major(st.st_rdev);
    device->minor_id = minor(st.st_rdev);
    strcpy(device->physical_path, physical);
    ok = 1;
done:
    free(physical);
    free(node);
    close(fd);
    return ok;
}
#else
int rdp_gpu_device_probe(const char *path, struct rdp_gpu_device *device)
{
    (void)path;
    memset(device, 0, sizeof(*device));
    return 0;
}
#endif

int rdp_gpu_device_same(const struct rdp_gpu_device *a, const struct rdp_gpu_device *b)
{
    return a->physical_path[0] && b->physical_path[0] &&
           a->major_id == b->major_id && a->minor_id == b->minor_id &&
           !strcmp(a->physical_path, b->physical_path);
}

void rdp_gpu_device_report(const char *requested)
{
    struct rdp_gpu_device device;
#ifdef __linux__
    DIR *dir;
    struct dirent *entry;
    unsigned int accessible = 0;
    char path[RDP_GPU_PATH_MAX];
    int len;
#endif

    if (requested && *requested)
    {
        if (rdp_gpu_device_probe(requested, &device))
            fprintf(stderr, "winerdp: requested DRM render node %s (%u:%u, %s) accessible; codec support unverified\n",
                    requested, device.major_id, device.minor_id, device.physical_path);
        else fprintf(stderr, "winerdp: requested DRM render node %s could not be verified; diagnostic only\n", requested);
        return;
    }
#ifdef __linux__
    if ((dir = opendir("/dev/dri")))
    {
        while ((entry = readdir(dir)))
        {
            if (strncmp(entry->d_name, "renderD", 7)) continue;
            len = snprintf(path, sizeof(path), "/dev/dri/%s", entry->d_name);
            if (len < 0 || (size_t)len >= sizeof(path) || !rdp_gpu_device_probe(path, &device)) continue;
            ++accessible;
            fprintf(stderr, "winerdp: DRM candidate %s (%u:%u, %s)\n",
                    path, device.major_id, device.minor_id, device.physical_path);
        }
        closedir(dir);
    }
    fprintf(stderr, "winerdp: %u accessible verified render node(s); no automatic device selection or codec claim\n", accessible);
#else
    fprintf(stderr, "winerdp: DRM render-node discovery unavailable on this host\n");
#endif
}
