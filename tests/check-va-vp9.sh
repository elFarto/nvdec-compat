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
        -reinit_filter 0 -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -noautoscale -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    if [[ -n ${NV_TEST_VP9_PENDING:-} ]]; then
        grep -q 'retiring foreign writer' <<<"$output" || { echo "$output" >&2; exit 1; }
        output=$(grep -E 'retiring foreign writer|EGL renderer|^Matched' <<<"$output")
    fi
    echo "$output"
    grep -qx "Matched $frames ${format^^} frames" <<<"$output"
}

verify_stream() {
    local input=$1 size=$2 frames=$3 format=$4 pix_fmt=$5
    local reference="$tmp/ref.$format"
    ffmpeg -nostdin -v error -xerror -c:v libvpx-vp9 -i "$input" -map 0:v:0 \
        -noautoscale -pix_fmt "$pix_fmt" -fps_mode passthrough -f rawvideo -y "$reference"
    compare "$input" "$reference" "$size" "$frames" "$format"
    case ${input##*/} in
        intra-only-reference-384x216.ivf|larger-last.ivf)
            if [[ -z ${NV_TEST_VP9_SINGLE_CONTEXT:-} ]]; then
                compare "$input" "$reference" "$size" "$frames" "$format" split
            fi ;;
        tiles-4x4-10bit.ivf|tiles-1x4-12bit.ivf)
            compare "$input" "$reference" "$size" "$frames" "$format" split ;;
    esac
}

verify_stream samples/compat/vp9-key.ivf 640x360 1 nv12 nv12
verify_stream samples/compat/vp9-inter.ivf 640x360 24 nv12 nv12
verify_stream samples/compat/vp9-display-order.ivf 640x360 24 nv12 nv12
verify_stream samples/compat/vp9-segmentation.ivf 640x360 24 nv12 nv12
verify_stream samples/compat/vp9-tiles.ivf 640x360 24 nv12 nv12

source samples/va/common.sh
source samples/va/vp9.sh

# Keep the driver context fixed while exercising different reference allocations.
NV_TEST_VP9_SINGLE_CONTEXT=1 verify_stream "$tmp/intra-only-reference-384x216.ivf" 640x360 2 nv12 nv12
# Swap the mirrored and normal sources to exercise a larger LAST as well.
python3 samples/va/vp9-reference.py "$tmp/hidden-384x216.ivf" "$tmp/visible-640x360.ivf" "$tmp/larger-last.ivf"
verify_stream "$tmp/larger-last.ivf" 384x216 2 nv12 nv12
NV_TEST_VP9_SINGLE_CONTEXT=1 verify_stream "$tmp/larger-last.ivf" 384x216 2 nv12 nv12

# Defer context destruction so the hidden LAST writer is still pending.
NV_LOG=debug NV_TEST_VP9_PENDING=1 verify_stream "$tmp/intra-only-reference-384x216.ivf" 640x360 2 nv12 nv12

# A hidden inter picture updates context 0 even when no slot is refreshed.
ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=128x72:rate=30 -frames:v 6 \
    -c:v libvpx-vp9 -colorspace bt470bg -threads 1 -frame-parallel 0 -auto-alt-ref 0 \
    -lag-in-frames 0 -g 60 -f ivf "$tmp/history.ivf"
for refresh in 0 1; do
    input="$tmp/history-$refresh.ivf"
    python3 samples/va/vp9-reference.py --history "$tmp/history.ivf" "$refresh" "$input"
    verify_stream "$input" 128x72 2 nv12 nv12
done

# Split-plane export keeps the same native planes in separate DMA-BUF objects.
ffmpeg -nostdin -v error -xerror -c:v libvpx-vp9 -i samples/compat/vp9-inter.ivf \
    -map 0:v:0 -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref-split.nv12"
compare samples/compat/vp9-inter.ivf "$tmp/ref-split.nv12" 640x360 24 nv12 split
