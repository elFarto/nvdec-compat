#!/usr/bin/env bash
# Hardware test: copy a two-GOB block-linear source into local pitch-linear
# memory through the DMA copy engine (C1B5 on Pascal, CAB5 as a local proxy).
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
meson compile -C "$build" rm-copy-local
exec "$build/rm-copy-local"
