# Patches de kernel do ShitBootloader

Ficam aqui, separados dos projetos, os patches que o kernel precisa para o ShitBootloader. Cada
projeto que usa o SBL (HyOS990, ShitStockMod) aplica esta pasta na própria árvore do
ExtremeKRNL, depois dos seus patches, e confere o `.config` final com
`scripts/checar_kernel.sh`.

| Fase | Patches | Requisitos |
|---|---|---|
| 0.1 (modo seguro, TWRP, Download, logs) | nenhum | já presentes no ExtremeKRNL (`requisitos.txt`, fase `0.1`) |
| slots A/B | a criar depois do teste do `kexec` | `CONFIG_KEXEC=y` e o que o teste mostrar |

Formato dos patches, quando existirem: `NNNN-descricao.patch` (`git format-patch`), aplicados em
ordem numérica com `git apply`, com autor, origem e licença no cabeçalho.
