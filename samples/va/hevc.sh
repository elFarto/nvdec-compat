encode() {
    local name=$1 size=$2 frames=$3 pix_fmt=$4 profile=$5 format=$6 params=$7
    ffmpeg -nostdin -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=24" \
        -frames:v "$frames" -an -c:v libx265 -profile:v "$profile" -pix_fmt "$pix_fmt" \
        -x265-params "pools=none:frame-threads=1:log-level=error:$params" \
        -f hevc "$tmp/$name.hevc"
    compare "$tmp/$name.hevc" "$size" "$frames" "$format"
    # Planar and semiplanar outputs use the same encoded input.
    if [[ -n ${8:-} ]]; then
        compare "$tmp/$name.hevc" "$size" "$frames" "$8"
    fi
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

if supports_profile VAProfileHEVCMain10 "${NV_TEST_HIGH_DEPTH:-}"; then
    encode main10 640x360 24 yuv420p10le main10 p010 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    if supports_profile VAProfileHEVCMain12; then
        encode main12 640x360 12 yuv420p12le main12 p012 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0'
    else
        echo "Skipping HEVC Main 12 fixtures (hardware does not advertise VAProfileHEVCMain12)" >&2
    fi
else
    echo "Skipping HEVC high-bit-depth fixtures (hardware does not advertise VAProfileHEVCMain10)" >&2
fi

if supports_profile VAProfileHEVCMain422_10 "${NV_TEST_HIGH_422:-}"; then
    # The probe interposer maps P208/P210/P212 to the 4:2:2 fourcc names
    # FFmpeg 8.1 knows so the same native EGL pixel checks can run.
    encode main422_8 640x360 16 yuv422p main422-10 p208 \
        'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0'
    encode main422_10 640x360 24 yuv422p10le main422-10 p210 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    if supports_profile VAProfileHEVCMain422_12; then
        encode main422_12 640x360 12 yuv422p12le main422-12 p212 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0'
    else
        echo "Skipping HEVC Main 4:2:2 12 fixtures (hardware does not advertise VAProfileHEVCMain422_12)" >&2
    fi
else
    echo "Skipping HEVC 4:2:2 fixtures (hardware does not advertise VAProfileHEVCMain422_10)" >&2
fi

if supports_profile VAProfileHEVCMain444 "${NV_TEST_MAIN444:-}"; then
    encode main444_8 640x360 24 yuv444p main444-8 444p \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0' nv24
    encode main444_10 640x360 24 yuv444p10le main444-10 q416-10 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0' p410-10
    encode main444_10_odd 398x258 16 yuv444p10le main444-10 p410-10 \
        'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0' q416-10
    if supports_profile VAProfileHEVCMain444_12; then
        encode main444_12 640x360 12 yuv444p12le main444-12 q416-12 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0' p412-12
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
