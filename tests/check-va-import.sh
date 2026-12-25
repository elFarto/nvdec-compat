#!/usr/bin/env bash
# Import client DMA-BUFs through vaCreateSurfaces and decode into them.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va va-import-client >/dev/null
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 frames=$2 sw_format=$3 hw_format=$4 mode=$5 extra=${6:-}
    local reference="$tmp/ref.$sw_format"
    local output="$tmp/hw.$sw_format"
    ffmpeg -nostdin -y -v error -xerror -i "$input" -map 0:v:0 \
        -frames:v "$frames" -pix_fmt "$sw_format" -fps_mode passthrough \
        -f rawvideo "$reference"
    local -a env=(
        LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" NV_LOG=error
        NV_TEST_IMPORT="$mode" NV_TEST_DRM="$node"
        LD_PRELOAD="$build/libva-import-client.so"
    )
    if [[ -n $extra ]]; then
        env+=($extra)
    fi
    env "${env[@]}" ffmpeg -nostdin -y -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -frames:v "$frames" \
        -vf "hwdownload,format=$hw_format" -fps_mode passthrough \
        -f rawvideo "$output"
    if ! cmp "$reference" "$output"; then
        echo "mismatch: $input ($mode $hw_format $extra)" >&2
        exit 1
    fi
    echo "Matched $frames $hw_format frames from $input ($mode${extra:+ $extra})"
}

fixture() {
    local name=$1 frames=$2 sw_format=$3 hw_format=$4 mode=$5 extra=${6:-}
    local input="samples/compat/$name"
    if [[ ! -f $input ]]; then
        echo "Skipping missing fixture $input" >&2
        return
    fi
    compare "$input" "$frames" "$sw_format" "$hw_format" "$mode" "$extra"
}

# Client GBM allocations use 16-GOB blocks; the copy path writes them.
fixture h264-ip.h264 12 nv12 nv12 gbm
fixture hevc-ip.hevc 12 nv12 nv12 gbm
fixture av1-inter-8bit.ivf 24 nv12 nv12 gbm
# Exported NVIDIA storage is two-GOB block-linear and supports direct decode.
fixture h264-ip.h264 12 nv12 nv12 export
fixture h264-ip.h264 12 nv12 nv12 export NVD_SPLIT_PLANES=1
fixture h264-ip.h264 12 nv12 nv12 export NV_TEST_SEPARATE=1
fixture vp9-inter-10bit.ivf 24 p010le p010 export
fixture vp9-inter-12bit.ivf 24 p012le p012 export
