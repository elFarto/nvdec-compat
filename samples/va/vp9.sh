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
