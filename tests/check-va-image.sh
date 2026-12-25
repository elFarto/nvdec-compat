#!/usr/bin/env bash
# Compare FFmpeg hwdownload (vaCreateImage/vaGetImage) with software decoding.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va >/dev/null
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 frames=$2 sw_format=$3 hw_format=$4 split=${5:-}
    local reference="$tmp/ref.$sw_format"
    local output="$tmp/hw.$sw_format"
    ffmpeg -nostdin -y -v error -xerror -i "$input" -map 0:v:0 \
        -frames:v "$frames" -pix_fmt "$sw_format" -fps_mode passthrough \
        -f rawvideo "$reference"
    local -a env=(
        LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" NV_LOG=error
    )
    if [[ $split == split ]]; then
        env+=(NVD_SPLIT_PLANES=1)
    fi
    env "${env[@]}" ffmpeg -nostdin -y -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -frames:v "$frames" \
        -vf "hwdownload,format=$hw_format" -fps_mode passthrough \
        -f rawvideo "$output"
    if ! cmp "$reference" "$output"; then
        echo "mismatch: $input ($sw_format)" >&2
        exit 1
    fi
    echo "Matched $frames $hw_format frames from $input${split:+ ($split)}"
}

fixture() {
    local name=$1 frames=$2 sw_format=$3 hw_format=$4 split=${5:-}
    local input="samples/compat/$name"
    if [[ ! -f $input ]]; then
        echo "Skipping missing fixture $input" >&2
        return
    fi
    compare "$input" "$frames" "$sw_format" "$hw_format" "$split"
}

fixture h264-ip.h264 12 nv12 nv12
fixture hevc-ip.hevc 12 nv12 nv12
fixture av1-inter-8bit.ivf 24 nv12 nv12
fixture av1-inter-8bit.ivf 24 nv12 nv12 split
fixture av1-key-10bit.ivf 1 p010le p010
fixture vp9-inter-10bit.ivf 24 p010le p010
fixture vp9-inter-12bit.ivf 24 p012le p012
