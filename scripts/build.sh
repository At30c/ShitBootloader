#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ShitBootloader: monta o boot.img com o /init do SBL a partir de um boot.img que já inicia.
#
# Uso: scripts/build.sh --base BOOT.img|KERNEL.zip [--modelo G985F] [--saida DIR]
#   --base    boot.img (cabeçalho v2) ou ZIP de kernel com boot.img na raiz, por exemplo
#             out/package/y2slte/HyOS990_kernel_y2slte_<data>.zip do HyOS990.
#   --modelo  trecho de ro.bootloader exigido pelo instalador (padrão: o do ZIP de base, ou G985F).
#   --saida   pasta de saída (padrão: out/build).
#
# Passos: compila src/sbl.c estático (NDK), recria a ramdisk com o init original em
# /init.android e o SBL em /init, gera o boot.img com o mesmo kernel, DTB, linha de comando e
# cabeçalho do boot de base e aplica o rodapé AVB no tamanho da partição. A montagem do boot.img
# (parâmetros do mkbootimg, SEANDROIDENFORCE, campos 28/44 e rodapé AVB) segue o
# scripts/cip_boot_teste.sh do HyOS990, conferido no S-Boot do S20+.
set -Eeuo pipefail
ROOT=$(cd -- "${BASH_SOURCE[0]%/*}/.." && pwd)
source "$ROOT/scripts/dependencies.sh"
fail() { printf 'Erro: %s\n' "$*" >&2; exit 1; }

base='' modelo='' saida="$SBL_OUT_DIR/build"
while [[ $# -gt 0 ]]; do
    case $1 in
        --base) base=${2:-} ;; --modelo) modelo=${2:-} ;; --saida) saida=${2:-} ;;
        -h|--help) sed -n '3,15p' "$0"; exit 0 ;;
        *) fail "opção desconhecida: $1" ;;
    esac
    shift 2 || fail "falta o valor de $1"
done
[[ -f $base ]] || fail 'informe --base com um boot.img ou um ZIP de kernel.'
mkdir -p "$saida"; saida=$(cd -- "$saida" && pwd)
sbl_check

mkdir -p "$SBL_OUT_DIR"; tmp=$(mktemp -d "$SBL_OUT_DIR/.tmp.XXXXXX"); trap 'rm -rf -- "$tmp"' EXIT
if [[ $base == *.zip ]]; then
    unzip -q -o -- "$base" boot.img -d "$tmp/base" || fail "boot.img ausente em $base"
    if [[ -z $modelo ]]; then
        modelo=$(unzip -p -- "$base" META-INF/com/google/android/updater-script 2>/dev/null |
            sed -n 's/.*is_substring("\([A-Z0-9]*\)", getprop("ro.bootloader")).*/\1/p' | head -1)
    fi
    base="$tmp/base/boot.img"
fi
modelo=${modelo:-G985F}
[[ $modelo =~ ^[A-Z0-9]+$ ]] || fail "modelo inválido: $modelo"
[[ $(head -c 8 "$base") == 'ANDROID!' ]] || fail 'base sem cabeçalho de boot.img'

u32() { od -An -tu4 -j"$2" -N4 -- "$1" | tr -d ' '; }
paginas() { echo $(( ($1 + 2047) / 2048 * 2048 )); }
[[ $(u32 "$base" 40) == 2 && $(u32 "$base" 36) == 2048 ]] || fail 'base precisa ser cabeçalho v2 com página de 2048 bytes'

# 1. /init do SBL, estático.
printf -- '- Compilando o SBL...\n' >&2
"$(sbl_cc)" -static -O2 -Wall -Werror -s -o "$tmp/sbl" "$ROOT/src/sbl.c"
file_tipo=$(od -An -tx1 -j18 -N2 "$tmp/sbl" | tr -d ' ')
[[ $file_tipo == b700 ]] || fail 'o SBL não saiu ARM64'

# 2. Seções do boot de base.
k=$(u32 "$base" 8); r=$(u32 "$base" 16); s=$(u32 "$base" 24); rd=$(u32 "$base" 1632); dtb=$(u32 "$base" 1648)
(( s == 0 )) || fail 'base com seção second não suportada'
off=2048
dd if="$base" of="$tmp/kernel" bs=4096 iflag=skip_bytes,count_bytes skip=$off count="$k" status=none
off=$((off + $(paginas "$k")))
dd if="$base" of="$tmp/ramdisk.gz" bs=4096 iflag=skip_bytes,count_bytes skip=$off count="$r" status=none
off=$((off + $(paginas "$r") + $(paginas "$rd")))
(( dtb > 0 )) || fail 'base sem DTB'
dd if="$base" of="$tmp/dtb" bs=4096 iflag=skip_bytes,count_bytes skip=$off count="$dtb" status=none
cmdline=$(dd if="$base" bs=1 skip=64 count=512 status=none | tr -d '\0')
board=$(dd if="$base" bs=1 skip=48 count=16 status=none | tr -d '\0')

# 3. Ramdisk: init original em /init.android, SBL em /init.
mkdir "$tmp/rd"
case $(od -An -tx1 -N4 "$tmp/ramdisk.gz" | tr -d ' \n') in
    1f8b*) compressao=gzip; gzip -dc "$tmp/ramdisk.gz" > "$tmp/ramdisk.cpio" ;;
    02214c18) compressao=lz4; lz4 -dc "$tmp/ramdisk.gz" > "$tmp/ramdisk.cpio" ;;
    *) fail 'ramdisk da base sem compressão reconhecida (gzip ou lz4 legado)' ;;
esac
(cd "$tmp/rd" && cpio -idm --quiet --no-absolute-filenames < "$tmp/ramdisk.cpio")
[[ -f $tmp/rd/init && ! -L $tmp/rd/init ]] || fail 'ramdisk da base sem /init regular'
[[ ! -e $tmp/rd/init.android ]] || fail 'a base já tem /init.android (já é um boot do SBL?)'
mv "$tmp/rd/init" "$tmp/rd/init.android"
install -m 0750 "$tmp/sbl" "$tmp/rd/init"
# Datas fixas: a mesma base e a mesma fonte geram o mesmo boot.img.
find "$tmp/rd" -exec touch -h -d @0 {} +
(cd "$tmp/rd" && find . -mindepth 1 | LC_ALL=C sort | cpio -o -H newc -R 0:0 --renumber-inodes --ignore-devno --quiet) > "$tmp/ramdisk-sbl.cpio"
if [[ $compressao == gzip ]]; then gzip -9n < "$tmp/ramdisk-sbl.cpio" > "$tmp/ramdisk-sbl.gz"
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
    fail 'o kernel dentro do boot.img não confere com o da base'

# 5. Rodapé AVB no tamanho da partição (o vbmeta com flags=3 não verifica, mas o S-Boot lê o
#    rodapé; sem ele, o rodapé antigo no fim da partição faz o S-Boot recusar a DTB).
chave="$SBL_OUT_DIR/keys/avb.pem"
if [[ ! -f $chave ]]; then
    mkdir -p "${chave%/*}"; (umask 077; openssl genrsa -out "$chave" 4096 2>/dev/null)
fi
avbroot avb unpack -q -i "$base" --output-info "$tmp/info.toml" --no-output-raw --log-level warn ||
    fail 'base sem rodapé AVB legível'
grep -q '^algorithm_type = "Sha256Rsa4096"$' "$tmp/info.toml" || fail 'algoritmo AVB da base diferente de Sha256Rsa4096'
avbroot avb pack -q -o "$tmp/boot-avb.img" --input-info "$tmp/info.toml" --input-raw "$tmp/boot.img" \
    -k "$chave" --force --log-level warn || fail 'falha ao gerar o rodapé AVB'
[[ $(tail -c 64 "$tmp/boot-avb.img" | head -c 4) == AVBf ]] || fail 'rodapé AVB ausente'

# 6. Saídas: boot.img e ZIP para o TWRP.
mkdir -p "$saida"
data=$(date +%Y%m%d)
nome="ShitBootloader_${modelo}_$data"
cp "$tmp/boot-avb.img" "$saida/$nome.img"
mkdir -p "$tmp/zip/META-INF/com/google/android"
cp "$tmp/boot-avb.img" "$tmp/zip/boot.img"
sed "s/@MODELO@/$modelo/g" "$ROOT/installer/update-binary" > "$tmp/zip/META-INF/com/google/android/update-binary"
printf '#SHITBOOTLOADER\n' > "$tmp/zip/META-INF/com/google/android/updater-script"
rm -f "$saida/$nome.zip"
(cd "$tmp/zip" && zip -q -r -X "$saida/$nome.zip" META-INF boot.img)
(cd "$saida" && sha256sum "$nome.img" "$nome.zip" > "$nome.sha256")
printf -- '- boot.img: %s\n- ZIP:      %s (modelo %s)\n' "$saida/$nome.img" "$saida/$nome.zip" "$modelo" >&2
