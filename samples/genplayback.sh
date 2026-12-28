#!/usr/bin/env bash
# Collect the same streams used by the EGL checks without requiring a decoder.
set -euo pipefail
build=$(realpath "${1:?usage: genplayback.sh BUILD_DIR}")
cache=$(realpath "${VA_SAMPLE_CACHE:-$build}")
cd "$(dirname "$0")/.."
stage=$(mktemp -d "$build/.playback.XXXXXX")
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/videos" "$cache"/{h264,vc1}-samples

source samples/va/common.sh
# The playback inventory includes profiles unsupported by the generating host.
supports_profile() { return 0; }
NV_TEST_VP9_RESIZE=1
NV_TEST_VC1_UV_ONLY=1
NV_TEST_MPEG4_FIELD_B=software

# The hardware scripts compare each stream as it is produced. Here we publish
# only compressed inputs, leaving raw frames, pass logs and cadence files behind.
compare() {
    local input=$1 name=${1##*/} family=$codec
    [[ $input != samples/compat/* ]] || return 0
    case $name in
        vp8-altref.ivf) name=altref.ivf ;;
        short-*.avi) family=h263 ;;
        *.rcv|sb-*.avi) family=wmv3 ;;
        *.26l|*.264|*.jvt) name=${name%.*}.h264 ;;
        *.jvt-bff.h264|*.264-bff.h264|*.mp4-bff.h264) name=${name%.*-bff.h264}-bff.h264 ;;
    esac
    cp "$input" "$stage/videos/$family-va-$name"
}
compare10() { compare "$@"; }
compare422() { compare "$@"; }
verify_stream() { compare "$@"; }

# Start with VC-1 so the pinned SA00050 stream can also feed gencompat.
for codec in vc1 h264 hevc vp8 vp9 av1 mpeg4; do
    echo "Generating $codec samples"
    tmp="$stage/$codec"
    samples="$cache/$codec-samples"
    mkdir -p "$tmp"
    ( source "samples/va/$codec.sh" )
    if [[ $codec == vc1 ]]; then
        VC1_FATE_SAMPLE="$samples/SA00050.vc1" sh samples/gencompat.sh --av1-variants
        sh samples/genav1-edge.sh
    fi
done
codec=mpeg2
mkdir "$stage/mpeg2"
python3 samples/va/mpeg2.py "$stage/mpeg2"
for clip in "$stage/mpeg2/"*.m2v; do compare "$clip"; done
sh samples/gencodec-test.sh "$build/codec-test"
mkdir -p "$build/va-samples"
mv "$stage/videos/"* "$build/va-samples/"
