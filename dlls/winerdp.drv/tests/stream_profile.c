/* Standalone regression test for RDP profile defaults and overrides. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include "stream_profile.h"

int main(void)
{
    static const char * const keys[] =
    {
        "WINE_RDP_PROFILE", "WINE_RDP_GFX", "WINE_RDP_BITRATE",
        "WINE_RDP_GFX_INFLIGHT", "WINE_RDP_GFX_ASYNC",
        "WINE_RDP_GFX_CONTENT", "WINE_RDP_GFX_ADAPTIVE"
    };
    struct rdp_stream_options o;
    unsigned int i;

    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) assert(!unsetenv(keys[i]));
    rdp_stream_options_init(&o);
    assert(!o.gaming && !o.gfx && !o.bitrate && !o.inflight && !o.async && !o.content && !o.adaptive);
    assert(!setenv("WINE_RDP_PROFILE", "desktop", 1));
    assert(!setenv("WINE_RDP_GFX", "avc444", 1));
    rdp_stream_options_init(&o);
    assert(!o.gaming && !strcmp(o.gfx, "avc444") && !o.bitrate);
    assert(!setenv("WINE_RDP_PROFILE", "unknown", 1));
    rdp_stream_options_init(&o);
    assert(!o.gaming && !strcmp(o.gfx, "avc444") && !o.async);
    assert(!unsetenv("WINE_RDP_GFX"));
    assert(!setenv("WINE_RDP_PROFILE", "gaming", 1));
    rdp_stream_options_init(&o);
    assert(o.gaming && !strcmp(o.gfx, "hw") && !strcmp(o.bitrate, "20000000"));
    assert(!strcmp(o.inflight, "2") && !strcmp(o.async, "1") && !strcmp(o.content, "video"));
    assert(!strcmp(o.adaptive, "1"));
    assert(!setenv("WINE_RDP_GFX", "", 1));
    assert(!setenv("WINE_RDP_BITRATE", "8000000", 1));
    assert(!setenv("WINE_RDP_GFX_INFLIGHT", "1", 1));
    assert(!setenv("WINE_RDP_GFX_ASYNC", "0", 1));
    assert(!setenv("WINE_RDP_GFX_CONTENT", "screen", 1));
    assert(!setenv("WINE_RDP_GFX_ADAPTIVE", "0", 1));
    rdp_stream_options_init(&o);
    assert(o.gaming && o.gfx && !*o.gfx && !strcmp(o.bitrate, "8000000"));
    assert(!strcmp(o.inflight, "1") && !strcmp(o.async, "0") && !strcmp(o.content, "screen"));
    assert(!strcmp(o.adaptive, "0"));
    assert(!setenv("WINE_RDP_GFX", "0", 1));
    rdp_stream_options_init(&o);
    assert(!strcmp(o.gfx, "0"));
    puts("RDP stream profile tests passed");
    return 0;
}
