#!/usr/bin/env bash
# Compare native HEVC exports in display order with FFmpeg's software decoder.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va va-mpeg2-egl
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 size=$2 frames=$3 format=$4 output
    local reference_pix_fmt nv_test_format
    case $format in
        nv12) reference_pix_fmt=nv12; nv_test_format=nv12 ;;
        p010) reference_pix_fmt=p010le; nv_test_format=p010 ;;
        p012) reference_pix_fmt=p012le; nv_test_format=p012 ;;
        p208) reference_pix_fmt=nv16; nv_test_format=p208 ;;
        p210) reference_pix_fmt=p210le; nv_test_format=p210 ;;
        p212) reference_pix_fmt=p212le; nv_test_format=p212 ;;
        444p) reference_pix_fmt=yuv444p; nv_test_format=444p ;;
        q416-10) reference_pix_fmt=yuv444p10msble; nv_test_format=q416-10 ;;
        q416-12) reference_pix_fmt=yuv444p12msble; nv_test_format=q416-12 ;;
        nv24) reference_pix_fmt=nv24; nv_test_format=nv24 ;;
        p410-10) reference_pix_fmt=p410le; nv_test_format=p410-10 ;;
        p412-12) reference_pix_fmt=p412le; nv_test_format=p412-12 ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    ffmpeg -nostdin -v error -xerror -i "$input" -map 0:v:0 \
        -pix_fmt "$reference_pix_fmt" -fps_mode passthrough -f rawvideo -y "$tmp/ref.$nv_test_format"
    echo "$input"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_FORMAT="$nv_test_format" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.$nv_test_format" NV_TEST_VIDEO="${size}x$frames" \
        LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames ${format^^} frames" <<<"$output"
}

encode() {
    local name=$1 size=$2 frames=$3 pix_fmt=$4 profile=$5 format=$6 params=$7
    ffmpeg -nostdin -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=24" \
        -frames:v "$frames" -an -c:v libx265 -profile:v "$profile" -pix_fmt "$pix_fmt" \
        -x265-params "pools=none:frame-threads=1:log-level=error:$params" \
        -f hevc "$tmp/$name.hevc"
    compare "$tmp/$name.hevc" "$size" "$frames" "$format"
}

compare samples/compat/hevc-ip.hevc 640x360 12 nv12

# Main profile with B pictures, multiple references and a keyframe boundary.
encode main 640x360 48 yuv420p main nv12 \
    'ref=4:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0:weightp=1'

# Non-macroblock dimensions and cropping.
encode odd 398x258 16 yuv420p main nv12 \
    'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0'

# A wider picture exercises the extended firmware picture setup stride field.
encode wide 1024x576 8 yuv420p main nv12 \
    'ref=2:bframes=2:b-adapt=0:keyint=8:min-keyint=8:scenecut=0'

# Default scaling lists enable the separate IQ matrix path.
encode scaling 640x360 4 yuv420p main nv12 \
    'ref=1:bframes=0:keyint=4:min-keyint=4:scenecut=0:scaling-list=default'

high_depth=${NV_TEST_HIGH_DEPTH:-}
if [[ -z $high_depth ]] && command -v vainfo >/dev/null 2>&1; then
    if LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -q "VAProfileHEVCMain10"; then
        high_depth=1
    else
        high_depth=0
    fi
fi
if [[ $high_depth == 1 ]]; then
    encode main10 640x360 24 yuv420p10le main10 p010 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    if LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -q "VAProfileHEVCMain12"; then
        encode main12 640x360 12 yuv420p12le main12 p012 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0'
    else
        echo "Skipping HEVC Main 12 fixtures (hardware does not advertise VAProfileHEVCMain12)" >&2
    fi
else
    echo "Skipping HEVC high-bit-depth fixtures (hardware does not advertise VAProfileHEVCMain10)" >&2
fi

high_422=${NV_TEST_HIGH_422:-}
if [[ -z $high_422 ]] && command -v vainfo >/dev/null 2>&1; then
    if LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -q "VAProfileHEVCMain422_10"; then
        high_422=1
    else
        high_422=0
    fi
fi
if [[ $high_422 == 1 ]]; then
    # The probe interposer maps P208/P210/P212 to the 4:2:2 fourcc names
    # FFmpeg 8.1 knows so the same native EGL pixel checks can run.
    encode main422_8 640x360 16 yuv422p main422-10 p208 \
        'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0'
    encode main422_10 640x360 24 yuv422p10le main422-10 p210 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    if LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -q "VAProfileHEVCMain422_12"; then
        encode main422_12 640x360 12 yuv422p12le main422-12 p212 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0'
    else
        echo "Skipping HEVC Main 4:2:2 12 fixtures (hardware does not advertise VAProfileHEVCMain422_12)" >&2
    fi
else
    echo "Skipping HEVC 4:2:2 fixtures (hardware does not advertise VAProfileHEVCMain422_10)" >&2
fi

high_444=${NV_TEST_MAIN444:-}
if [[ -z $high_444 ]] && command -v vainfo >/dev/null 2>&1; then
    if LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -q "VAProfileHEVCMain444"; then
        high_444=1
    else
        high_444=0
    fi
fi
if [[ $high_444 == 1 ]]; then
    encode main444_8 640x360 24 yuv444p main444-8 444p \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    encode main444_8_nv24 640x360 24 yuv444p main444-8 nv24 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    encode main444_10 640x360 24 yuv444p10le main444-10 q416-10 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    encode main444_10_p410 640x360 24 yuv444p10le main444-10 p410-10 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    encode main444_10_p410_odd 398x258 16 yuv444p10le main444-10 p410-10 \
        'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0'
    encode main444_10_q416_odd 398x258 16 yuv444p10le main444-10 q416-10 \
        'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0'
    if LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -q "VAProfileHEVCMain444_12"; then
        encode main444_12 640x360 12 yuv444p12le main444-12 q416-12 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0'
        encode main444_12_p412 640x360 12 yuv444p12le main444-12 p412-12 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0'
    else
        echo "Skipping HEVC Main 4:4:4 12 fixtures (hardware does not advertise VAProfileHEVCMain444_12)" >&2
    fi
else
    echo "Skipping HEVC 4:4:4 fixtures (hardware does not advertise VAProfileHEVCMain444)" >&2
fi

# Multi-slice pictures are optional because the encoder is hardware-specific.
if ffmpeg -hide_banner -encoders 2>/dev/null | grep hevc_nvenc >/dev/null &&
    ffmpeg -nostdin -v error -xerror -f lavfi -i testsrc2=size=640x360:rate=24 \
        -frames:v 8 -an -c:v hevc_nvenc -profile:v main -pix_fmt yuv420p \
        -slices 4 -forced-idr 1 -f hevc "$tmp/slices.hevc" 2>/dev/null; then
    compare "$tmp/slices.hevc" 640x360 8 nv12
else
    echo "Skipping HEVC multi-slice fixture (hevc_nvenc unavailable or failed)" >&2
fi
