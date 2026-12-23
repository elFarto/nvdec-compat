#!/usr/bin/env bash
# Compare native VP9 exports in display order with FFmpeg's libvpx decoder.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va va-mpeg2-egl
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 reference=$2 size=$3 frames=$4 format=$5 split=${6:-}
    local -a env=(
        LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build"
        NV_TEST_FORMAT="$format"
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$reference" NV_TEST_VIDEO="${size}x${frames}"
        LD_PRELOAD="$build/libva-mpeg2-egl.so"
    )
    if [[ $split == split ]]; then
        env+=(NVD_SPLIT_PLANES=1)
    fi
    echo "$input"
    local output
    output=$(env "${env[@]}" ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames ${format^^} frames" <<<"$output"
}

verify_stream() {
    local input=$1 size=$2 frames=$3 format=$4 pix_fmt=$5
    local reference="$tmp/ref.$format"
    ffmpeg -nostdin -v error -xerror -c:v libvpx-vp9 -i "$input" -map 0:v:0 \
        -pix_fmt "$pix_fmt" -fps_mode passthrough -f rawvideo -y "$reference"
    compare "$input" "$reference" "$size" "$frames" "$format"
}

encode() {
    local name=$1 size=$2 frames=$3 gop=$4 format=$5
    shift 5
    local pix_fmt=yuv420p reference_pix_fmt=nv12 profile=()
    case $format in
        nv12) ;;
        p010) pix_fmt=yuv420p10le; reference_pix_fmt=p010le; profile=(-profile:v 2) ;;
        p012) pix_fmt=yuv420p12le; reference_pix_fmt=p012le; profile=(-profile:v 2) ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    ffmpeg -nostdin -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=30" \
        -frames:v "$frames" -an -c:v libvpx-vp9 -pix_fmt "$pix_fmt" "${profile[@]}" \
        -crf 32 -b:v 0 -g "$gop" -tile-columns 0 -frame-parallel 0 -auto-alt-ref 0 \
        "$@" -f ivf "$tmp/$name.ivf"
    verify_stream "$tmp/$name.ivf" "$size" "$frames" "$format" "$reference_pix_fmt"
}

verify_stream samples/compat/vp9-key.ivf 640x360 1 nv12 nv12
verify_stream samples/compat/vp9-inter.ivf 640x360 24 nv12 nv12
verify_stream samples/compat/vp9-display-order.ivf 640x360 24 nv12 nv12
verify_stream samples/compat/vp9-segmentation.ivf 640x360 24 nv12 nv12
verify_stream samples/compat/vp9-tiles.ivf 640x360 24 nv12 nv12

encode small 284x160 12 12 nv12
encode padded 398x258 20 10 nv12
encode hd 1920x1080 12 12 nv12
encode keys 640x360 24 12 nv12 -force_key_frames 'expr:eq(n,0)+eq(n,5)+eq(n,12)'
encode error-resistant 640x360 24 12 nv12 -error-resilient 1

# Profile 2 is only advertised on hardware with high-bit-depth VP9 support.
high_depth=${NV_TEST_HIGH_DEPTH:-}
if [[ -z $high_depth ]] && command -v vainfo >/dev/null 2>&1; then
    if LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -q "VAProfileVP9Profile2"; then
        high_depth=1
    else
        high_depth=0
    fi
fi
if [[ $high_depth == 1 ]]; then
    verify_stream samples/compat/vp9-inter-10bit.ivf 640x360 24 p010 p010le
    verify_stream samples/compat/vp9-inter-12bit.ivf 640x360 24 p012 p012le
    encode small-10bit 284x160 12 12 p010
    encode small-12bit 284x160 12 12 p012
else
    echo "Skipping VP9 Profile 2 fixtures (hardware does not advertise VAProfileVP9Profile2)" >&2
fi

# Split-plane export keeps the same native planes in separate DMA-BUF objects.
ffmpeg -nostdin -v error -xerror -c:v libvpx-vp9 -i samples/compat/vp9-inter.ivf \
    -map 0:v:0 -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref-split.nv12"
compare samples/compat/vp9-inter.ivf "$tmp/ref-split.nv12" 640x360 24 nv12 split
