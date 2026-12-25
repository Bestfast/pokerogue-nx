#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
set -euo pipefail
cd "$(dirname "$0")/.."
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export DEVKITA64="$DEVKITPRO/devkitA64"
export PATH="$DEVKITPRO/portlibs/switch2/bin:$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
pkr_revision="${PKR_COMMIT:-}"
if [[ -z "$pkr_revision" ]]; then pkr_revision="$(git rev-parse --short HEAD)"; fi
pkr_build="${PKR_SWITCH2_BUILD_DIR:-build-switch2}"
cmake -S . -B "$pkr_build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/libounce/cmake/Switch2.cmake" \
  -DCMAKE_BUILD_TYPE=Release -DPKR_COMMIT="${pkr_revision}-switch2" -DPKR_DEBUG=OFF -DPKR_DEV=OFF -DPKR_OFFLINE_TEST=OFF
cmake --build "$pkr_build" -j2
