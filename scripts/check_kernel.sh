#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ShitBootloader: checks whether a kernel .config meets the SBL requirements.
# Usage: scripts/check_kernel.sh --config FILE [--phase 0.1|slots]
#   --phase  0.1 (default) checks only phase 0.1; slots also checks the slots phase.
set -Eeuo pipefail
ROOT=$(cd -- "${BASH_SOURCE[0]%/*}/.." && pwd)
fail() { printf 'Error: %s\n' "$*" >&2; exit 1; }
config='' phase=0.1
while [[ $# -gt 0 ]]; do
    case $1 in --config) config=${2:-} ;; --phase) phase=${2:-} ;; *) fail "unknown option: $1" ;; esac
    shift 2 || fail "missing value for $1"
done
[[ -f $config ]] || fail 'pass --config with the kernel .config.'
[[ $phase == 0.1 || $phase == slots ]] || fail "invalid phase: $phase"
missing=0
while read -r p option reason; do
    [[ -z $p || $p == \#* ]] && continue
    [[ $p == 0.1 || $phase == slots ]] || continue
    if grep -qx "$option" "$config"; then
        printf '  [OK]      %s\n' "$option"
    else
        printf '  [MISSING] %s (%s; phase %s)\n' "$option" "$reason" "$p"
        missing=$((missing + 1))
    fi
done < "$ROOT/patches/kernel/requirements.txt"
(( missing == 0 )) || fail "$missing requirement(s) missing."
printf 'The kernel meets phase %s of the ShitBootloader.\n' "$phase"
