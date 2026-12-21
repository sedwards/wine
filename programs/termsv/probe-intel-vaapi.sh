#!/bin/sh
# Intel Linux GPU diagnostics; read-only except for the explicitly supplied
# output directory. No root, display server, global driver overrides or Wine.
set -eu
if [ "$#" -ne 2 ]; then
    echo "Usage: $0 /dev/dri/renderD128 /path/to/new-test-directory" >&2
    exit 2
fi
node=$1
out=$2
if [ ! -c "$node" ] || [ ! -r "$node" ] || [ ! -w "$node" ]; then
    echo "Render node is missing or inaccessible: $node" >&2
    exit 1
fi
for tool in vainfo ffmpeg ffprobe; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
# A new directory avoids accidental overwrites and mixing previous results.
mkdir -m 700 -- "$out"
unset DISPLAY WAYLAND_DISPLAY
printf 'Render node: %s\nLIBVA_DRIVER_NAME: %s\n' "$node" "${LIBVA_DRIVER_NAME-unset}"
id
if command -v lspci >/dev/null; then lspci -nnk > "$out/lspci.txt"; fi
if command -v vulkaninfo >/dev/null; then
    vulkaninfo --summary > "$out/vulkan-summary.txt" 2>&1 || :
fi
vainfo --display drm --device "$node" > "$out/vainfo.txt" 2>&1 || {
    cat "$out/vainfo.txt" >&2
    exit 1
}
cat "$out/vainfo.txt"
if ! grep -E 'VAProfileH264.*VAEntrypointEncSlice(LP)?([[:space:]]|$)' "$out/vainfo.txt"; then
    echo "No H.264 encoding entry point advertised (decode alone is insufficient)." >&2
    exit 1
fi
# Independent encoder smoke test: explicit hardware codec, no fallback.
ffmpeg -nostdin -hide_banner -v warning -n -vaapi_device "$node" \
    -f lavfi -i 'testsrc2=size=1280x720:rate=60' -frames:v 300 \
    -vf 'format=nv12,hwupload' -c:v h264_vaapi -bf 0 -g 60 \
    -b:v 10M -f h264 "$out/intel-vaapi.h264"
ffprobe -v error -count_frames -select_streams v:0 \
    -show_entries stream=codec_name,width,height,nb_read_frames \
    -of default=noprint_wrappers=1 "$out/intel-vaapi.h264" > "$out/stream.txt"
cat "$out/stream.txt"
grep -qx 'codec_name=h264' "$out/stream.txt"
grep -qx 'width=1280' "$out/stream.txt"
grep -qx 'height=720' "$out/stream.txt"
grep -qx 'nb_read_frames=300' "$out/stream.txt"
ffmpeg -nostdin -v error -xerror -i "$out/intel-vaapi.h264" -f null -
echo "Intel VAAPI H.264 encode/decode smoke test passed: $out"
