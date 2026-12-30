#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# Stage the esp-idf platform's two packages in place (#3256), so each is self-contained: a
# registry consumer gets the package folder alone, never the repository around it.
#
#   tools/stage_esp_packages.sh component    # cpp/platform/esp-idf/libtracer/ (ESP registry)
#   tools/stage_esp_packages.sh platformio   # cpp/platform/esp-idf/platformio/ (PlatformIO)
#
# component: core, the link modules, the platform blocks (without the seam contract suite), the
# linux platform's thread_id (the IDF `linux` target's) and this platform's own sources are copied
# INTO the component folder, where its CMakeLists.txt finds them beside it
# (`core/cmake/libtracer_sources.cmake` is how it detects the copy) and prefers them.
#
# platformio: the same sources, at the paths library.json's `export.include` names, under the
# package's own `cpp/`, plus the repository's LICENSE beside the manifest.
#
# The release workflow runs it before each upload, and the pio-esp32-can workflow before its
# pack, so what a consumer builds is what the release ships. It writes only inside the package
# folder and refuses a second run over a staged one.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
esp="$root/cpp/platform/esp-idf"
links=(common tcp udp http ws can noise)

# copy <src dir> <dest dir>: copy a source folder that exists, keeping its relative layout.
copy() {
    if [ -d "$1" ]; then
        mkdir -p "$(dirname "$2")"
        cp -r "$1" "$2"
    fi
}

stage_sources() {  # stage_sources <dest root> <cpp prefix, "" or "cpp/">
    local dest=$1 pre=$2
    mkdir -p "$dest/${pre}core"
    for part in include src cmake; do copy "$root/cpp/core/$part" "$dest/${pre}core/$part"; done
    for module in "${links[@]}"; do
        for part in include src; do
            copy "$root/cpp/links/$module/$part" "$dest/${pre}links/$module/$part"
        done
    done
    mkdir -p "$dest/${pre}platform"
    copy "$root/cpp/platform/blocks" "$dest/${pre}platform/blocks"
    rm -rf "$dest/${pre}platform/blocks/contract"
    copy "$root/cpp/platform/linux/include" "$dest/${pre}platform/linux/include"
    for part in include src twai/include twai/src; do
        copy "$esp/$part" "$dest/${pre}platform/esp-idf/$part"
    done
    # The CWT verifier policy module's headers (#1995): the component names their folder.
    copy "$root/cpp/policies/cwt/include" "$dest/${pre}policies/cwt/include"
}

case "${1:-}" in
    component)
        dest="$esp/libtracer"
        [ ! -e "$dest/core" ] || { echo "stage_esp_packages: $dest is already staged" >&2; exit 1; }
        stage_sources "$dest" ""
        # The selection the component includes, and the composition it selects.
        cp "$root/cpp/platform/platform.cmake" "$dest/platform/platform.cmake"
        cp "$esp/platform.cmake" "$dest/platform/esp-idf/platform.cmake"
        ;;
    platformio)
        dest="$esp/platformio"
        [ ! -e "$dest/cpp" ] || { echo "stage_esp_packages: $dest is already staged" >&2; exit 1; }
        stage_sources "$dest" "cpp/"
        cp "$root/LICENSE" "$dest/LICENSE"
        ;;
    *)
        echo "usage: $0 component|platformio" >&2
        exit 2
        ;;
esac
echo "staged $dest"
