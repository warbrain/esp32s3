#!/usr/bin/env bash
set -euo pipefail

voice=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
build=$voice/build/linux
if ! command -v ninja >/dev/null; then
    pinned_ninja=${VOICE_WSL_ROOT:-$HOME/.local/share/voice-esp32/v6.1.1}/toolset/tools/ninja/1.12.1
    if [[ -x $pinned_ninja/ninja ]]; then
        export PATH="$pinned_ninja:$PATH"
    fi
fi
generator='Unix Makefiles'
if command -v ninja >/dev/null; then generator=Ninja; fi

cmake_args=(-S "$voice" -B "$build" -DCMAKE_BUILD_TYPE=Release)
if [[ ! -f $build/CMakeCache.txt ]]; then
    cmake_args+=(-G "$generator")
fi
cmake "${cmake_args[@]}" "$@" -DBUILD_TESTING=ON
cmake --build "$build" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-8}"
ctest --test-dir "$build" --output-on-failure
