#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ShitBootloader: única fonte das dependências (versões, URLs e SHA-256) e instalação local em
# out/tools. Origens e hashes iguais aos conferidos no catálogo do HyOS990
# (scripts/dependencies.sh do projeto HyOS990, mesmo autor).
#
# Uso: scripts/dependencies.sh check|install
#      source scripts/dependencies.sh   (define SBL_* e o PATH das ferramentas)
set -Eeuo pipefail

SBL_ROOT=$(cd -- "${BASH_SOURCE[0]%/*}/.." && pwd)
SBL_OUT_DIR=${SBL_OUT_DIR:-"$SBL_ROOT/out"}
SBL_TOOLS_DIR=${SBL_TOOLS_DIR:-"$SBL_OUT_DIR/tools"}

# Android NDK r25c (Google): compila o /init estático para ARM64 (bionic, API 30).
SBL_NDK_VERSION=r25c
SBL_NDK_URL=https://dl.google.com/android/repository/android-ndk-r25c-linux.zip
SBL_NDK_SHA256=769ee342ea75f80619d985c2da990c48b3d8eaf45f48783a2d48870d04b46108
# SBL_NDK_DIR permite reaproveitar um NDK r25c já instalado (por exemplo o do HyOS990).
SBL_NDK_DIR=${SBL_NDK_DIR:-"$SBL_TOOLS_DIR/android-ndk-$SBL_NDK_VERSION"}

# mkbootimg binário do AOSP distribuído no ExtremeKRNL (fork At30c/SSM_990v2BYEXTREME,
# commit 50782bcd, pasta toolchain/), o mesmo que gera os boot.img aceitos pelo S-Boot.
SBL_EXTREMEKRNL_COMMIT=50782bcd1df54149c72e2e75c48f0573885d7108
SBL_MKBOOTIMG_URL="https://raw.githubusercontent.com/At30c/SSM_990v2BYEXTREME/$SBL_EXTREMEKRNL_COMMIT/toolchain/mkbootimg"
SBL_MKBOOTIMG_SHA256=a6f6384b0f98eae1b2f8d7856fbfdc7f2c7c49905c228ccc7e23bc6098a3046c

# avbroot (chenxiaolong/avbroot, GPL-3.0-only): rodapé AVB do boot.img, sem Python.
SBL_AVBROOT_VERSION=3.37.1
SBL_AVBROOT_URL="https://github.com/chenxiaolong/avbroot/releases/download/v$SBL_AVBROOT_VERSION/avbroot-$SBL_AVBROOT_VERSION-x86_64-unknown-linux-gnu.zip"
SBL_AVBROOT_SHA256=ca8e1e02bc33f5569d5228f312ce1351d0244fecd2d2163cb5a3c1a283a6e4a3

# Ferramentas do sistema (pacotes apt entre parênteses).
SBL_SISTEMA=(curl unzip zip cpio gzip lz4 openssl sha256sum od dd cmp find sort)
# curl unzip zip cpio gzip lz4 openssl (coreutils: sha256sum od dd sort; diffutils: cmp; findutils: find)

export PATH="$SBL_TOOLS_DIR/bin:$PATH"

sbl_cc() { printf '%s\n' "$SBL_NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"; }

sbl_check() {
    local faltando=0 t
    for t in "${SBL_SISTEMA[@]}"; do
        command -v "$t" >/dev/null || { printf '  [FALTA] %s (instale pelo apt)\n' "$t" >&2; faltando=$((faltando + 1)); }
    done
    [[ -x $(sbl_cc) ]] || { printf '  [FALTA] NDK %s em %s\n' "$SBL_NDK_VERSION" "$SBL_NDK_DIR" >&2; faltando=$((faltando + 1)); }
    command -v mkbootimg >/dev/null || { printf '  [FALTA] mkbootimg\n' >&2; faltando=$((faltando + 1)); }
    command -v avbroot >/dev/null || { printf '  [FALTA] avbroot\n' >&2; faltando=$((faltando + 1)); }
    (( faltando == 0 )) || { printf 'Faltam %d dependências: scripts/dependencies.sh install\n' "$faltando" >&2; return 1; }
}

sbl_baixar() { # URL SHA256 DESTINO
    local tmp
    tmp=$(mktemp "$SBL_TOOLS_DIR/.baixando.XXXXXX")
    curl -fL --retry 3 -o "$tmp" "$1" || { rm -f "$tmp"; return 1; }
    printf '%s  %s\n' "$2" "$tmp" | sha256sum -c --status || {
        rm -f "$tmp"; printf 'Erro: SHA-256 não confere: %s\n' "$1" >&2; return 1; }
    mv -f "$tmp" "$3"
}

sbl_install() {
    mkdir -p "$SBL_TOOLS_DIR/bin"
    if [[ ! -x $(sbl_cc) ]]; then
        printf -- '- NDK %s (cerca de 530 MB)...\n' "$SBL_NDK_VERSION" >&2
        sbl_baixar "$SBL_NDK_URL" "$SBL_NDK_SHA256" "$SBL_TOOLS_DIR/ndk.zip"
        unzip -q -o "$SBL_TOOLS_DIR/ndk.zip" -d "$SBL_TOOLS_DIR" && rm -f "$SBL_TOOLS_DIR/ndk.zip"
    fi
    if ! command -v mkbootimg >/dev/null; then
        sbl_baixar "$SBL_MKBOOTIMG_URL" "$SBL_MKBOOTIMG_SHA256" "$SBL_TOOLS_DIR/bin/mkbootimg"
        chmod 0755 "$SBL_TOOLS_DIR/bin/mkbootimg"
    fi
    if ! command -v avbroot >/dev/null; then
        sbl_baixar "$SBL_AVBROOT_URL" "$SBL_AVBROOT_SHA256" "$SBL_TOOLS_DIR/avbroot.zip"
        unzip -q -o "$SBL_TOOLS_DIR/avbroot.zip" avbroot -d "$SBL_TOOLS_DIR/bin" && rm -f "$SBL_TOOLS_DIR/avbroot.zip"
        chmod 0755 "$SBL_TOOLS_DIR/bin/avbroot"
    fi
    sbl_check
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    case ${1:-check} in
        check) sbl_check && printf 'Dependências presentes.\n' ;;
        install) sbl_install && printf 'Dependências instaladas em %s.\n' "$SBL_TOOLS_DIR" ;;
        *) printf 'Uso: scripts/dependencies.sh check|install\n' >&2; exit 1 ;;
    esac
fi
