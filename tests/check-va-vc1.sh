#!/usr/bin/env bash
# Compare VC-1 streams with FFmpeg software decode in display order.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
samples=${3:-$build/vc1-samples}
mkdir -p "$samples"
meson compile -C "$build" va va-mpeg2-egl
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cadence=
if [[ -n ${FFMPEG_INCLUDE:-} ]] || pkg-config --exists libavutil; then
    include=${FFMPEG_INCLUDE:-$(pkg-config --variable=includedir libavutil)}
    cadence=$tmp/cadence.so
    "${CC:-cc}" -I"$include" -shared -fPIC tests/va_vc1_cadence.c -ldl -o "$cadence"
else
    echo "Skipping field metadata checks (install libavutil headers or set FFMPEG_INCLUDE)" >&2
fi

check_stream() {
    local input="$samples/$1"
    if [[ ! -f "$input" ]]; then
        curl -fsSL --max-time 60 "${5:-https://fate-suite.ffmpeg.org/vc1}/$1" -o "$tmp/sample"
        printf '%s  %s\n' "$4" "$tmp/sample" | sha256sum --check --status
        mv "$tmp/sample" "$input"
    fi
    printf '%s  %s\n' "$4" "$input" | sha256sum --check --status
    compare "$input" "$2" "$3"
}

compare() {
    local input=$1 output probe=
    if [[ -n ${4:-} && -n $cadence ]]; then
        probe=$cadence
        : >"$tmp/sw.fields"
        : >"$tmp/va.fields"
    fi
    echo "$input"
    NV_TEST_CADENCE="$tmp/sw.fields" LD_PRELOAD="$probe" \
        ffmpeg -nostdin -v error -xerror -hwaccel none \
        -i "${5:-$input}" -map 0:v:0 -vf "${6:-format=nv12}" -fps_mode passthrough \
        -f rawvideo -y "$tmp/ref.nv12"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${2}x$3" \
        NV_TEST_CADENCE="$tmp/va.fields" LD_PRELOAD="$build/libva-mpeg2-egl.so${probe:+:$probe}" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    # FFmpeg logs its software scaling warning even on the VA path.
    if [[ -n ${5:-} ]]; then
        sed '/scaling is not supported, expect wrong picture/d; /Last message repeated/d' <<<"$output"
    else
        echo "$output"
    fi
    grep -qx "Matched $3 NV12 frames" <<<"$output"
    if [[ -n $probe ]]; then
        diff -u "$4" "$tmp/sw.fields"
        diff -u "$tmp/sw.fields" "$tmp/va.fields"
        echo "Matched $(tr -d '\n' <"$tmp/va.fields" | wc -c) display fields"
    fi
}
check_stream SA00040.vc1 176x144 15 898035e63cfe0ddb1cc2c8749d7dafdfcc1b12fe5dac7e5b65941e6c4e41c860
check_stream SA00050.vc1 320x240 30 29cf8bebc87be73a1b7a6169aff4c1c36d8891a20c200da7676560fefe3e461c
check_stream SA10091.vc1 720x480 30 c60a0da89873b40d7e436f1c29757c6cc71f3c51f2ac2ea8c6bd023762c94b6c
check_stream SA20021.vc1 704x480 60 99098ebb84a71b3a62d48988d79169843d73dbfd12c620961ab5f1973a9f1b05
python3 tests/gen-vc1-b.py "$samples/SA00050.vc1" "$tmp/b-bi.vc1"
compare "$tmp/b-bi.vc1" 320x240 72

check_stream SA10143.vc1 720x480 30 5d4a5dff66ca45f32331810fc7f845ab0600850a0ee97d05db32572bb588222e
check_stream ilaced_twomv.vc1 1920x1080 13 8052c6f2514d7b9e0e6322b4cde440a590cbf6c7e97487336eafa4145ba74d30
python3 tests/gen-vc1-interlace.py "$samples" "$tmp"
compare "$tmp/bff.vc1" 720x480 30
compare "$tmp/field-bi.vc1" 720x480 30 "$tmp/field-bi.expected"
compare "$tmp/frame-bi.vc1" 1920x1080 13 "$tmp/frame-bi.expected"

wmv9=https://samples.ffmpeg.org/V-codecs/WMV9/sb_wmv9_samples
check_stream sb-spl-q80.avi 640x480 192 657b76edb37f795c0720ebc11d6fdf1edfd5cde4ff45783fbee3f897816de040 "$wmv9"
check_stream sb-main-q80.avi 640x480 192 3e31d7e5e2fd134648aad6b6856139447875b998f325abfaed27511e0b83e633 "$wmv9"
check_stream SMM0015.rcv 720x576 25 67baabd762ed35f70cd70c492e83e8744d068a5a567d9b19cc509851bf9f1d44

# FFmpeg 8.1 parses the flags but omits the display transform. Decode the
# original source in software and apply ST 421 sections 6.2.15.1 and 6.2.16.1
# once, after prediction. This also works if FFmpeg later adds native support.
range_test() {
    local src="$samples/$1.vc1" mapped="$tmp/$1-y$4-uv$5.vc1" y=val uv=val
    python3 tests/gen-vc1-range.py "$src" "$mapped" "$4" "$5"
    if [[ $4 != - ]]; then y="floor(((val-128)*($4+9)+4)/8)+128"; fi
    if [[ $5 != - ]]; then uv="floor(((val-128)*($5+9)+4)/8)+128"; fi
    compare "$mapped" "$2" "$3" "" "$src" "lutyuv=y=$y:u=$uv:v=$uv,format=nv12"
}

for value in {0..7}; do
    if [[ ${NV_TEST_VC1_UV_ONLY:-0} == 1 ]]; then
        range_test SA00050 320x240 30 - "$value"
    fi
    range_test SA00050 320x240 30 "$value" -
    range_test SA00050 320x240 30 3 "$value"
done
range_test SA10143 720x480 30 3 6
range_test SA10143 720x480 30 0 4
range_test ilaced_twomv 1920x1080 13 3 6
range_test ilaced_twomv 1920x1080 13 7 2
