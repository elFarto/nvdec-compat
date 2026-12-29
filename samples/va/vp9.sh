encode() {
    local name=$1 size=$2 frames=$3 gop=$4 format=$5
    shift 5
    local pix_fmt=yuv420p reference_pix_fmt=nv12 profile=()
    case $format in
        nv12) ;;
        p010) pix_fmt=yuv420p10le; reference_pix_fmt=p010le; profile=(-profile:v 2) ;;
        p012) pix_fmt=yuv420p12le; reference_pix_fmt=p012le; profile=(-profile:v 2) ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    ffmpeg -nostdin -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=30" \
        -frames:v "$frames" -an -c:v libvpx-vp9 -pix_fmt "$pix_fmt" "${profile[@]}" \
        -crf 32 -b:v 0 -g "$gop" -tile-columns 0 -frame-parallel 0 -auto-alt-ref 0 \
        "$@" -f ivf "$tmp/$name.ivf"
    verify_stream "$tmp/$name.ivf" "$size" "$frames" "$format" "$reference_pix_fmt"
}

encode small 284x160 12 12 nv12
encode padded 398x258 20 10 nv12
encode hd 1920x1080 12 12 nv12
encode keys 640x360 24 12 nv12 -force_key_frames 'expr:eq(n,0)+eq(n,5)+eq(n,12)'
encode error-resistant 640x360 24 12 nv12 -error-resilient 1

# Profile 2 is only advertised on hardware with high-bit-depth VP9 support.
if supports_profile VAProfileVP9Profile2 "${NV_TEST_HIGH_DEPTH:-}"; then
    verify_stream samples/compat/vp9-inter-10bit.ivf 640x360 24 p010 p010le
    verify_stream samples/compat/vp9-inter-12bit.ivf 640x360 24 p012 p012le
    encode small-10bit 284x160 12 12 p010
    encode small-12bit 284x160 12 12 p012
else
    echo "Skipping VP9 Profile 2 fixtures (hardware does not advertise VAProfileVP9Profile2)" >&2
fi

# Keep one encoder thread so libvpx preserves the requested tile rows.
encode tiles-4x1 1088x384 6 6 nv12 -threads 1 -tile-columns 2
if supports_profile VAProfileVP9Profile2 "${NV_TEST_HIGH_DEPTH:-}"; then
    encode tiles-4x4-10bit 1024x512 6 6 p010 -threads 1 -tile-columns 2 -tile-rows 2
    encode tiles-1x4-12bit 398x512 6 6 p012 -threads 1 -tile-rows 2
fi

# Match the implicit BT.601 color space of the Profile 0 intra-only header.
# A metadata change can make FFmpeg insert a software filter after DRM export.
# Mirror the hidden picture so ignoring the LAST refresh changes visible pixels.
for seed in visible-640x360 hidden-640x360 hidden-384x216; do
    geometry=${seed#*-}
    filters=()
    if [[ $seed == hidden-* ]]; then filters=(-vf hflip); fi
    ffmpeg -nostdin -v error -f lavfi -i "testsrc2=size=$geometry:rate=30" \
        "${filters[@]}" -frames:v 2 -c:v libvpx-vp9 -colorspace bt470bg \
        -error-resilient 1 -threads 1 -tile-columns 0 -auto-alt-ref 0 -f ivf "$tmp/$seed.ivf"
done
for geometry in 640x360 384x216; do
    input="$tmp/intra-only-reference-$geometry.ivf"
    python3 samples/va/vp9-reference.py "$tmp/visible-640x360.ivf" "$tmp/hidden-$geometry.ivf" "$input"
    if [[ $geometry == 640x360 || ${NV_TEST_VP9_RESIZE:-0} == 1 ]]; then
        verify_stream "$input" 640x360 2 nv12 nv12
    else
        echo "Skipping VP9 cross-context scaled LAST reference (NV_TEST_VP9_RESIZE=1 to reproduce)" >&2
    fi
done
