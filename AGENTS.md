# Regras e registro — ShitBootloader (SM)

## Regras

1. Escrever documentação, comentários e mensagens ao usuário somente em português brasileiro
   (pt-BR), preservando nomes técnicos.
2. Documentar toda alteração na mesma entrega: este arquivo (registro com motivo, arquivos,
   verificações e pendências) e o README quando o uso mudar. Não apresentar plano como feito.
3. Sem Python. Scripts em Bash em `scripts/`; código do SBL em C em `src/`.
4. Tudo o que é baixado, compilado ou gerado fica em `out/` (`SBL_OUT_DIR`), inclusive
   temporários (o `/tmp` da máquina tem cota pequena).
5. Novas dependências só em `scripts/dependencies.sh`, com versão, URL e SHA-256.
6. Dar crédito a autor, origem e licença de tudo o que vier de terceiros.
7. Nunca registrar senhas nem dados pessoais do usuário.
8. Commit só quando o usuário pedir; mensagens terminam com
   `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.

## Contexto

Projeto separado do port HyOS990 a pedido do usuário (23/11/2026). Motivação: o botão Power do
aparelho está desgastado (hoje o TWRP exige passar pelo Download e gravar o cache), logs de
boots com falha se perdem, e testar kernels novos (CIP) é arriscado sem volta automática.

Desenho acordado:
- Kernel do estágio = o próprio kernel do `boot.img` (ExtremeKRNL); o SBL é o `/init` da
  ramdisk e o init original fica em `/init.android`.
- Modo seguro: `execve` do init original no mesmo kernel (sem `kexec`).
- TWRP e Download pelo motivo do reboot (`recovery`, `download`), que o S-Boot respeita.
- Futuro: slots A/B de kernel com `kexec` e contador de tentativas (o kernel de base precisa de
  `CONFIG_KEXEC`; o 4.19 ARM64 só tem `kexec_load`, então o `kexec-tools` monta a DTB a partir
  de `/sys/firmware/fdt`); menu na tela; entrada para um segundo sistema (dual boot com Linux
  de celular, ideia guardada sem data).

## Registro

### 23/11/2026 — Versão 0.1 (sem kexec)

- Criados `src/sbl.c`, `scripts/dependencies.sh`, `scripts/build.sh`,
  `installer/update-binary`, README, este arquivo, `CLAUDE.md`, `LICENSE` (GPL-3.0) e
  `.gitignore`.
- `sbl.c`: monta `devtmpfs`/`proc`/`sysfs`; vibra por `/sys/class/timed_output/vibrator`
  (caminho visto nos logs do aparelho); procura as teclas de volume pelos bits `EV_KEY` em
  `/dev/input/event*` e lê o estado com `EVIOCGKEY` durante 1,5 s (combinação firme por
  0,4 s); acha a CACHE pelo `PARTNAME` em `/sys/class/block/*/uevent`, monta ext4 e copia
  `/proc/last_kmsg` e o pstore (até 4 MiB por arquivo, 4 posições, `fsync`); reinicia com
  `LINUX_REBOOT_CMD_RESTART2` e `recovery`/`download`; no modo seguro desmonta com
  `MNT_DETACH` e faz `execve("/init.android", {"/init"})`. Se o `execve` falhar, reinicia
  no recovery.
- `build.sh`: compila estático com o NDK r25c (API 30), confere ELF ARM64, extrai kernel,
  ramdisk e DTB do boot de base (cabeçalho v2, página 2048), recria a ramdisk (cpio newc,
  dono 0:0, gzip -9n), gera o boot com os parâmetros do `cip_boot_teste.sh` do HyOS990,
  confere o kernel embutido, aplica o rodapé AVB (`avbroot avb pack` com as informações do
  boot de base, chave RSA-4096 gerada em `out/keys`) e monta o ZIP do TWRP (update-binary
  em shell, sem binário externo; recusa outro modelo).
- Verificações: `dependencies.sh install` baixou e conferiu `mkbootimg` e avbroot (NDK do
  HyOS990 por `SBL_NDK_DIR`); build com a base `HyOS990_kernel_y2slte_20261123.zip`
  (ExtremeKRNL) gerou `out/build/ShitBootloader_G985F_20261123.{img,zip}`. Conferido:
  mesmo kernel, DTB, linha de comando, `board` e campos 28/44 da base; ramdisk com `init`
  (SBL, estático ARM64) e `init.android` e `fstab.exynos990` idênticos aos da base; rodapé
  AVB `boot` com `image_size` 61.865.984 (tamanho da partição).
- **Não testado no aparelho.** Pontos a observar: as teclas aparecem em `/dev/input` antes
  do init (drivers já carregados), o vibrador responde, o `execve` do init original sobe o
  Android como antes e o S-Boot respeita `recovery`/`download`. Log no `dmesg` com o prefixo
  `SBL:`.

### 23/11/2026 — Onde guardar o estado dos slots (decisão de desenho)

- O usuário apontou o risco da CACHE: o "Wipe" do TWRP, o factory reset e as OTAs a limpam.
  Regra adotada: nada de que o SBL precise para iniciar pode depender de partição que o
  recovery limpa. O `boot.img` sempre leva o SBL e um kernel completo (modo seguro).
- Tabela dos slots na `misc` (1 MB, `/dev/block/by-name/misc`). Leitura no aparelho feita pelo
  usuário (`od -A d -c`, só leitura):
  - 0–2 KB: BCB do recovery (zerado no momento);
  - 16.376: `CTAP` (desconhecido; limite da área de "wipe package" do AOSP, 16–32 KB);
  - 32.896 e 32.960: dados binários e `roms` (área de sistema do Android, 32–64 KB);
  - 520.192–520.976: bloco assinado da Samsung (`SignerVer03`, `G985FXXSNHXL1`,
    `SM-G985F_EUR_XX_EKEY0`, `usr frp mrk misc.bin` e assinatura);
  - o resto, até 1.048.576, zerado.
- O AP do firmware Samsung (SM-G986B HYB1) traz `misc.bin` com 520.976 bytes:
  `boot-recovery` + `--data_resizing` + `--delete_apn_changes` no início e o bloco assinado no
  fim. Um flash do AP pelo Odin reescreve só até ~509 KB.
- Decisão: tabela do SBL em **768 KB** (786.432), duas cópias de 4 KB (768 KB e 772 KB), cada uma
  com assinatura `SBL1`, número de sequência e CRC32; grava-se sempre a cópia mais antiga e lê-se
  a mais nova válida. Tabela ausente ou inválida = sem slots (modo seguro). O deslocamento 2048
  fica reservado ao `bootloader_control` do AOSP, caso o A/B virtual seja feito um dia.
- Kernels dos slots na CACHE, com perda tolerada: o SBL confere existência e SHA-256 do arquivo
  e, se faltar ou não conferir, marca o slot como vazio e usa o kernel da `boot`.
- Implementação ainda não feita (depende do `kexec`).

### 23/11/2026 — Compatível com HyOS990 e ShitStockMod; patches de kernel separados

- Pedido do usuário: o SBL deve servir ao HyOS990 e à ShitStockMod (ambos com ExtremeKRNL, a
  SSM sem alguns patches do HyOS990), entrar depois que o kernel é gerado e manter separados os
  `.patch` de que precisa. Integração nos projetos adiada até o teste no aparelho.
- Conferido: os dois geram o boot pelo `build.sh` do ExtremeKRNL (`build/out/<modelo>/boot.img`;
  na SSM, `platform/exynos990/patches/extremekrnl/customize.sh` copia para `kernel/boot.img`).
  O `scripts/build.sh --base` já é o ponto de integração comum.
- `patches/kernel/` (LEIA-ME e `requisitos.txt` por fase) e `scripts/checar_kernel.sh`: fase 0.1
  sem patches; o `.config` do ExtremeKRNL do HyOS990 atende a todos os requisitos da 0.1; a fase
  `slots` acusa `CONFIG_KEXEC` ausente, como esperado.
- `build.sh`: ramdisk LZ4 legado além de gzip (recomprime no mesmo formato; `lz4` no catálogo);
  `--saida` relativa corrigida (o `zip` rodava dentro do temporário); datas fixas (`touch -d @0`)
  e `cpio --renumber-inodes --ignore-devno`, para dois builds seguidos gerarem o mesmo
  `boot.img` (conferido com `cmp`, byte a byte). README com a seção de integração.
- Saída refeita: `ShitBootloader_G985F_20261123.img` SHA-256 `d80b8784…cd17a`, ZIP
  `3f9b8863…79bf`. Não testado no aparelho.
