#!/usr/bin/env bash
# Hardware test: stall a real GPFIFO channel until the NVDEC wait times out,
# then verify STOP_CHANNEL cleans it up without wedging a fresh channel.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
meson compile -C "$build" rm-timeout
exec "$build/rm-timeout"
