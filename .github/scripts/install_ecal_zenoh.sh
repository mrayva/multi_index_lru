#!/usr/bin/env bash
# Installs the pinned eCAL and zenoh releases that example/iceoryx2_cache_poc's
# eCAL and zenoh ports are tested with, from the projects' own Ubuntu 24.04
# x86-64 packages. Uses sudo.
#
# Usage: install_ecal_zenoh.sh DOWNLOAD_DIR
set -euo pipefail

ECAL_VERSION=6.1.1
ECAL_SHA256=fe68188ecf48db98ac28e1917261769b2372418de0e1d92a9c74c79596c30e34
ZENOH_VERSION=1.10.2
ZENOH_C_SHA256=2bd68536d61c652bf283c93dedfc51c3dd71262c6e2a5ccc070d57370b36399d
ZENOH_CPP_SHA256=82364dfabadee3c12cbabd2d61a59a2a30fed1f07d22c4888ba78ef4ec10f622

mkdir -p "$1"
cd "$1"

download() {  # URL SHA256
    local file=${1##*/}
    curl -fsSL --retry 3 -o "$file" "$1"
    echo "$2  $file" | sha256sum --check
}

download "https://github.com/eclipse-ecal/ecal/releases/download/v$ECAL_VERSION/ecal_$ECAL_VERSION-noble_amd64.deb" \
    "$ECAL_SHA256"
download "https://github.com/eclipse-zenoh/zenoh-c/releases/download/$ZENOH_VERSION/libzenohc-$ZENOH_VERSION-x86_64-unknown-linux-gnu-debian.zip" \
    "$ZENOH_C_SHA256"
download "https://github.com/eclipse-zenoh/zenoh-cpp/releases/download/$ZENOH_VERSION/zenohcpp-$ZENOH_VERSION-debian.zip" \
    "$ZENOH_CPP_SHA256"
unzip -q -o "libzenohc-$ZENOH_VERSION-x86_64-unknown-linux-gnu-debian.zip"
unzip -q -o "zenohcpp-$ZENOH_VERSION-debian.zip"

# eCAL's CMake config requires Protobuf, which its package does not depend on.
sudo apt-get install --no-install-recommends -y \
    "./ecal_$ECAL_VERSION-noble_amd64.deb" \
    "./libzenohc_${ZENOH_VERSION}_amd64.deb" \
    "./libzenohc-dev_${ZENOH_VERSION}_amd64.deb" \
    "./libzenohcpp-dev_${ZENOH_VERSION}_all.deb" \
    libprotobuf-dev protobuf-compiler
