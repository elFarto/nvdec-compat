#!/bin/sh
# Build a self-contained browser codec test page from the existing samples.
set -eu

root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:-"$root/build/codec-test"}
sibling=${VA_API_NVIDIA_SAMPLES:-"$root/../va-api-nvidia/samples"}
compat="$root/samples/compat"
ffmpeg=${FFMPEG:-ffmpeg}
videos="$out/videos"

mkdir -p "$videos"
cp -f "$root/samples/codec-test.html" "$out/index.html"

copy_sibling() {
    name=$1
    src=$2
    if [ ! -f "$sibling/$src" ]; then
        echo "missing sibling sample: $sibling/$src" >&2
        echo "set VA_API_NVIDIA_SAMPLES to the samples directory" >&2
        exit 1
    fi
    cp -f "$sibling/$src" "$videos/$name"
}

require_compat() {
    name=$1
    if [ ! -f "$compat/$name" ]; then
        echo "missing compat sample: $compat/$name (run samples/gencompat.sh first)" >&2
        exit 1
    fi
}

copy_sibling mpeg2-main.mp4 smptebars_mpeg2.mp4
copy_sibling mpeg4-simple.mp4 smptebars_mpeg4.mp4
copy_sibling h264-constrained-baseline.mp4 smptebars_h264_constrained_baseline.mp4
copy_sibling h264-main.mp4 smptebars_h264_main.mp4
copy_sibling h264-high.mp4 smptebars_h264_high.mp4
copy_sibling hevc-8-main.mp4 smptebars_hevc_8bit.mp4
copy_sibling hevc-10-main10.mp4 smptebars_hevc_10bit.mp4
copy_sibling hevc-12-main12.mp4 smptebars_hevc_12bit.mp4
copy_sibling hevc-422-10.mp4 smptebars_hevc_422_10bit.mp4
copy_sibling hevc-422-12.mp4 smptebars_hevc_422_12bit.mp4
copy_sibling vp9-8.mp4 smptebars_vp9.mp4
copy_sibling vp9-10.mp4 smptebars_vp9_10bit.mp4
copy_sibling av1-8-main.mp4 smptebars_av1.mp4

require_compat vp8-ip.ivf
require_compat vp9-inter-12bit.ivf
require_compat av1-inter-10bit.ivf
require_compat vc1-ip.vc1

# Remux the short compat fixtures into containers a browser can open.
"$ffmpeg" -nostdin -v error -xerror -f ivf -i "$compat/vp8-ip.ivf" -c:v copy "$videos/vp8-8.webm"
"$ffmpeg" -nostdin -v error -xerror -f ivf -i "$compat/vp9-inter-12bit.ivf" -c:v copy "$videos/vp9-12.webm"
"$ffmpeg" -nostdin -v error -xerror -f ivf -i "$compat/av1-inter-10bit.ivf" -c:v copy -movflags +faststart "$videos/av1-10-main10.mp4"
"$ffmpeg" -nostdin -v error -xerror -f vc1 -i "$compat/vc1-ip.vc1" -c:v copy -movflags +faststart "$videos/vc1-advanced.mp4"

# Generate the remaining profiles that have no ready sample.
gen() {
    "$ffmpeg" -nostdin -v error -xerror -f lavfi -i "testsrc2=size=640x360:rate=30" -t 4 -an "$@"
}

gen -c:v libx264 -preset veryfast -profile:v high10 -pix_fmt yuv420p10le -movflags +faststart "$videos/h264-high10.mp4"
gen -c:v libx264 -preset veryfast -profile:v high422 -pix_fmt yuv422p -movflags +faststart "$videos/h264-high422.mp4"
gen -c:v mpeg4 -profile:v 15 -pix_fmt yuv420p -q:v 4 "$videos/mpeg4-asp.mp4"
"$ffmpeg" -nostdin -v error -xerror -f lavfi -i "testsrc2=size=640x360:rate=30" -t 4 -an \
    -c:v h263 -s 176x144 -r 15 "$videos/h263-baseline.3gp"

# Verify every option in the page has a matching file.
for name in $(sed -n 's/.*<option value="\([^"]*\)".*/\1/p' "$out/index.html"); do
    if [ ! -f "$videos/$name" ]; then
        echo "missing generated video: $videos/$name" >&2
        exit 1
    fi
done

printf 'Codec test page: %s/index.html\n' "$out"
printf 'Serve it with: python3 -m http.server -d %s 8000\n' "$out"
