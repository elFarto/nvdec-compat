#!/usr/bin/env bash
# Compare native VP8 exports in display order with FFmpeg's libvpx decoder.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va va-mpeg2-egl
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# VP8 is not available on every NVDEC product (for example Pascal GP106).
probe=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
    ffmpeg -nostdin -v error -filter_threads 1 \
    -init_hw_device "drm=out:$node" -filter_hw_device out \
    -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
    -i samples/compat/vp8-ip.ivf -frames:v 1 -f null - 2>&1) || true
if grep -q "No support for codec vp8 profile" <<<"$probe"; then
    echo "Skipping VP8 fixtures (hardware does not advertise VAProfileVP8Version0_3)" >&2
    exit 0
fi

compare() {
    local input=$1 size=$2 frames=$3 output
    echo "$input"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${size}x${frames}" \
        LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames NV12 frames" <<<"$output"
}

verify_stream() {
    local input=$1 size=$2 frames=$3
    ffmpeg -nostdin -v error -xerror -c:v libvpx -i "$input" -map 0:v:0 \
        -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref.nv12"
    compare "$input" "$size" "$frames"
}

encode() {
    local name=$1 size=$2 frames=$3 gop=$4
    shift 4
    ffmpeg -nostdin -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=30" \
        -frames:v "$frames" -an -c:v libvpx -pix_fmt yuv420p -crf 25 -b:v 2M \
        -g "$gop" -auto-alt-ref 0 -lag-in-frames 0 "$@" -f ivf "$tmp/$name.ivf"
    verify_stream "$tmp/$name.ivf" "$size" "$frames"
}

verify_stream samples/compat/vp8-ip.ivf 640x360 12
encode small 284x160 12 12
encode padded 398x258 20 10
encode keys 640x360 36 12
encode hd 1920x1080 12 12
encode segmented 640x360 24 12 -error-resilient 1
for slices in 2 4 8; do
    encode "slices-$slices" 640x360 12 12 -slices "$slices"
done

# Two-pass alternate references produce hidden frames and reference copies.
altref="$tmp/altref"
mkdir -p "$altref"
set -- -f lavfi -i testsrc2=size=640x360:rate=30 -frames:v 24 -an \
    -c:v libvpx -pix_fmt yuv420p -crf 25 -b:v 1M -g 12 \
    -auto-alt-ref 1 -lag-in-frames 8 -passlogfile "$altref/log"
ffmpeg -nostdin -v error -y "$@" -pass 1 -f null -
ffmpeg -nostdin -v error -y "$@" -pass 2 -f ivf "$altref/vp8-altref.ivf"
verify_stream "$altref/vp8-altref.ivf" 640x360 24
