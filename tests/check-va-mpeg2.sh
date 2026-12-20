#!/usr/bin/env bash
# Compare FFmpeg's exported surfaces in display order with the VDPAU fixtures.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va va-mpeg2-egl
check_stream() {
    local name=$1 output
    echo "$name ($2)"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="samples/compat/$name.vdpau.nv12" \
        LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "samples/compat/$name.ts" -vf hwmap=mode=read,format=drm_prime \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx 'Matched 36 NV12 frames' <<<"$output"
}

for name in mpeg2-ip mpeg2-ipb; do
    unset NV_TEST_PADDED
    check_stream "$name" normal
    NV_TEST_PADDED=1 check_stream "$name" padded
    NV_TEST_PADDED=mixed check_stream "$name" mixed
done
