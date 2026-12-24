#!/usr/bin/env bash
# Compare native AV1 exports in display order with dav1d.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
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

verify_fixture() {
    local name=$1 size=$2 frames=$3 format=$4
    local input="samples/compat/$name.ivf"
    if [[ ! -f $input ]]; then
        echo "Skipping AV1 $name fixture (missing $input)" >&2
        return
    fi
    compare "$input" "$size" "$frames" "$format"
}

encode() {
    local name=$1 size=$2 frames=$3 crf=$4 format=$5
    shift 5
    local pix_fmt reference_pix_fmt=()
    case $format in
        nv12) pix_fmt=yuv420p ;;
        p010) pix_fmt=yuv420p10le ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    ffmpeg -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=30" \
        -frames:v "$frames" -an -c:v libaom-av1 -cpu-used 8 -crf "$crf" -g "$frames" \
        -pix_fmt "$pix_fmt" "$@" -f ivf "$tmp/$name.ivf"
    compare "$tmp/$name.ivf" "$size" "$frames" "$format"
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

# Additional frame sizes, quantizer categories, tiles and split export.
encode small 284x160 12 32 nv12
encode padded 398x258 12 32 nv12
encode category0 640x360 6 5 nv12
encode category1 640x360 6 20 nv12
encode tiles 640x360 8 32 nv12 -aom-params tile-columns=1:tile-rows=1
encode hd 1024x576 6 32 nv12

if [[ -f samples/compat/av1-inter-8bit.ivf ]]; then
    compare samples/compat/av1-inter-8bit.ivf 640x360 24 nv12 split
fi

# AV1 Main 10-bit is part of VAProfileAV1Profile0 on capable hardware.
high_depth=${NV_TEST_HIGH_DEPTH:-}
if [[ -z $high_depth ]] && command -v vainfo >/dev/null 2>&1; then
    if LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -q "VAProfileAV1Profile0"; then
        high_depth=1
    else
        high_depth=0
    fi
fi
if [[ $high_depth == 1 ]]; then
    encode small-10bit 284x160 10 32 p010
    encode hd-10bit 1024x576 6 32 p010
    if ffmpeg -hide_banner -encoders 2>/dev/null | grep libsvtav1 >/dev/null; then
        ffmpeg -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=640x360:rate=30" \
            -frames:v 12 -an -threads 4 -g 12 -pix_fmt yuv420p10le -c:v libsvtav1 -preset 8 -crf 40 \
            -svtav1-params superres-mode=1:superres-denom=13:superres-kf-denom=13:enable-restoration=1 \
            -f ivf "$tmp/superres-10bit.ivf"
        compare "$tmp/superres-10bit.ivf" 640x360 12 p010
    else
        echo "Skipping AV1 10-bit super-resolution fixture (libsvtav1 unavailable)" >&2
    fi
else
    echo "Skipping AV1 10-bit extra fixture (hardware does not advertise VAProfileAV1Profile0)" >&2
fi
