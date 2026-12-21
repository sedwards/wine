/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_RDP_GPU_DEVICE_H
#define __WINE_RDP_GPU_DEVICE_H

#include <stdint.h>

#define RDP_GPU_PATH_MAX 512

/* Identity describes a verified Linux DRM render node, not a Vulkan/EGL
 * enumeration index. An accessible node is not proof of codec support. */
struct rdp_gpu_device
{
    uint32_t major_id, minor_id;
    char physical_path[RDP_GPU_PATH_MAX];
};

int rdp_gpu_device_probe(const char *path, struct rdp_gpu_device *device);
int rdp_gpu_device_same(const struct rdp_gpu_device *a, const struct rdp_gpu_device *b);
void rdp_gpu_device_report(const char *requested);

#endif
