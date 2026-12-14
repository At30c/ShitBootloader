#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ShitBootloader: single source of the dependencies (versions, URLs and SHA-256) and their local
# install in out/tools. Origins and hashes match the ones checked in the HyOS990 catalog
# (scripts/dependencies.sh of the HyOS990 project, same author).
#
# Usage: scripts/dependencies.sh check|install
#        source scripts/dependencies.sh   (sets SBL_* and the tools PATH)
set -Eeuo pipefail

SBL_ROOT=$(cd -- "${BASH_SOURCE[0]%/*}/.." && pwd)
SBL_OUT_DIR=${SBL_OUT_DIR:-"$SBL_ROOT/out"}
SBL_TOOLS_DIR=${SBL_TOOLS_DIR:-"$SBL_OUT_DIR/tools"}

# Android NDK r25c (Google): builds the static ARM64 /init (bionic, API 30).
SBL_NDK_VERSION=r25c
SBL_NDK_URL=https://dl.google.com/android/repository/android-ndk-r25c-linux.zip
SBL_NDK_SHA256=769ee342ea75f80619d985c2da990c48b3d8eaf45f48783a2d48870d04b46108
# SBL_NDK_DIR lets an already installed NDK r25c be reused (for example HyOS990's).
SBL_NDK_DIR=${SBL_NDK_DIR:-"$SBL_TOOLS_DIR/android-ndk-$SBL_NDK_VERSION"}

# AOSP mkbootimg binary shipped in ExtremeKRNL (fork At30c/SSM_990v2BYEXTREME, commit 50782bcd,
# toolchain/ folder), the same one that makes the boot.img files S-Boot accepts.
SBL_EXTREMEKRNL_COMMIT=50782bcd1df54149c72e2e75c48f0573885d7108
SBL_MKBOOTIMG_URL="https://raw.githubusercontent.com/At30c/SSM_990v2BYEXTREME/$SBL_EXTREMEKRNL_COMMIT/toolchain/mkbootimg"
SBL_MKBOOTIMG_SHA256=a6f6384b0f98eae1b2f8d7856fbfdc7f2c7c49905c228ccc7e23bc6098a3046c

# avbroot (chenxiaolong/avbroot, GPL-3.0-only): AVB footer of the boot.img, without Python.
SBL_AVBROOT_VERSION=3.37.1
SBL_AVBROOT_URL="https://github.com/chenxiaolong/avbroot/releases/download/v$SBL_AVBROOT_VERSION/avbroot-$SBL_AVBROOT_VERSION-x86_64-unknown-linux-gnu.zip"
SBL_AVBROOT_SHA256=ca8e1e02bc33f5569d5228f312ce1351d0244fecd2d2163cb5a3c1a283a6e4a3

# stb_truetype.h (Sean Barrett, nothings/stb, public domain or MIT): renders the screen text.
# Pinned on 14/12/2026 when the 0.3.0 source was rebuilt (the commit of the original was not
# recorded): v1.28.
SBL_STB_COMMIT=21866938dc8288aec83f31bb02e655a0d3847cd7
SBL_STB_URL="https://raw.githubusercontent.com/nothings/stb/$SBL_STB_COMMIT/stb_truetype.h"
SBL_STB_SHA256=428cfe93520f2aed5e413a220b0db5bba5b17e2ebe5a64e4a8efa9eeeb67ec5f
SBL_STB_DIR="$SBL_TOOLS_DIR/stb"

# Roboto 2.138 (Christian Robertson, Google; googlefonts/roboto, Apache-2.0): the screen font.
# Roboto-Regular.ttf of roboto-unhinted.zip (same file as in the 0.3.0 boot.img) and the LICENSE.
SBL_ROBOTO_VERSION=2.138
SBL_ROBOTO_URL="https://github.com/googlefonts/roboto/releases/download/v$SBL_ROBOTO_VERSION/roboto-unhinted.zip"
SBL_ROBOTO_SHA256=70f64c718510a601fbcf752aafe644314dacaeb85474dc689c89787c4a72a728
SBL_ROBOTO_TTF_SHA256=f3edb8058e523f5612bfd99d0745e661568ad85e1b6217bc62f786fabae624c6
SBL_ROBOTO_LICENSE_URL="https://raw.githubusercontent.com/googlefonts/roboto/v$SBL_ROBOTO_VERSION/LICENSE"
SBL_ROBOTO_LICENSE_SHA256=c71d239df91726fc519c6eb72d318ec65820627232b2f796219e87dcf35d0ab4
SBL_ROBOTO_DIR="$SBL_TOOLS_DIR/roboto-$SBL_ROBOTO_VERSION"

# System tools (apt packages).
SBL_SYSTEM_TOOLS=(curl unzip zip cpio gzip lz4 openssl sha256sum od dd cmp find sort)
# curl unzip zip cpio gzip lz4 openssl (coreutils: sha256sum od dd sort; diffutils: cmp; findutils: find)

export PATH="$SBL_TOOLS_DIR/bin:$PATH"

sbl_cc() { printf '%s\n' "$SBL_NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"; }

sbl_check() {
    local missing=0 t
    for t in "${SBL_SYSTEM_TOOLS[@]}"; do
        command -v "$t" >/dev/null || { printf '  [MISSING] %s (install with apt)\n' "$t" >&2; missing=$((missing + 1)); }
    done
    [[ -x $(sbl_cc) ]] || { printf '  [MISSING] NDK %s in %s\n' "$SBL_NDK_VERSION" "$SBL_NDK_DIR" >&2; missing=$((missing + 1)); }
    command -v mkbootimg >/dev/null || { printf '  [MISSING] mkbootimg\n' >&2; missing=$((missing + 1)); }
    command -v avbroot >/dev/null || { printf '  [MISSING] avbroot\n' >&2; missing=$((missing + 1)); }
    [[ -f $SBL_STB_DIR/stb_truetype.h ]] || { printf '  [MISSING] stb_truetype.h in %s\n' "$SBL_STB_DIR" >&2; missing=$((missing + 1)); }
    [[ -f $SBL_ROBOTO_DIR/Roboto-Regular.ttf && -f $SBL_ROBOTO_DIR/LICENSE ]] ||
        { printf '  [MISSING] Roboto %s in %s\n' "$SBL_ROBOTO_VERSION" "$SBL_ROBOTO_DIR" >&2; missing=$((missing + 1)); }
    (( missing == 0 )) || { printf '%d dependencies missing: scripts/dependencies.sh install\n' "$missing" >&2; return 1; }
}

sbl_download() { # URL SHA256 DESTINATION
    local tmp
    mkdir -p "$SBL_TOOLS_DIR"
    tmp=$(mktemp "$SBL_TOOLS_DIR/.download.XXXXXX")
    curl -fL --retry 3 -o "$tmp" "$1" || { rm -f "$tmp"; return 1; }
    printf '%s  %s\n' "$2" "$tmp" | sha256sum -c --status || {
        rm -f "$tmp"; printf 'Error: SHA-256 mismatch: %s\n' "$1" >&2; return 1; }
    mv -f "$tmp" "$3"
}

sbl_install() {
    mkdir -p "$SBL_TOOLS_DIR/bin"
    if [[ ! -x $(sbl_cc) ]]; then
        printf -- '- NDK %s (about 530 MB)...\n' "$SBL_NDK_VERSION" >&2
        sbl_download "$SBL_NDK_URL" "$SBL_NDK_SHA256" "$SBL_TOOLS_DIR/ndk.zip"
        unzip -q -o "$SBL_TOOLS_DIR/ndk.zip" -d "$SBL_TOOLS_DIR" && rm -f "$SBL_TOOLS_DIR/ndk.zip"
    fi
    if ! command -v mkbootimg >/dev/null; then
        sbl_download "$SBL_MKBOOTIMG_URL" "$SBL_MKBOOTIMG_SHA256" "$SBL_TOOLS_DIR/bin/mkbootimg"
        chmod 0755 "$SBL_TOOLS_DIR/bin/mkbootimg"
    fi
    if ! command -v avbroot >/dev/null; then
        sbl_download "$SBL_AVBROOT_URL" "$SBL_AVBROOT_SHA256" "$SBL_TOOLS_DIR/avbroot.zip"
        unzip -q -o "$SBL_TOOLS_DIR/avbroot.zip" avbroot -d "$SBL_TOOLS_DIR/bin" && rm -f "$SBL_TOOLS_DIR/avbroot.zip"
        chmod 0755 "$SBL_TOOLS_DIR/bin/avbroot"
    fi
    if [[ ! -f $SBL_STB_DIR/stb_truetype.h ]]; then
        mkdir -p "$SBL_STB_DIR"
        sbl_download "$SBL_STB_URL" "$SBL_STB_SHA256" "$SBL_STB_DIR/stb_truetype.h"
    fi
    if [[ ! -f $SBL_ROBOTO_DIR/Roboto-Regular.ttf || ! -f $SBL_ROBOTO_DIR/LICENSE ]]; then
        mkdir -p "$SBL_ROBOTO_DIR"
        sbl_download "$SBL_ROBOTO_URL" "$SBL_ROBOTO_SHA256" "$SBL_TOOLS_DIR/roboto.zip"
        unzip -q -o "$SBL_TOOLS_DIR/roboto.zip" Roboto-Regular.ttf -d "$SBL_ROBOTO_DIR" && rm -f "$SBL_TOOLS_DIR/roboto.zip"
        printf '%s  %s\n' "$SBL_ROBOTO_TTF_SHA256" "$SBL_ROBOTO_DIR/Roboto-Regular.ttf" | sha256sum -c --status ||
            { rm -f "$SBL_ROBOTO_DIR/Roboto-Regular.ttf"; printf 'Error: Roboto-Regular.ttf SHA-256 mismatch\n' >&2; return 1; }
        sbl_download "$SBL_ROBOTO_LICENSE_URL" "$SBL_ROBOTO_LICENSE_SHA256" "$SBL_ROBOTO_DIR/LICENSE"
    fi
    sbl_check
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    case ${1:-check} in
        check) sbl_check && printf 'All dependencies present.\n' ;;
        install) sbl_install && printf 'Dependencies installed in %s.\n' "$SBL_TOOLS_DIR" ;;
        *) printf 'Usage: scripts/dependencies.sh check|install\n' >&2; exit 1 ;;
    esac
fi
