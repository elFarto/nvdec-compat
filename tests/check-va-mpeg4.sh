#!/usr/bin/env bash
# Compare native MPEG-4 Part 2 exports in display order with FFmpeg's Xvid IDCT.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va va-mpeg2-egl
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 size=$2 frames output
    echo "$input"
    ffmpeg -nostdin -v error -xerror -hwaccel none -idct xvid -i "$input" -map 0:v:0 \
        -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref.nv12"
    # libxvid may delay pictures beyond the encoder frame limit.
    local bytes=$(stat -c %s "$tmp/ref.nv12")
    frames=$((bytes * 2 / (3 * ${size%x*} * ${size#*x})))
    [[ $frames -ge $3 ]]
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${size}x$frames" \
        NV_TEST_MAX_DELTA=3 LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames NV12 frames" <<<"$output"
}

compare samples/compat/mpeg4-ip.m4v 640x360 12
compare samples/compat/mpeg4-ipb.m4v 640x360 16
for tag in DIVX DX50; do
    ffmpeg -nostdin -v error -i samples/compat/mpeg4-ipb.m4v -c:v copy -vtag "$tag" "$tmp/$tag.avi"
    compare "$tmp/$tag.avi" 640x360 16
done
ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=352x288:rate=25 \
    -frames:v 36 -c:v libxvid -bf 2 -g 12 -q:v 3 -vtag XVID "$tmp/xvid.avi"
compare "$tmp/xvid.avi" 352x288 32

ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=1920x1080:rate=30 \
    -frames:v 12 -c:v mpeg4 -threads 1 -profile:v 15 -bf 2 -q:v 3 -ps 0 "$tmp/hd.m4v"
compare "$tmp/hd.m4v" 1920x1080 12
