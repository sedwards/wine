/*
 * Experimental Wine RDP stream policy.
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#ifndef __WINE_RDP_STREAM_PROFILE_H
#define __WINE_RDP_STREAM_PROFILE_H

#include <stdlib.h>
#include <string.h>

struct rdp_stream_options
{
    int gaming;
    const char *gfx, *bitrate, *inflight, *async, *content, *adaptive;
};

/* A set value, including an empty or invalid value, belongs to the existing
 * option parser. The profile only fills in missing values. */
static inline const char *rdp_stream_default(const char *name, int gaming, const char *fallback)
{
    const char *value = getenv(name);
    return value ? value : gaming ? fallback : NULL;
}

static inline int rdp_stream_is_gaming(const char *profile)
{
    return profile && !strcmp(profile, "gaming");
}

static inline void rdp_stream_options_init(struct rdp_stream_options *options)
{
    int gaming = rdp_stream_is_gaming(getenv("WINE_RDP_PROFILE"));

    options->gaming = gaming;
    options->gfx = rdp_stream_default("WINE_RDP_GFX", gaming, "hw");
    options->bitrate = rdp_stream_default("WINE_RDP_BITRATE", gaming, "20000000");
    options->inflight = rdp_stream_default("WINE_RDP_GFX_INFLIGHT", gaming, "2");
    options->async = rdp_stream_default("WINE_RDP_GFX_ASYNC", gaming, "1");
    options->content = rdp_stream_default("WINE_RDP_GFX_CONTENT", gaming, "video");
    options->adaptive = rdp_stream_default("WINE_RDP_GFX_ADAPTIVE", gaming, "1");
}

#endif
