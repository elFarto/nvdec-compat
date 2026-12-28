#!/usr/bin/env bash
# Decode the generated bitstreams through VDPAU and compare both VA export planes.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va va-mpeg2-egl
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
python3 samples/va/mpeg2.py "$tmp"
for input in "$tmp/"*.m2v; do
    echo "${input##*/}"
    ffmpeg -nostdin -v error -xerror -y -hwaccel vdpau -hwaccel_output_format vdpau \
        -i "$input" -vf hwdownload,format=nv12 -fps_mode passthrough -f rawvideo "$tmp/ref.nv12"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO=640x360x12 \
        LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -vf format=vaapi,hwmap=mode=read,format=drm_prime \
        -fps_mode passthrough -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx 'Matched 12 NV12 frames' <<<"$output"
done
