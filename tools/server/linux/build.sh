#!/usr/bin/env bash
# Build the Linux port: AilaWorker/Aila CLI plus the host-only AilaServer.
# Usage: tools/server/linux/build.sh [--aot]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
ONEAPI_PREFIX="${ONEAPI_PREFIX:-/opt/intel/oneapi}"
DEPS="$ROOT/build-server-deps"
PREFIX="$DEPS/prefix"
AOT=OFF
if [[ "${1:-}" == "--aot" ]]; then AOT=ON; fi

if [[ -f "$ONEAPI_PREFIX/setvars.sh" ]]; then
    # shellcheck disable=SC1090
    source "$ONEAPI_PREFIX/setvars.sh" --force >/dev/null 2>&1
fi

build_pinned_server_deps() {
    echo "== Building pinned Trantor 1.5.24 + Drogon 1.9.11 (one-time)"
    mkdir -p "$DEPS"
    cd "$DEPS"
    [[ -d trantor ]] || git clone -q --depth 1 --branch v1.5.24 https://github.com/an-tao/trantor.git
    [[ -d drogon ]] || git clone -q --depth 1 --branch v1.9.11 https://github.com/drogonframework/drogon.git
    (
        cd trantor
        git checkout -q .
        git apply ../../tools/server/trantor-pending-bytes.patch
        git apply ../../tools/server/trantor-channel-interest.patch
    )
    cmake -S trantor -B trantor-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_TESTING=OFF -DBUILD_C-ARES=OFF
    cmake --build trantor-build -j"$(nproc)"
    cmake --install trantor-build
    cmake -S drogon -B drogon-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_PREFIX_PATH="$PREFIX" \
        -DUSE_SUBMODULE=OFF -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_POSTGRESQL=OFF -DBUILD_MYSQL=OFF -DBUILD_SQLITE3=OFF \
        -DBUILD_REDIS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_CTL=OFF \
        -DBUILD_TESTING=OFF -DBUILD_DOC=OFF -DBUILD_BROTLI=OFF \
        -DBUILD_YAML_CONFIG=OFF -DUSE_COROUTINE=OFF -DBUILD_ORM=OFF
    cmake --build drogon-build -j"$(nproc)"
    cmake --install drogon-build
}

[[ -f "$PREFIX/lib/libdrogon.a" ]] || build_pinned_server_deps

echo "== Building Aila CLI, AilaWorker and tests"
cmake -S "$ROOT" -B "$ROOT/build-linux" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DAILA_SYCL_AOT_DG2="$AOT"
cmake --build "$ROOT/build-linux" -j"$(nproc)"

echo "== Building AilaServer"
cmake -S "$ROOT/tools/server/linux" -B "$ROOT/build-linux-server" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PREFIX"
cmake --build "$ROOT/build-linux-server" -j"$(nproc)"

echo "Done: $ROOT/build-linux/Aila, $ROOT/build-linux/AilaWorker, $ROOT/build-linux-server/AilaServer"
