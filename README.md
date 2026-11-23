# ShitBootloader (SM)

Mini bootloader de segundo estágio para o Galaxy S20+ (Exynos 990), separado do port
[HyOS990](https://github.com/At30c). Ele entra no lugar do `/init` da ramdisk do `boot.img`:
o S-Boot da Samsung carrega o `boot.img` como sempre e o kernel executa o ShitBootloader (SBL)
antes do Android.

## O que faz (versão 0.1)

1. Vibra uma vez ao iniciar: a partir daí há 1,5 s para segurar uma tecla.
2. Copia os logs do boot anterior (`/proc/last_kmsg` e o pstore) para
   `/cache/shitbootloader/logs/<0-3>/`, em quatro posições rotativas.
3. Conforme a tecla segurada por pelo menos 0,4 s:

| Tecla | Ação |
|---|---|
| Volume + | Reinicia no recovery (TWRP) |
| Volume − | Reinicia no modo Download |
| Nenhuma (ou as duas) | Segue para o Android no mesmo kernel (modo seguro) |

Duas vibrações confirmam um reinício. No modo seguro, o SBL desmonta o que usou e executa o
`init` original (guardado em `/init.android`) no mesmo processo: para o Android é um boot
comum do kernel que está no `boot.img`.

Não depende da tela nem do botão Power. Segure a tecla **depois** da primeira vibração, para não
coincidir com as combinações do próprio S-Boot.

## Requisitos

- Bootloader desbloqueado e `vbmeta` com flags=3 (verificação desligada), como no HyOS990.
- Um `boot.img` que já inicia, com cabeçalho v2, ramdisk gzip e `/init` regular (por exemplo o
  ZIP de kernel do HyOS990, `HyOS990_kernel_<aparelho>_<data>.zip`).
- Linux x86_64. Dependências declaradas em `scripts/dependencies.sh` (NDK r25c, `mkbootimg`
  do ExtremeKRNL, avbroot 3.37.1 e ferramentas do sistema), com SHA-256 conferido.

## Compilar

```bash
scripts/dependencies.sh install        # ou SBL_NDK_DIR=<NDK r25c já instalado>
scripts/build.sh --base HyOS990_kernel_y2slte_20261123.zip
```

Saídas em `out/build/`: `ShitBootloader_<modelo>_<data>.img`, o ZIP para o TWRP e os SHA-256.
O instalador grava só a partição `boot` e recusa outro modelo (`ro.bootloader`). A chave do
rodapé AVB é gerada em `out/keys/avb.pem` na primeira execução (não é verificada com
flags=3).

## Integração com as ROMs (HyOS990 e ShitStockMod)

O SBL não compila kernel e não depende de uma ROM específica. Os dois projetos geram o boot do
mesmo jeito (o `build.sh` do ExtremeKRNL produz `build/out/<modelo>/boot.img`, cada um com os
seus patches), e o SBL entra depois disso:

1. o projeto aplica, na própria árvore do ExtremeKRNL e depois dos seus patches, os patches de
   `patches/kernel/` (na fase 0.1 não há nenhum);
2. confere o `.config` com `scripts/checar_kernel.sh --config <objetos>/.config`;
3. compila o kernel e monta o `boot.img` como sempre (no HyOS990, já com o `fstab` do port);
4. passa esse `boot.img` por `scripts/build.sh --base boot.img --saida <pasta>` e usa o
   resultado no lugar do original, nos pacotes que gravam a partição `boot`.

Requisitos do `boot.img` de base: cabeçalho v2 com página de 2048 bytes, sem seção `second`,
ramdisk gzip ou LZ4 legado com `/init` regular, DTB e rodapé AVB `Sha256Rsa4096`. A mesma base
e a mesma fonte geram o mesmo `boot.img` (datas e inodes fixos na ramdisk); só a assinatura do
rodapé AVB varia com a chave de cada máquina.

A integração ainda não está ligada em nenhum dos dois projetos: fica para depois do primeiro
teste no aparelho.

## Voltar ao boot anterior

Instale pelo TWRP o ZIP de kernel usado como base. Se o SBL impedir o boot e o TWRP não abrir
pelo Volume +, entre no TWRP pelo caminho de sempre (Download e gravação do cache).

## Planejado

- Slots de kernel A/B com contador de tentativas e volta automática (exige `kexec`;
  `CONFIG_KEXEC` está desligado no ExtremeKRNL atual).
- Menu na tela.
- Entrada para um segundo sistema (ideia guardada, sem data).

## Créditos e licença

- Montagem do `boot.img` (parâmetros do `mkbootimg`, `SEANDROIDENFORCE`, campos do cabeçalho
  e rodapé AVB no tamanho da partição) baseada no `scripts/cip_boot_teste.sh` do HyOS990.
- `mkbootimg`: AOSP, binário distribuído no ExtremeKRNL/ExtremeXT (fork
  `At30c/SSM_990v2BYEXTREME`, commit `50782bcd`).
- avbroot: Andrew Gunnerson (chenxiaolong), GPL-3.0-only.
- Android NDK r25c: Google.

Código do ShitBootloader: GPL-3.0-or-later (`LICENSE`).
