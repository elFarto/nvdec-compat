#!/usr/bin/env bash
# Run every VA-API hardware check sequentially and keep per-check logs.
#
# Prerequisites match the individual scripts: generated compat-samples,
# MPEG-2 VDPAU references for check-va-mpeg2.sh, and FFmpeg with the codec
# encoders/decoders used by each check.
set -uo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
gpu=${NVD_GPU:-0}
logs="$build/va-check-logs"
mkdir -p "$logs"

declare -a summary=()
passed=0
failed=0

run() {
    local name=$1
    shift
    local log="$logs/$name.log"
    local rc=0
    printf '\n==> %s\n' "$name"
    "$@" 2>&1 | tee "$log" || rc=$?
    if (( rc == 0 )); then
        summary+=("PASS $name")
        ((passed++))
    else
        summary+=("FAIL $name (exit $rc)")
        ((failed++))
        printf '%s\n' "--- $name failed (exit $rc), log: $log ---" >&2
    fi
}

run mpeg2 bash tests/check-va-mpeg2.sh "$build" "$node"
run mpeg2-tools bash tests/check-va-mpeg2-tools.sh "$build" "$node"
run mpeg2-recovery python3 tests/check-va-mpeg2-recovery.py \
    "$build" "$node" "$gpu" "$build/mpeg2-recovery"
run mpeg4 bash tests/check-va-mpeg4.sh "$build" "$node"
run mpeg4-tools bash tests/check-va-mpeg4-tools.sh "$build" "$node"
run h264 bash tests/check-va-h264.sh "$build" "$node"
run hevc bash tests/check-va-hevc.sh "$build" "$node"
run vc1 bash tests/check-va-vc1.sh "$build" "$node"
run vc1-refs bash tests/check-va-vc1-refs.sh "$build" "$node"
# check-va-vp8.sh also runs check-va-vp8-recovery.py.
run vp8 bash tests/check-va-vp8.sh "$build" "$node"
run vp9 bash tests/check-va-vp9.sh "$build" "$node"
run av1 bash tests/check-va-av1.sh "$build" "$node"
run image bash tests/check-va-image.sh "$build" "$node"
run import bash tests/check-va-import.sh "$build" "$node"

printf '\nVA check summary: %d passed, %d failed\n' "$passed" "$failed"
printf '  %s\n' "${summary[@]}"
(( failed == 0 ))
