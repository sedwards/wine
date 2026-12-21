/*
 * Experimental Wine RDP GPU support.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_RDP_ENCODER_VAAPI_H
#define __WINE_RDP_ENCODER_VAAPI_H

#include <stddef.h>
#include <stdint.h>

struct rdp_vaapi_encoder;

/* Independent, optional Linux prototype using system libavcodec/libva.
 * Not registered with the live RDPGFX encoder yet. All calls on one
 * thread; no display server or Wine/WinPR ABI dependencies. */
struct rdp_vaapi_config
{
    const char *render_node;
    unsigned int width, height, fps, bitrate;
    int import_dmabuf; /* explicit local import test, no fallback */
};

struct rdp_vaapi_packet
{
    const uint8_t *data; /* borrowed until the next receive/destroy */
    size_t size;
    int64_t pts;
    int keyframe;
};

/* Negative FFmpeg error codes; 0 on successful creation/submission.
 * A successful receive returns 1, 0 means more input needed, 2 EOF.
 * A send returning EAGAIN must be retried after draining output. */
int rdp_vaapi_create(const struct rdp_vaapi_config *config, struct rdp_vaapi_encoder **out);
int rdp_vaapi_submit_nv12(struct rdp_vaapi_encoder *encoder, const uint8_t *y, size_t y_stride,
                          const uint8_t *uv, size_t uv_stride, int64_t pts);
int rdp_vaapi_receive(struct rdp_vaapi_encoder *encoder, struct rdp_vaapi_packet *packet);
int rdp_vaapi_flush(struct rdp_vaapi_encoder *encoder);
void rdp_vaapi_destroy(struct rdp_vaapi_encoder *encoder);

/* Allocate, upload, export and re-import a trusted local NV12 image
 * on the selected VA display. Reports real modifiers, verifies visible
 * pixel contents after import. This is not an untrusted IPC importer. */
int rdp_vaapi_test_dmabuf(struct rdp_vaapi_encoder *encoder);
const char *rdp_vaapi_error(int error, char *buffer, size_t size);

#endif
