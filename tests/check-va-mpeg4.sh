#!/usr/bin/env bash
# Compare native MPEG-4 Part 2 exports in display order with FFmpeg's Xvid IDCT.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
meson compile -C "$build" va va-mpeg2-egl
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 size=$2 frames output limit=3
    local -a decoder=(-threads 1 -hwaccel none -idct xvid)
    if [[ ${4:-} == cuvid ]]; then
        echo "Checking field prediction against CUVID (exact)"
        decoder=(-hwaccel cuda)
        limit=0
    fi
    echo "$input"
    ffmpeg -nostdin -v error -xerror "${decoder[@]}" -i "$input" -map 0:v:0 \
        -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref.nv12"
    # libxvid may delay pictures beyond the encoder frame limit.
    local bytes=$(stat -c %s "$tmp/ref.nv12")
    frames=$((bytes * 2 / (3 * ${size%x*} * ${size#*x})))
    [[ $frames -ge $3 ]]
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${size}x$frames" \
        NV_TEST_MAX_DELTA="$limit" LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames NV12 frames" <<<"$output"
}

compare samples/compat/mpeg4-ip.m4v 640x360 12
compare samples/compat/mpeg4-ipb.m4v 640x360 16
for tag in DIVX DX50; do
    ffmpeg -nostdin -v error -i samples/compat/mpeg4-ipb.m4v -c:v copy -vtag "$tag" "$tmp/$tag.avi"
    compare "$tmp/$tag.avi" 640x360 16
done
ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=352x288:rate=25 \
    -frames:v 36 -c:v libxvid -bf 2 -g 12 -q:v 3 -vtag XVID "$tmp/xvid.avi"
# Confirm that the encoder produced a packet containing two VOPs.
python3 - "$tmp/xvid.avi" <<'PYTHON'
import pathlib, sys
avi = pathlib.Path(sys.argv[1]).read_bytes()
for packet in avi.split(b'00dc')[1:]:
    size = int.from_bytes(packet[:4], 'little')
    if size <= len(packet) - 4 and packet[4:4+size].count(b'\x00\x00\x01\xb6') == 2:
        break
else:
    sys.exit("Missing packed Xvid B picture")
PYTHON
compare "$tmp/xvid.avi" 352x288 32

ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=1920x1080:rate=30 \
    -frames:v 12 -c:v mpeg4 -threads 1 -profile:v 15 -bf 2 -q:v 3 -ps 0 "$tmp/hd.m4v"
compare "$tmp/hd.m4v" 1920x1080 12

encode() {
    local name=$1
    shift
    ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=640x360:rate=30 \
        -frames:v 16 -c:v mpeg4 -threads 1 -profile:v 15 -bf 2 -g 12 -q:v 3 -ps 0 "$@" "$tmp/$name.m4v"
    compare "$tmp/$name.m4v" 640x360 16
}
encode quant -mpeg_quant 1
encode qpel -flags +qpel
encode packets -ps 1400
encode custom -mpeg_quant 1 -intra_matrix "$(seq -s, 8 71)" -inter_matrix "$(seq -s, 12 75)"
encode combined -flags +qpel+mv4 -mpeg_quant 1 -ps 1400
encode alternate -flags +ildct+ilme -alternate_scan 1 -bf 0
# Weave consecutive source frames so the fields differ in time.
encode tff-ip -vf tinterlace=interleave_top -flags +ildct+ilme -field_order tt -bf 0
encode bff-ip -vf tinterlace=interleave_bottom -flags +ildct+ilme -field_order bb -bf 0
encode tff-ipb -vf tinterlace=interleave_top -flags +ildct -field_order tt
encode bff-ipb -vf tinterlace=interleave_bottom -flags +ildct -field_order bb

# MPEG-4 data partitions with and without resynchronization packets.
for ps in 0 240; do
    ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=352x288:rate=25 \
        -frames:v 12 -c:v mpeg4 -threads 1 -profile:v 0 -q:v 4 -g 12 \
        -data_partitioning 1 -ps "$ps" -f m4v "$tmp/part-$ps.m4v"
    compare "$tmp/part-$ps.m4v" 352x288 12
done
python3 tests/gen-mpeg4-rvlc.py "$tmp/rvlc.m4v"
compare "$tmp/rvlc.m4v" 352x288 12
# A nonzero packet size makes FFmpeg insert baseline H.263 GOB headers.
for ps in 0 1200; do
    ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=352x288:rate=25 \
        -frames:v 12 -c:v h263 -q:v 4 -g 12 -ps "$ps" "$tmp/short-$ps.avi"
    compare "$tmp/short-$ps.avi" 352x288 12
done

# Field-predicted B pictures differ between FFmpeg software and CUVID.
# Keep both checks reproducible without widening the software tolerance.
if [[ -n ${NV_TEST_MPEG4_FIELD_B:-} ]]; then
    for order in top bottom; do
        field_order=bb
        if [[ $order == top ]]; then field_order=tt; fi
        ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=640x360:rate=30 \
            -vf "tinterlace=interleave_$order" -frames:v 16 -c:v mpeg4 -threads 1 \
            -profile:v 15 -bf 2 -g 12 -q:v 3 -flags +ildct+ilme -field_order "$field_order" "$tmp/$order.m4v"
        compare "$tmp/$order.m4v" 640x360 16 "$NV_TEST_MPEG4_FIELD_B"
    done
fi
