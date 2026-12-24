#!/usr/bin/env bash
# Builds the pinned dependencies of example/iceoryx2_cache_poc's NATS-backed
# iceoryx2 targets into PREFIX (used as CMAKE_PREFIX_PATH; see README.md there).
#
# Usage: build_poc_deps.sh PREFIX WORK_DIR
#
# CI caches PREFIX under a key derived from this file, so changing a pin (or
# anything else here) rebuilds it.
set -euo pipefail

ICEORYX2_COMMIT=7eb9f5d90673d2b174151ceb170c2bde394e48cc  # v0.11.0
NATS_ASIO_COMMIT=4a1a3998ceda8647d460abe1e54488e1e771090c
NATS_SERVER_VERSION=v2.15.4
NATS_SERVER_SHA256=f18e89a0646174fef4eae3ba9f6e8bec96f277657f089f1c2e6b51d3f37b9d85

mkdir -p "$1" "$2"
PREFIX=$(cd "$1" && pwd)
WORK=$(cd "$2" && pwd)
JOBS=${JOBS:-$(nproc)}

fetch() {  # URL COMMIT DIR
    git init -q "$3"
    git -C "$3" fetch -q --depth 1 "$1" "$2"
    git -C "$3" checkout -q FETCH_HEAD
}

install_cmake_project() {  # SOURCE_DIR BUILD_NAME [CMAKE_ARGS...]
    local source=$1 build=$WORK/build/$2
    shift 2
    cmake -S "$source" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_PREFIX_PATH="$PREFIX" "$@"
    cmake --build "$build" --parallel "$JOBS"
    cmake --install "$build"
}

echo "::group::nats-server"
archive=nats-server-$NATS_SERVER_VERSION-linux-amd64.tar.gz
curl -fsSL --retry 3 -o "$WORK/$archive" \
    "https://github.com/nats-io/nats-server/releases/download/$NATS_SERVER_VERSION/$archive"
echo "$NATS_SERVER_SHA256  $WORK/$archive" | sha256sum --check
mkdir -p "$PREFIX/bin"
tar -xzf "$WORK/$archive" -C "$PREFIX/bin" --strip-components=1 --wildcards '*/nats-server'
echo "::endgroup::"

echo "::group::iceoryx2"
fetch https://github.com/eclipse-iceoryx/iceoryx2.git "$ICEORYX2_COMMIT" "$WORK/iceoryx2"
(cd "$WORK/iceoryx2" && cargo build --release --locked --jobs "$JOBS" --package iceoryx2-ffi-c)
install_cmake_project "$WORK/iceoryx2/iceoryx2-cmake-modules" iox-modules
install_cmake_project "$WORK/iceoryx2/iceoryx2-c" iox-c \
    -DRUST_BUILD_ARTIFACT_PATH="$WORK/iceoryx2/target/release"
install_cmake_project "$WORK/iceoryx2/iceoryx2-bb/cxx" iox-bb
install_cmake_project "$WORK/iceoryx2/iceoryx2-cxx" iox-cxx
echo "::endgroup::"

echo "::group::nats_asio"
fetch https://github.com/mrayva/nats_asio.git "$NATS_ASIO_COMMIT" "$WORK/nats_asio"
# vcpkg itself at the baseline nats_asio pins, so ports and tool agree.
vcpkg_commit=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["default-registry"]["baseline"])' \
    "$WORK/nats_asio/vcpkg-configuration.json")
fetch https://github.com/microsoft/vcpkg.git "$vcpkg_commit" "$WORK/vcpkg"
"$WORK/vcpkg/bootstrap-vcpkg.sh" -disableMetrics
export VCPKG_ROOT=$WORK/vcpkg VCPKG_MAX_CONCURRENCY=$JOBS
install_cmake_project "$WORK/nats_asio" nats_asio \
    -DCMAKE_TOOLCHAIN_FILE="$WORK/vcpkg/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_OVERLAY_TRIPLETS="$WORK/nats_asio/triplets" \
    -DVCPKG_INSTALLED_DIR="$PREFIX/vcpkg_installed" \
    -DNATS_ASIO_BUILD_TESTS=OFF -DNATS_ASIO_BUILD_SAMPLES=OFF
echo "::endgroup::"
