sync:
    uv sync

import? ".mktpack-local/bench.just"

build:
    cmake -S . -B build/cli -DMKTPACK_BUILD_PYTHON=OFF -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    cmake --build build/cli -j4

test: build
    uv run pytest -q
    ctest --test-dir build/cli --output-on-failure

test-win:
    #!/usr/bin/env bash
    set -euo pipefail
    wine=$(command -v wine) || { printf '%s\n' '运行 test-win 需要 Wine' >&2; exit 1; }
    dir=build/test-win
    export WINEPREFIX="$PWD/$dir/wine"
    export WINEDEBUG="${WINEDEBUG:--all}"
    export CPM_SOURCE_CACHE="${CPM_SOURCE_CACHE:-$HOME/.cache/CPM}"
    cmake -S . -B "$dir" \
        -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/windows-mingw.cmake" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CROSSCOMPILING_EMULATOR="$wine" \
        -DCMAKE_EXE_LINKER_FLAGS=-static \
        -DMKTPACK_BUILD_PYTHON=OFF -DMKTPACK_BUILD_PORT=OFF -DMKTPACK_BUILD_TESTS=ON
    cmake --build "$dir" -j4
    ctest --test-dir "$dir" --output-on-failure --no-tests=error

wheel: manylinux-whl win-whl

manylinux-whl:
    #!/usr/bin/env bash
    set -euo pipefail
    out="$PWD/dist"
    rm -f "$out"/*manylinux*.whl "$out"/*.tar.gz
    uv build --sdist
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    tar -xzf "$out"/mktpack-*.tar.gz -C "$tmp"
    cd "$tmp"/mktpack-*
    CPM_SOURCE_CACHE="${CPM_SOURCE_CACHE:-$HOME/.cache/CPM}" uvx cibuildwheel --platform linux --output-dir "$out" .

win-whl:
    #!/usr/bin/env bash
    set -euo pipefail
    win_py="${MKTPACK_WINDOWS_PYTHON:-$HOME/.cache/mktpack-win-python312/tools}"
    if [ ! -f "$win_py/libs/python3.lib" ]; then
        cache="$(dirname "$win_py")"
        mkdir -p "$cache"
        curl -fsSL "https://www.nuget.org/api/v2/package/python/3.12.10" -o "$cache/python312.nupkg"
        python3 -m zipfile -e "$cache/python312.nupkg" "$cache"
    fi
    rm -rf build/win_amd64 dist/*win_amd64.whl
    _PYTHON_HOST_PLATFORM="win-amd64" \
    MKTPACK_WINDOWS_PYTHON="$win_py" \
    CPM_SOURCE_CACHE="${CPM_SOURCE_CACHE:-$HOME/.cache/CPM}" \
    uv build --python 3.12 --wheel --out-dir dist \
        -C "cmake.args=-DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/windows-mingw.cmake" \
        -C "build-dir=build/win_amd64"
    uvx abi3audit --strict --report dist/*win_amd64.whl
