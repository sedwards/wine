/*
 * Experimental Wine RDP GPU support.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <va/va_drmcommon.h>

#include "gpu_dmabuf.h"

/* Keep native driver-produced tiling/compression modifiers intact.
 * They cannot be interpreted with the current linear-only GPU layout
 * validator. Never call this with externally supplied descriptors. */
VAStatus rdp_vaapi_dmabuf_roundtrip(VADisplay display, VASurfaceID source,
                                  unsigned int width, unsigned int height, int verbose, VASurfaceID *imported)
{
    VADRMPRIMESurfaceDescriptor desc;
    VASurfaceAttrib attrs[2] = {0};
    VAStatus status;
    unsigned int i, j;

    *imported = VA_INVALID_SURFACE;
    memset(&desc, 0, sizeof(desc));
    for (i = 0; i < 4; ++i) desc.objects[i].fd = -1;
    if ((status = vaSyncSurface(display, source)) != VA_STATUS_SUCCESS) return status;
    status = vaExportSurfaceHandle(display, source, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &desc);
    if (status != VA_STATUS_SUCCESS) return status;

    status = VA_STATUS_ERROR_INVALID_PARAMETER;
    if (desc.fourcc != VA_FOURCC_NV12 || desc.width < width || desc.height < height ||
        !desc.num_objects || desc.num_objects > 4 || !desc.num_layers || desc.num_layers > 4)
        goto done;
    if (verbose) printf("VA DMA-BUF export: %ux%u, %u object(s), %u layer(s)\n",
           desc.width, desc.height, desc.num_objects, desc.num_layers);
    for (i = 0; i < desc.num_objects; ++i)
    {
        if (desc.objects[i].fd < 0 || !desc.objects[i].size ||
            fcntl(desc.objects[i].fd, F_SETFD, FD_CLOEXEC) == -1) goto done;
        if (verbose) printf("  object %u: size %u modifier 0x%016" PRIx64 "\n",
               i, desc.objects[i].size, (uint64_t)desc.objects[i].drm_format_modifier);
    }
    for (i = 0; i < desc.num_layers; ++i)
    {
        if (!desc.layers[i].num_planes || desc.layers[i].num_planes > 4) goto done;
        for (j = 0; j < desc.layers[i].num_planes; ++j)
        {
            unsigned int object = desc.layers[i].object_index[j];

            if (object >= desc.num_objects || !desc.layers[i].pitch[j] ||
                desc.layers[i].offset[j] >= desc.objects[object].size) goto done;
            if (verbose) printf("  layer %u plane %u: format %#x object %u offset %u pitch %u\n",
                   i, j, desc.layers[i].drm_format, object, desc.layers[i].offset[j], desc.layers[i].pitch[j]);
        }
    }
    attrs[0].type = VASurfaceAttribMemoryType;
    attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[0].value.type = VAGenericValueTypeInteger;
    attrs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attrs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[1].value.type = VAGenericValueTypePointer;
    attrs[1].value.value.p = &desc;
    status = vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, desc.width, desc.height,
                              imported, 1, attrs, 2);
    if (status == VA_STATUS_SUCCESS)
    {
        status = vaSyncSurface(display, *imported);
        if (status != VA_STATUS_SUCCESS)
        {
            vaDestroySurfaces(display, imported, 1);
            *imported = VA_INVALID_SURFACE;
        }
    }
    else *imported = VA_INVALID_SURFACE;
done:
    /* VA import retains its own backing references. Exported FDs belong
     * to this caller, even when import fails. */
    for (i = 0; i < desc.num_objects && i < 4; ++i)
        if (desc.objects[i].fd >= 0) close(desc.objects[i].fd);
    return status;
}
