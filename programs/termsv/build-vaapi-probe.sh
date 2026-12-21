#!/bin/sh
# Optional native Linux prototype; no changes to the Wine configure/build.
set -eu
if [ "$#" -ne 1 ]; then
    echo "Usage: $0 /path/to/rdp-vaapi-probe" >&2
    exit 2
fi
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
driver="$root/dlls/winerdp.drv"
# Require sufficiently new VA headers for DRM PRIME 2 and the system
# FFmpeg hardware frame API. Use the host's native pkg-config.
pkg-config --exists 'libva >= 1.1.0' libva-drm 'libavcodec >= 58' 'libavutil >= 56' || {
    echo "Install libva-dev libdrm-dev libavcodec-dev libavutil-dev and pkg-config" >&2
    exit 1
}
# pkg-config output intentionally word-splits into compiler arguments.
${CC:-cc} -std=c11 -D_GNU_SOURCE -DRDP_GPU_STANDALONE -Wall -Wextra -O2 \
    -I"$driver" $(pkg-config --cflags libva libva-drm libavcodec libavutil) \
    "$root/programs/termsv/probe-vaapi.c" "$driver/encoder_vaapi.c" \
    "$driver/gpu_dmabuf.c" "$driver/gpu_device.c" \
    -o "$1" $(pkg-config --libs libva libva-drm libavcodec libavutil)
