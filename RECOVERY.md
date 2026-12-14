# Recovery of the 0.3.0 source (14/12/2026)

The 0.3.0 work (24/11 to 02/12/2026: touchscreen, boot problem prompt, boot confirmation from CACHE,
loader mode, slot images on prism, kernel rollback) was built and tested from a working tree on the
old Ubuntu PC that was never committed. The public repository stopped at `3472c84` (0.1, 23/11), and
the working tree was lost in the move to Windows. The 0.3.0 binary kept running on the phones
(the `/init` of the HyOS990 `loader.img`).

The source here was rebuilt from the Claude Code session log of that work (one JSONL file, 24/11 to
14/12), and checked against the 0.3.0 binary recovered from the HyOS990 loader image.

## Method

- Every tool call touching the repository was extracted in order: file reads (numbered), `cat`,
  `sed -n`, `grep -n` outputs, the edits (Edit tool, `perl -0pi`, `sed -i`) and the diff hunks the
  log keeps for each edit.
- A simulator kept each file as lines, with unknown lines as placeholders. It loaded the full prints
  (`slots.c` on 24/11, `slots.h`, `scripts/build.sh` and `display.h`), replayed every edit in log
  order (the same commands, run on a copy) and filled unknown lines from every later read, from the
  text each edit replaced and from older prints placed by content. A read that disagreed with the
  replayed text was reported; the only remaining one is an ordering detail of a single command.
- The remaining gaps were rewritten (below), keeping the known lines verbatim and in order.

## What is exact and what was rewritten

| File | State |
|---|---|
| `src/slots.c`, `src/slots.h`, `src/display.h` | exact (every line read back from the log) |
| `scripts/build.sh` | exact (full print on 01/12 plus the logged `--loader-kernel` edit) |
| `src/sbl.c` | 1,225 of 1,380 lines exact; rewritten: `now_ms`, `klog`, `sleep_ms`, `write_text`, `vibrate`, the firmware functions (`serve_firmware`, `firmware_requests`, `watch_firmware`), the start of `write_sbl_log` and the copy loop of `kmsg_logger` |
| `src/display.c` | 126 of about 450 lines exact (layout, hit test, parts of the drawing and of the framebuffer setup); the rest rewritten: colors/structs, pixel packing and blending, rectangles, the UTF-8 decoder, text measuring and drawing with stb_truetype, the font loader, `display_open`, `display_draw`, `display_keep`, `display_close` |
| `scripts/dependencies.sh` | rewritten from the 0.1 file (translated) with the logged lines kept; stb_truetype and Roboto pinned again (see below) |
| `installer/update-binary`, `scripts/check_kernel.sh`, `patches/kernel/*` | 0.1 files translated to English (the 0.2.0 translation was lost) |
| `README.md`, `AGENTS.md`, `CLAUDE.md` | rewritten; the English sections the log appended (24/11 to 02/12) are kept verbatim in AGENTS.md |
| `scripts/slot.sh`, `scripts/preview.sh` | lost (no print in the log); not needed to build |

The rewritten functions follow the behavior seen in the log: the sbl.log lines `[    5.720] firmware
cancelled: …`, the messages and paths in the 0.3.0 binary, the comments around them and the 0.1
logic of the same functions.

## Dependencies pinned again

- Roboto: the font in the 0.3.0 boot image is `Roboto-Regular.ttf` 2.138 from `roboto-unhinted.zip`
  of googlefonts/roboto release v2.138 (SHA-256 `f3edb805…24c6`, identical), and its `LICENSE`
  (`c71d239d…0ab4`, identical).
- stb_truetype.h: the commit of the original was not recorded; pinned to nothings/stb
  `21866938` (v1.28).

## Validation

- `-static -O2 -Wall -Werror` build with the NDK r25c: passes.
- Strings: every string of the 0.3.0 binary (6 characters or more: log messages, paths, formats,
  file names) is in the rebuilt binary, and the rebuilt binary has none the original lacks, apart
  from the build path of `stb_truetype.h` that the compiler embeds in its asserts. Sizes: 728,352
  bytes (original) and 727,840 bytes (rebuilt).
- Not byte-identical (the rewritten functions and the stb version differ).
- Device (14/12/2026): the rebuilt loader booted HyperOS twice through kexec and ended a kernel
  trial on a confirmed boot (AGENTS.md). The menu looks right on screen (user check), and Boot
  problem came up after two failed boots and "Try booting again" booted the system. The slot
  rollback is not checked yet.

Recovery files (log extracts, simulator output, recovered binary) are kept in the HyOS990
`out/analysis/sbl-recovery-20261213/`.
