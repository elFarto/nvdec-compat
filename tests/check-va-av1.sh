#!/usr/bin/env bash
# Compare native AV1 exports in display order with dav1d.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
samples=${3:-"$build/av1-samples"}
meson compile -C "$build" va va-mpeg2-egl
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 size=$2 frames=$3 format=$4 split=${5:-}
    local reference_pix_fmt nv_test_format
    case $format in
        nv12) reference_pix_fmt=nv12; nv_test_format=nv12 ;;
        p010) reference_pix_fmt=p010le; nv_test_format=p010 ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    local reference="$tmp/ref.$nv_test_format"
    ffmpeg -nostdin -y -v error -xerror -c:v libdav1d -filmgrain 1 -i "$input" -map 0:v:0 \
        -pix_fmt "$reference_pix_fmt" -fps_mode passthrough -f rawvideo "$reference"
    echo "$input"
    local -a env=(
        LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build"
        NV_TEST_FORMAT="$nv_test_format"
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$reference" NV_TEST_VIDEO="${size}x$frames"
        LD_PRELOAD="$build/libva-mpeg2-egl.so"
    )
    if [[ $split == split ]]; then
        env+=(NVD_SPLIT_PLANES=1)
    fi
    local output
    output=$(env "${env[@]}" ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames ${format^^} frames" <<<"$output"
}

compare_resize() {
    local input=$1 size=$2 frames=$3 format=$4
    local reference_pix_fmt
    case $format in
        nv12) reference_pix_fmt=nv12 ;;
        p010) reference_pix_fmt=p010le ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    local reference="$tmp/ref-resize.$reference_pix_fmt"
    local output_file="$tmp/hw-resize.$reference_pix_fmt"
    ffmpeg -nostdin -y -v error -xerror -c:v libdav1d -filmgrain 1 -i "$input" -map 0:v:0 \
        -noautoscale -pix_fmt "$reference_pix_fmt" -fps_mode passthrough -f rawvideo "$reference"
    echo "$input"
    local -a env=(
        LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build"
        NV_TEST_FORMAT="$format" NV_TEST_DRM="$node" NV_TEST_VIDEO="${size}x$frames"
    )
    local output
    output=$(env "${env[@]}" ffmpeg -nostdin -v error -xerror -filter_threads 1 -reinit_filter 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf "hwdownload,format=$reference_pix_fmt" \
        -fps_mode passthrough -pix_fmt "$reference_pix_fmt" -noautoscale \
        -f rawvideo -y "$output_file" 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    cmp -s "$reference" "$output_file" || {
        echo "AV1 resize output differs from dav1d: $input" >&2
        exit 1
    }
    echo "Matched $frames ${format^^} resized frames"
}

verify_fixture() {
    local name=$1 size=$2 frames=$3 format=$4
    local input="samples/compat/$name.ivf"
    if [[ ! -f $input ]]; then
        echo "Skipping AV1 $name fixture (missing $input)" >&2
        return
    fi
    compare "$input" "$size" "$frames" "$format"
}

verify_fixture av1-key 640x360 1 nv12
verify_fixture av1-key-10bit 640x360 1 p010
verify_fixture av1-key-10bit-q3 640x360 1 p010
verify_fixture av1-inter-8bit 640x360 24 nv12
verify_fixture av1-inter-10bit 640x360 24 p010
verify_fixture av1-segmentation 640x360 24 nv12
verify_fixture av1-segmentation-temporal 640x360 20 nv12
verify_fixture av1-restoration 640x360 24 nv12
verify_fixture av1-superres 640x360 24 nv12
verify_fixture av1-grain 640x360 24 nv12
verify_fixture av1-grain-10bit 640x360 24 p010

verify_fixture av1-128sb-8bit 640x360 12 nv12
verify_fixture av1-128sb-10bit 320x180 8 p010
verify_fixture av1-tiles-nonuniform-8bit 640x448 8 nv12
verify_fixture av1-restoration-10bit 640x360 16 p010
verify_fixture av1-qm-deltaq-8bit 640x360 12 nv12
verify_fixture av1-lossless-8bit 320x180 4 nv12
verify_fixture av1-cdf-disabled-8bit 320x180 12 nv12
verify_fixture av1-sframes-8bit 640x360 24 nv12
verify_fixture av1-reduced-refs-8bit 384x216 32 nv12
verify_fixture av1-four-columns-10bit 1024x320 8 p010

source samples/va/common.sh
source samples/va/av1.sh

if [[ -f samples/compat/av1-inter-8bit.ivf ]]; then
    compare samples/compat/av1-inter-8bit.ivf 640x360 24 nv12 split
fi
