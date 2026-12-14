#!/usr/bin/env bash
# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: MIT
#
# Configures and builds the TSNC SDK on Linux. Run scripts/linux/setup_deps.sh first.
#
# Usage: scripts/linux/build.sh [Release|Debug] [extra CMake arguments...]
#
# Binaries are written to _build/bin. Source scripts/linux/env.sh before running them.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_TYPE="${1:-Release}"
shift || true

# shellcheck source=env.sh
source "${REPO_ROOT}/scripts/linux/env.sh"

cmake -S "${REPO_ROOT}" -B "${REPO_ROOT}/_build" -G Ninja \
    -DCMAKE_BUILD_TYPE="${BUILD_TYPE}" \
    -DBUILD_EXAMPLES=OFF \
    "$@"

# TSNC_JOBS limits parallel compile jobs (default: all cores).
cmake --build "${REPO_ROOT}/_build" --parallel "${TSNC_JOBS:-$(nproc)}"

echo
echo "Built:"
ls -1 "${REPO_ROOT}/_build/bin" | grep -E '^tsnc_(encoder|decoder|dump)$' | sed "s|^|  ${REPO_ROOT}/_build/bin/|"
