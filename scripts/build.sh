#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ShitBootloader: builds the boot.img with the SBL /init from a boot.img that already boots.
#
# Usage: scripts/build.sh --base BOOT.img|KERNEL.zip [--model G985F] [--out DIR] [--firmware FILE]...
#   --base      boot.img (header v2) or kernel ZIP with boot.img at its root, for example
#               out/package/y2slte/HyOS990_kernel_y2slte_<date>.zip from HyOS990.
#   --model     ro.bootloader substring required by the installer (default: the base ZIP's, or
#               G985F).
#   --out       output directory (default: out/build).
#   --firmware  firmware file shipped in the ramdisk /lib/firmware (repeatable). The kernel loads
#               it directly at boot, without waiting for ueventd. Pass cs40l25a.wmfw, cs40l20.bin
#               and cs40l25a_exc.bin from the Samsung vendor so the vibrator works in the SBL. They
#               only end up in the generated boot.img, never in the repository.
#   --loader-kernel  Image of the HyOS990 loader kernel (lineage_kernel.sh --loader). The boot.img gets
#               that kernel and /sbl/loader: it only shows the menu and kexecs the slot boot.img
#               files (a normal build of this script) from CACHE (src/slots.c, loader mode).
#
# Steps: builds the static SBL (NDK), rebuilds the ramdisk with the original init at /init.android
# and the SBL at /init, creates the boot.img with the base's kernel, DTB, command line and header,
# and applies the AVB footer at the partition size. The boot.img layout (mkbootimg parameters,
# SEANDROIDENFORCE, header fields 28/44 and AVB footer) follows HyOS990's
# scripts/cip_boot_teste.sh, verified against the S20+ S-Boot.
set -Eeuo pipefail
ROOT=$(cd -- "${BASH_SOURCE[0]%/*}/.." && pwd)
source "$ROOT/scripts/dependencies.sh"
fail() { printf 'Error: %s\n' "$*" >&2; exit 1; }

base='' model='' out="$SBL_OUT_DIR/build" firmwares=() loader_kernel=''
while [[ $# -gt 0 ]]; do
    case $1 in
        --base) base=${2:-} ;; --model) model=${2:-} ;; --out) out=${2:-} ;;
        --firmware) firmwares+=("${2:-}") ;;
        --loader-kernel) loader_kernel=${2:-} ;;
        -h|--help) sed -n '3,20p' "$0"; exit 0 ;;
        *) fail "unknown option: $1" ;;
    esac
    shift 2 || fail "missing value for $1"
done
[[ -f $base ]] || fail 'pass --base with a boot.img or a kernel ZIP.'
if [[ -n $loader_kernel ]]; then
    [[ -f $loader_kernel && $(od -An -c -j56 -N4 -- "$loader_kernel" | tr -d ' ') == ARMd ]] ||
        fail "--loader-kernel is not a raw arm64 Image: $loader_kernel"
fi
for fw in "${firmwares[@]}"; do
    [[ -f $fw && ${fw##*/} =~ ^[A-Za-z0-9._-]+$ ]] || fail "invalid firmware: $fw"
done
(( ${#firmwares[@]} )) || printf -- '- Warning: no --firmware; a vibrator that loads firmware (Galaxy S20+) will not work in the SBL.\n' >&2
mkdir -p "$out"; out=$(cd -- "$out" && pwd)
sbl_check

mkdir -p "$SBL_OUT_DIR"; tmp=$(mktemp -d "$SBL_OUT_DIR/.tmp.XXXXXX"); trap 'rm -rf -- "$tmp"' EXIT
if [[ $base == *.zip ]]; then
    unzip -q -o -- "$base" boot.img -d "$tmp/base" || fail "boot.img missing from $base"
    if [[ -z $model ]]; then
        model=$(unzip -p -- "$base" META-INF/com/google/android/updater-script 2>/dev/null |
            sed -n 's/.*is_substring("\([A-Z0-9]*\)", getprop("ro.bootloader")).*/\1/p' | head -1)
    fi
    base="$tmp/base/boot.img"
fi
model=${model:-G985F}
[[ $model =~ ^[A-Z0-9]+$ ]] || fail "invalid model: $model"
[[ $(head -c 8 "$base") == 'ANDROID!' ]] || fail 'base has no boot.img header'

u32() { od -An -tu4 -j"$2" -N4 -- "$1" | tr -d ' '; }
pages() { echo $(( ($1 + 2047) / 2048 * 2048 )); }
[[ $(u32 "$base" 40) == 2 && $(u32 "$base" 36) == 2048 ]] || fail 'base must be a header v2 boot.img with 2048-byte pages'

# 1. Static SBL /init.
printf -- '- Building the SBL...\n' >&2
"$(sbl_cc)" -static -O2 -Wall -Werror -s -I "$ROOT/src" -I "$SBL_STB_DIR" -o "$tmp/sbl" \
    "$ROOT/src/sbl.c" "$ROOT/src/display.c" "$ROOT/src/slots.c" -lm
elf_machine=$(od -An -tx1 -j18 -N2 "$tmp/sbl" | tr -d ' ')
[[ $elf_machine == b700 ]] || fail 'the SBL is not ARM64'

# 2. Base boot sections.
k=$(u32 "$base" 8); r=$(u32 "$base" 16); s=$(u32 "$base" 24); rd=$(u32 "$base" 1632); dtb=$(u32 "$base" 1648)
(( s == 0 )) || fail 'base with a second section is not supported'
off=2048
dd if="$base" of="$tmp/kernel" bs=4096 iflag=skip_bytes,count_bytes skip=$off count="$k" status=none
off=$((off + $(pages "$k")))
dd if="$base" of="$tmp/ramdisk.gz" bs=4096 iflag=skip_bytes,count_bytes skip=$off count="$r" status=none
off=$((off + $(pages "$r") + $(pages "$rd")))
(( dtb > 0 )) || fail 'base has no DTB'
dd if="$base" of="$tmp/dtb" bs=4096 iflag=skip_bytes,count_bytes skip=$off count="$dtb" status=none
if [[ -n $loader_kernel ]]; then
    cp -- "$loader_kernel" "$tmp/kernel"
    k=$(stat -c %s -- "$tmp/kernel")
fi
cmdline=$(dd if="$base" bs=1 skip=64 count=512 status=none | tr -d '\0')
board=$(dd if="$base" bs=1 skip=48 count=16 status=none | tr -d '\0')

# 3. Ramdisk: original init at /init.android, SBL at /init.
mkdir "$tmp/rd"
case $(od -An -tx1 -N4 "$tmp/ramdisk.gz" | tr -d ' \n') in
    1f8b*) compression=gzip; gzip -dc "$tmp/ramdisk.gz" > "$tmp/ramdisk.cpio" ;;
    02214c18) compression=lz4; lz4 -dc "$tmp/ramdisk.gz" > "$tmp/ramdisk.cpio" ;;
    *) fail 'base ramdisk compression not recognized (gzip or legacy lz4)' ;;
esac
(cd "$tmp/rd" && cpio -idm --quiet --no-absolute-filenames < "$tmp/ramdisk.cpio")
[[ -f $tmp/rd/init && ! -L $tmp/rd/init ]] || fail 'base ramdisk has no regular /init'
[[ ! -e $tmp/rd/init.android ]] || fail 'base already has /init.android (already an SBL boot?)'
mv "$tmp/rd/init" "$tmp/rd/init.android"
install -m 0750 "$tmp/sbl" "$tmp/rd/init"
# Screen font (Roboto, Apache-2.0) with its license, and the requested firmware.
[[ ! -e $tmp/rd/sbl && ! -e $tmp/rd/lib/firmware ]] || fail "base ramdisk already has /sbl or /lib/firmware"
install -d -m 0755 "$tmp/rd/sbl"
install -m 0644 "$SBL_ROBOTO_DIR/Roboto-Regular.ttf" "$tmp/rd/sbl/Roboto-Regular.ttf"
install -m 0644 "$SBL_ROBOTO_DIR/LICENSE" "$tmp/rd/sbl/LICENSE-Roboto.txt"
if [[ -n $loader_kernel ]]; then
    # Loader mode marker; the HyOS990 A/B marker would make the loader kernel spend a slot try that
    # the SBL spends again (the real kernel gets androidboot.slot_suffix from the SBL instead).
    printf 'loader\n' > "$tmp/rd/sbl/loader"
    rm -f -- "$tmp/rd/hyos990.ab"
fi
if (( ${#firmwares[@]} )); then
    install -d -m 0755 "$tmp/rd/lib" "$tmp/rd/lib/firmware"
    for fw in "${firmwares[@]}"; do install -m 0644 "$fw" "$tmp/rd/lib/firmware/${fw##*/}"; done
fi
# Fixed timestamps: the same base and sources produce the same boot.img.
find "$tmp/rd" -exec touch -h -d @0 {} +
(cd "$tmp/rd" && find . -mindepth 1 | LC_ALL=C sort | cpio -o -H newc -R 0:0 --renumber-inodes --ignore-devno --quiet) > "$tmp/ramdisk-sbl.cpio"
if [[ $compression == gzip ]]; then gzip -9n < "$tmp/ramdisk-sbl.cpio" > "$tmp/ramdisk-sbl.gz"
else lz4 -l -12 --favor-decSpeed -c "$tmp/ramdisk-sbl.cpio" > "$tmp/ramdisk-sbl.gz"; fi

# 4. boot.img.
mkbootimg --kernel "$tmp/kernel" --ramdisk "$tmp/ramdisk-sbl.gz" --dtb "$tmp/dtb" --cmdline "$cmdline" \
    --base 0x10000000 --kernel_offset 0x00008000 --ramdisk_offset 0x01000000 \
    --tags_offset 0x00000100 --dtb_offset 0x00000000 --os_version 15.0.0 \
    --os_patch_level 2089-08-01 --board "$board" --pagesize 2048 --header_version 2 \
    -o "$tmp/boot.img"
printf 'SEANDROIDENFORCE' >> "$tmp/boot.img"
for o in 28 44; do dd if="$base" of="$tmp/boot.img" bs=1 skip=$o seek=$o count=4 conv=notrunc status=none; done
dd if="$tmp/boot.img" bs=4096 iflag=skip_bytes,count_bytes skip=2048 count="$k" status=none | cmp -s - "$tmp/kernel" ||
    fail 'the kernel inside boot.img does not match the base'

# 5. AVB footer at the partition size (vbmeta with flags=3 does not verify, but S-Boot reads the
#    footer; without it, the old footer at the end of the partition makes S-Boot reject the DTB).
key="$SBL_OUT_DIR/keys/avb.pem"
if [[ ! -f $key ]]; then
    mkdir -p "${key%/*}"; (umask 077; openssl genrsa -out "$key" 4096 2>/dev/null)
fi
avbroot avb unpack -q -i "$base" --output-info "$tmp/info.toml" --no-output-raw --log-level warn ||
    fail 'base has no readable AVB footer'
grep -q '^algorithm_type = "Sha256Rsa4096"$' "$tmp/info.toml" || fail 'base AVB algorithm is not Sha256Rsa4096'
avbroot avb pack -q -o "$tmp/boot-avb.img" --input-info "$tmp/info.toml" --input-raw "$tmp/boot.img" \
    -k "$key" --force --log-level warn || fail 'failed to create the AVB footer'
[[ $(tail -c 64 "$tmp/boot-avb.img" | head -c 4) == AVBf ]] || fail 'AVB footer missing'

# 6. Outputs: boot.img and TWRP ZIP.
mkdir -p "$out"
date=$(date +%Y%m%d)
name="ShitBootloader_${model}_$date"
[[ -n $loader_kernel ]] && name="ShitBootloader_loader_${model}_$date"
cp "$tmp/boot-avb.img" "$out/$name.img"
mkdir -p "$tmp/zip/META-INF/com/google/android"
cp "$tmp/boot-avb.img" "$tmp/zip/boot.img"
sed "s/@MODEL@/$model/g" "$ROOT/installer/update-binary" > "$tmp/zip/META-INF/com/google/android/update-binary"
printf '#SHITBOOTLOADER\n' > "$tmp/zip/META-INF/com/google/android/updater-script"
rm -f "$out/$name.zip"
cp "$tmp/rd/sbl/LICENSE-Roboto.txt" "$tmp/zip/LICENSE-Roboto.txt"
(cd "$tmp/zip" && zip -q -r -X "$out/$name.zip" META-INF boot.img LICENSE-Roboto.txt)
(cd "$out" && sha256sum "$name.img" "$name.zip" > "$name.sha256")
printf -- '- boot.img: %s\n- ZIP:      %s (model %s)\n' "$out/$name.img" "$out/$name.zip" "$model" >&2
