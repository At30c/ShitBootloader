#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ShitBootloader: confere se o .config de um kernel atende aos requisitos do SBL.
# Uso: scripts/checar_kernel.sh --config ARQUIVO [--fase 0.1|slots]
#   --fase  0.1 (padrão) confere só a fase 0.1; slots confere também a fase dos slots.
set -Eeuo pipefail
ROOT=$(cd -- "${BASH_SOURCE[0]%/*}/.." && pwd)
fail() { printf 'Erro: %s\n' "$*" >&2; exit 1; }
config='' fase=0.1
while [[ $# -gt 0 ]]; do
    case $1 in --config) config=${2:-} ;; --fase) fase=${2:-} ;; *) fail "opção desconhecida: $1" ;; esac
    shift 2 || fail "falta o valor de $1"
done
[[ -f $config ]] || fail 'informe --config com o .config do kernel.'
[[ $fase == 0.1 || $fase == slots ]] || fail "fase inválida: $fase"
faltam=0
while read -r f opcao motivo; do
    [[ -z $f || $f == \#* ]] && continue
    [[ $f == 0.1 || $fase == slots ]] || continue
    if grep -qx "$opcao" "$config"; then
        printf '  [OK]    %s\n' "$opcao"
    else
        printf '  [FALTA] %s (%s; fase %s)\n' "$opcao" "$motivo" "$f"
        faltam=$((faltam + 1))
    fi
done < "$ROOT/patches/kernel/requisitos.txt"
(( faltam == 0 )) || fail "$faltam requisito(s) ausente(s)."
printf 'Kernel atende à fase %s do ShitBootloader.\n' "$fase"
