#!/usr/bin/env bash
# Reproducible entry point for the tray-overlap review tool.
# Configures/builds the C++17 tool (two parallel jobs) and runs the full
# frozen-fixture review against this repository, writing the report, evidence
# manifest and archived device replays to review_output/.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="${ROOT}/build"

cmake -S "${ROOT}" -B "${BUILD}" -DCMAKE_BUILD_TYPE=Release
cmake --build "${BUILD}" -j2 --target review_tool

exec "${BUILD}/review_tool" \
    --workspace "${ROOT}" \
    --out-dir "${ROOT}/review_output" \
    "$@"
