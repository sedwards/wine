/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

/* Standalone contract tests; no GPU, Wine or FreeRDP required. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gpu_device.h"
#include "gpu_surface.h"
#include "encoder.h"

struct rdp_encoder_output { int marker; };
static unsigned int creates, destroys, encodes;
static int token;
static void *mock_create(const struct rdp_encoder_config *config)
{
    ++creates;
    return config->width ? &token : NULL;
}
static void mock_destroy(void *context)
{
    assert(context == &token);
    ++destroys;
}
static int mock_encode(void *context, const struct rdp_encoder_frame *frame, struct rdp_encoder_output *output)
{
    assert(context == &token && frame->cpu && !frame->gpu);
    ++encodes;
    output->marker = 42;
    return 1;
}
static unsigned int mock_hardware(void *context)
{
    assert(context == &token);
    return 1;
}

int main(void)
{
    struct rdp_gpu_layout l = {0}, bad;
    struct rdp_gpu_surface surface;
    struct rdp_gpu_device a = {0}, b;
    struct rdp_encoder_config config = {0};
    struct rdp_framebuffer fb = {0};
    struct rdp_encoder_frame frame = {0};
    struct rdp_encoder_output output = {0};
    const struct rdp_encoder_ops ops = {RDP_ENCODER_CPU_BGRA, mock_create, mock_destroy, mock_encode, mock_hardware};
    struct rdp_encoder *encoder;
    char name[] = "/tmp/wine-rdp-gpu-test-XXXXXX";
    int fd, fence[2], owned, fence_owned;

    l.version = RDP_GPU_LAYOUT_VERSION;
    l.generation = 1;
    l.width = l.height = 64;
    l.format = RDP_GPU_XRGB8888;
    l.plane_count = l.object_count = 1;
    l.object_size[0] = 16384;
    l.planes[0].stride = 256;
    assert(rdp_gpu_layout_valid(&l));
    bad = l; bad.version++; assert(!rdp_gpu_layout_valid(&bad));
    bad = l; bad.generation = 0; assert(!rdp_gpu_layout_valid(&bad));
    bad = l; bad.width = 8193; assert(!rdp_gpu_layout_valid(&bad));
    bad = l; bad.planes[0].stride = 255; assert(!rdp_gpu_layout_valid(&bad));
    bad = l; bad.planes[0].offset = UINT64_MAX; assert(!rdp_gpu_layout_valid(&bad));
    bad = l; bad.planes[0].modifier = 1; assert(!rdp_gpu_layout_valid(&bad));
    bad = l; bad.object_size[0]--; assert(!rdp_gpu_layout_valid(&bad));
    bad = l; bad.object_count = 2; bad.object_size[1] = 1; assert(!rdp_gpu_layout_valid(&bad));

    bad = l;
    bad.format = RDP_GPU_NV12;
    bad.plane_count = 2;
    bad.object_size[0] = 6144;
    bad.planes[0].stride = bad.planes[1].stride = 64;
    bad.planes[1].offset = 4096;
    assert(rdp_gpu_layout_valid(&bad));
    bad.planes[1].offset = 4095; assert(!rdp_gpu_layout_valid(&bad));
    bad.planes[1].offset = 0;
    bad.planes[1].object = 1;
    bad.object_count = 2;
    bad.object_size[0] = 4096; bad.object_size[1] = 2048;
    assert(rdp_gpu_layout_valid(&bad));
    bad.width = 63; assert(!rdp_gpu_layout_valid(&bad));

    /* Regular file and pipe are lifetime test doubles, not GPU handles. */
    fd = mkstemp(name);
    assert(fd >= 0 && !unlink(name) && !ftruncate(fd, 16384));
    assert(!pipe(fence));
    rdp_gpu_surface_init(&surface);
    assert(rdp_gpu_surface_ready(&surface) == -1);
    assert(!rdp_gpu_surface_acquire(&surface, &l, &fd, 0, -1));
    assert(!rdp_gpu_surface_acquire(&surface, &l, &fd, 1, fd));
    assert(rdp_gpu_surface_acquire(&surface, &l, &fd, 1, fence[0]));
    owned = surface.objects[0]; fence_owned = surface.acquire_fence;
    assert(owned != fd && fence_owned != fence[0]);
    assert(fcntl(owned, F_GETFD) & FD_CLOEXEC);
    assert(fcntl(fence_owned, F_GETFD) & FD_CLOEXEC);
    assert(!rdp_gpu_surface_acquire(&surface, &l, &fd, 1, -1));
    assert(rdp_gpu_surface_ready(&surface) == 0);
    assert(write(fence[1], "x", 1) == 1 && rdp_gpu_surface_ready(&surface) == 1);
    rdp_gpu_surface_close(&surface);
    assert(fcntl(owned, F_GETFD) == -1 && fcntl(fence_owned, F_GETFD) == -1);
    assert(fcntl(fd, F_GETFD) >= 0 && fcntl(fence[0], F_GETFD) >= 0);
    rdp_gpu_surface_close(&surface);
    assert(!ftruncate(fd, 1));
    assert(!rdp_gpu_surface_acquire(&surface, &l, &fd, 1, -1));
    assert(!surface.layout.object_count && surface.objects[0] == -1);
    close(fd); close(fence[0]); close(fence[1]);

    assert(!rdp_gpu_device_probe("/dev/null", &a));
    assert(!rdp_gpu_device_same(&a, &a));
    a.major_id = 226; a.minor_id = 128;
    strcpy(a.physical_path, "/sys/devices/example");
    b = a; assert(rdp_gpu_device_same(&a, &b));
    b.minor_id++; assert(!rdp_gpu_device_same(&a, &b));

    assert(!rdp_encoder_create(&ops, &config));
    config.width = config.height = 64;
    encoder = rdp_encoder_create(&ops, &config);
    assert(encoder && rdp_encoder_hardware_option(encoder) == 1);
    assert(rdp_encoder_encode(encoder, &frame, &output) == -1);
    frame.gpu = &surface;
    assert(rdp_encoder_encode(encoder, &frame, &output) == -1);
    frame.cpu = &fb;
    assert(rdp_encoder_encode(encoder, &frame, &output) == -1);
    frame.gpu = NULL;
    assert(rdp_encoder_encode(encoder, &frame, &output) == 1 && output.marker == 42);
    assert(creates == 2 && encodes == 1);
    rdp_encoder_destroy(encoder);
    rdp_encoder_destroy(NULL);
    assert(destroys == 1);
    puts("RDP GPU contract tests passed");
    return 0;
}
