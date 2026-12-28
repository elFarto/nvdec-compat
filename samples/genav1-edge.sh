#!/bin/sh
# Generate small AV1 edge-case fixtures with independent dav1d references.
set -eu

samples=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
dir=${AV1_EDGE_DIR:-"$samples/compat"}
ffmpeg=${FFMPEG:-ffmpeg}
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
mkdir -p "$dir"

reference() {
    name=$1
    format=$2
    "$ffmpeg" -v error -nostdin -y -c:v libdav1d -filmgrain 1 -i "$dir/$name.ivf" \
        -map 0:v:0 -fps_mode passthrough -pix_fmt "$format" -f rawvideo "$dir/$name.raw"
}

verify_headers() {
    name=$1
    shift
    log="$work/$name.trace"
    if ! "$ffmpeg" -nostdin -hide_banner -v trace -i "$dir/$name.ivf" \
        -map 0:v:0 -c copy -bsf:v trace_headers -f null - >"$log" 2>&1; then
        cat "$log" >&2
        echo "$name: failed to trace AV1 headers" >&2
        exit 1
    fi
    for pattern in "$@"; do
        if ! grep -Eq "$pattern" "$log"; then
            echo "$name: expected AV1 header feature matching: $pattern" >&2
            exit 1
        fi
    done
}

aom() {
    name=$1
    size=$2
    frames=$3
    pixel_format=$4
    reference_format=$5
    shift 5
    "$ffmpeg" -v error -nostdin -y -f lavfi -i "testsrc2=size=$size:rate=30" \
        -frames:v "$frames" -an -pix_fmt "$pixel_format" -c:v libaom-av1 "$@" \
        -f ivf "$dir/$name.ivf"
    reference "$name" "$reference_format"
}

# 128x128 superblocks in 8- and 10-bit inter streams.
aom av1-128sb-8bit 640x360 12 yuv420p nv12 \
    -threads 4 -g 12 -cpu-used 4 -crf 32 \
    -aom-params 'sb-size=128:enable-restoration=1:enable-cdef=1'
verify_headers av1-128sb-8bit \
    'use_128x128_superblock[[:space:]]+1 = 1'

aom av1-128sb-10bit 320x180 8 yuv420p10le p010le \
    -threads 4 -g 8 -cpu-used 4 -crf 32 \
    -aom-params 'sb-size=128:enable-restoration=1:enable-cdef=1'
verify_headers av1-128sb-10bit \
    'use_128x128_superblock[[:space:]]+1 = 1'

# Explicit non-uniform 3/7 and 2/5 superblock tile sizes, split into two
# tile groups covering tile indices 0-1 and 2-3.
aom av1-tiles-nonuniform-8bit 640x448 8 yuv420p nv12 \
    -threads 4 -g 8 -cpu-used 4 -crf 32 \
    -aom-params 'tile-width=3,7:tile-height=2,5:num-tile-groups=2'
verify_headers av1-tiles-nonuniform-8bit \
    'uniform_tile_spacing_flag[[:space:]]+0 = 0' \
    'width_in_sbs_minus_1\[0\][[:space:]]+010 = 2' \
    'width_in_sbs_minus_1\[1\][[:space:]]+111 = 6' \
    'height_in_sbs_minus_1\[0\][[:space:]]+010 = 1' \
    'height_in_sbs_minus_1\[1\][[:space:]]+111 = 4' \
    'tg_start[[:space:]]+10 = 2'

# 10-bit loop restoration with AQ enabled.
aom av1-restoration-10bit 640x360 16 yuv420p10le p010le \
    -threads 4 -g 16 -cpu-used 4 -aq-mode 1 -crf 35 \
    -aom-params 'enable-restoration=1'
verify_headers av1-restoration-10bit \
    'lr_type\[[0-2]\][[:space:]]+(01|10|11) = [1-3]'

# Quantization matrices, delta-Q, chroma delta-Q and delta-LF.
aom av1-qm-deltaq-8bit 640x360 12 yuv420p nv12 \
    -threads 4 -g 12 -cpu-used 4 -crf 35 \
    -aom-params 'enable-qm=1:qm-min=0:qm-max=15:deltaq-mode=1:enable-chroma-deltaq=1:delta-lf-mode=1'
verify_headers av1-qm-deltaq-8bit \
    'using_qmatrix[[:space:]]+1 = 1' \
    'delta_q_present[[:space:]]+1 = 1' \
    'delta_lf_present[[:space:]]+1 = 1'

# Fully lossless frames.
aom av1-lossless-8bit 320x180 4 yuv420p nv12 \
    -threads 4 -g 4 -cpu-used 4 \
    -aom-params 'lossless=1'
verify_headers av1-lossless-8bit \
    'base_q_idx[[:space:]]+00000000 = 0'

# No adaptive CDF updates.
aom av1-cdf-disabled-8bit 320x180 12 yuv420p nv12 \
    -threads 4 -g 12 -cpu-used 4 -crf 32 \
    -aom-params 'cdf-update-mode=0'
verify_headers av1-cdf-disabled-8bit \
    'disable_cdf_update[[:space:]]+1 = 1'

# SVT-AV1 switch frames at the configured interval.
"$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 24 -an -pix_fmt yuv420p -c:v libsvtav1 -preset 8 -crf 32 -g 24 \
    -svtav1-params 'sframe-dist=4:sframe-mode=2:forced-max-frame-width=640:forced-max-frame-height=360' \
    -f ivf "$dir/av1-sframes-8bit.ivf"
reference av1-sframes-8bit nv12
verify_headers av1-sframes-8bit \
    'max_frame_width_minus_1[[:space:]]+[01]+ = 639' \
    'max_frame_height_minus_1[[:space:]]+[01]+ = 359' \
    'frame_type[[:space:]]+11 = 3'

# Disable order hints and restrict the reference set across a long inter GOP.
aom av1-reduced-refs-8bit 384x216 32 yuv420p nv12 \
    -threads 2 -g 32 -cpu-used 6 -crf 32 \
    -aom-params 'enable-order-hint=0:max-reference-frames=3'
verify_headers av1-reduced-refs-8bit \
    'enable_order_hint[[:space:]]+0 = 0' \
    'frame_type[[:space:]]+01 = 1'

# Four independently signalled tile groups in a single row.
aom av1-four-columns-10bit 1024x320 8 yuv420p10le p010le \
    -threads 4 -g 8 -cpu-used 6 -crf 32 \
    -aom-params 'tile-columns=2:tile-rows=0:num-tile-groups=4'
verify_headers av1-four-columns-10bit \
    'tg_start[[:space:]]+11 = 3' \
    'tg_end[[:space:]]+00 = 0'
