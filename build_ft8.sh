#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
if [[ ${MSYSTEM:-} == UCRT64 ]]; then
    build_root=${LIBFT8_BUILD_ROOT:-"$root/build/windows"}
    source_dir=$(cygpath -am "$root")
    build_root=$(cygpath -am "$build_root")
    generator=(-G Ninja)
elif [[ $(uname -s) == Linux ]]; then
    build_root=${LIBFT8_BUILD_ROOT:-"$root/build"}
    source_dir=$root
    generator=()
else
    printf '%s\n' 'Run this script on Linux or in an MSYS2 UCRT64 shell.' >&2
    exit 1
fi
cmake -S "$source_dir" -B "$build_root/core" "${generator[@]}" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build_root/core" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"
ctest --test-dir "$build_root/core" --output-on-failure --no-tests=error
cmake --install "$build_root/core" --prefix "$build_root/install"
