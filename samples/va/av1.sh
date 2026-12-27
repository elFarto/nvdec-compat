encode() {
    local name=$1 size=$2 frames=$3 crf=$4 format=$5
    shift 5
    local pix_fmt reference_pix_fmt=()
    case $format in
        nv12) pix_fmt=yuv420p ;;
        p010) pix_fmt=yuv420p10le ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    ffmpeg -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=30" \
        -frames:v "$frames" -an -c:v libaom-av1 -cpu-used 8 -crf "$crf" -g "$frames" \
        -pix_fmt "$pix_fmt" "$@" -f ivf "$tmp/$name.ivf"
    compare "$tmp/$name.ivf" "$size" "$frames" "$format"
}

# Additional frame sizes, quantizer categories, tiles and split export.
encode small 284x160 12 32 nv12
encode padded 398x258 12 32 nv12
encode category0 640x360 6 5 nv12
encode category1 640x360 6 20 nv12
encode tiles 640x360 8 32 nv12 -aom-params tile-columns=1:tile-rows=1
encode hd 1024x576 6 32 nv12

# AV1 Main 10-bit is part of VAProfileAV1Profile0 on capable hardware.
if supports_profile VAProfileAV1Profile0 "${NV_TEST_HIGH_DEPTH:-}"; then
    encode small-10bit 284x160 10 32 p010
    encode hd-10bit 1024x576 6 32 p010
    if ffmpeg -hide_banner -encoders 2>/dev/null | grep libsvtav1 >/dev/null; then
        ffmpeg -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=640x360:rate=30" \
            -frames:v 12 -an -threads 4 -g 12 -pix_fmt yuv420p10le -c:v libsvtav1 -preset 8 -crf 40 \
            -svtav1-params superres-mode=1:superres-denom=13:superres-kf-denom=13:enable-restoration=1 \
            -f ivf "$tmp/superres-10bit.ivf"
        compare "$tmp/superres-10bit.ivf" 640x360 12 p010
    else
        echo "Skipping AV1 10-bit super-resolution fixture (libsvtav1 unavailable)" >&2
    fi
else
    echo "Skipping AV1 10-bit extra fixture (hardware does not advertise VAProfileAV1Profile0)" >&2
fi
