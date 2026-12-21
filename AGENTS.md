# Rules and record — ShitBootloader (SM)

## Rules

1. Documentation, comments, program messages and commit messages in English. Chat with the user
   only in Brazilian Portuguese (pt-BR).
2. Document every change in the same delivery: this file (record with the reason, files, checks and
   pending items) and the README when usage changes. Do not present a plan as finished work.
3. No Python. Bash scripts in `scripts/`; the SBL code in C in `src/`.
4. Everything downloaded, built or generated goes to `out/` (`SBL_OUT_DIR`), temporary files too.
5. New dependencies only in `scripts/dependencies.sh`, with version, URL and SHA-256.
6. Credit author, origin and license of everything that comes from third parties.
7. Never record passwords or the user's personal data.
8. Commit only when the user asks; messages end with
   `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.
9. Commit and push the work when it is done (the 0.3.0 source was lost because it stayed only in a
   working tree; see RECOVERY.md).

## Context

Separate project from the HyOS990 port, at the user's request (23/11/2026). Motivation: the phone's
Power button is worn (TWRP needs Download mode and a cache flash), logs of failed boots get lost, and
testing new kernels is risky without an automatic way back.

Agreed design:
- Stage kernel = the kernel of the `boot.img` itself; the SBL is the ramdisk `/init` and the original
  init stays at `/init.android`.
- Safe mode: `execve` of the original init on the same kernel.
- TWRP and Download through the reboot reason (`recovery`, `download`), which S-Boot honors.
- Since 01/12/2026, loader mode: a TEE-less loader kernel in `boot` that always kexecs the real
  kernel of the chosen slot (README).
- Rule for state: nothing the SBL needs to start may depend on a partition the recovery wipes; the
  `boot.img` always carries the SBL.

## Record

### 23/11/2026 — Version 0.1 (no kexec)

- `src/sbl.c`, `scripts/dependencies.sh`, `scripts/build.sh`, `installer/update-binary`, README,
  this file, `CLAUDE.md`, `LICENSE` (GPL-3.0) and `.gitignore` created (then in Portuguese).
- Volume + reboots to TWRP, Volume − to Download, nothing continues to Android on the same kernel;
  previous boot logs copied to `/cache/shitbootloader/logs`. Built and checked against the base
  boot.img (same kernel, DTB, command line, header fields 28/44; AVB footer at the partition size).
- Slot state design: tables in `misc` at 768 KB (two 4 KB copies with `SBL1`, sequence and CRC32;
  offset 2048 reserved for the AOSP `bootloader_control`); later replaced by the AOSP
  `bootloader_control` itself in `slots.c`.
- Compatible with HyOS990 and ShitStockMod: `patches/kernel/` and `scripts/check_kernel.sh`;
  reproducible `boot.img` (fixed timestamps, `cpio --renumber-inodes --ignore-devno`).

### 23-24/11/2026 — 0.2.0 (not in the recovered log)

- Menu on screen (`src/display.{c,h}`, fbdev with Roboto and stb_truetype), boot slots and kexec
  (`src/slots.c`), code and documents translated to English, scripts renamed
  (`check_kernel.sh`, `patches/kernel/README.md`, `requirements.txt`), `scripts/slot.sh` and
  `scripts/preview.sh`. Only what later reads show is known (RECOVERY.md).

The entries below, from 24/11 to 02/12/2026, are the text recovered from the session log.

- Watchdog PC (24/11/2026, read from the kexec3 `last_kmsg`, HyOS990
  `out/logs/sbl020-kexec3-20261124/`): the S-Boot "Display PC value" after the `CL0_WDTRESET`
  shows `Core0: 0xFFFFFF800814C224, EL1, NonSecure`; cores 1–7 are off. That is
  `queued_spin_lock_slowpath+0x54` in the System.map of the same Image (43,431,952 bytes,
  no KASLR offset applied). So the new kernel does enable the MMU and runs C code; it spins on a
  spinlock until the watchdog fires, which means the "hangs before any log" hypothesis is wrong:
  it hangs early in `start_kernel` with the console not yet visible. Also seen: the first kernel
  runs at EL1 under a Samsung EL2 (`CPU: All CPU(s) started at EL1`, `exynos_deliver_el2_crash_info`,
  S-Boot `HDM_hyp_init`); the kernel has no `CONFIG_UH`/RKP. Next: find which lock (a lock word
  left set in memory the new kernel reuses, or a lock taken with interrupts off waiting on a
  secondary CPU/EL2 call), e.g. with `earlycon`/`keep_bootcon` on the new command line and a
  copy of the new kernel's log buffer read after the reset. Paused at the user's request.
- ShitBootloader 0.2.1 (24/11/2026, user request: "reboot to recovery from the second failure").
  Every Android start handed over by the SBL (kexec or safe mode) writes
  `/cache/shitbootloader/boot_pending`. On the next start, after saving the logs, the previous
  boot counts as confirmed if `/proc/last_kmsg` has `HyOS990 boot timer: boot confirmado` (printed
  by the HyOS990 kernel when Android sets `sys.boot_completed=1`); otherwise it is a failure, kept
  in `/cache/shitbootloader/boot_failures`. From the 2nd failure in a row, the Android choice
  reboots to recovery and the counter starts over. Recovery/Download starts leave no marker and
  are not judged. Limits: without `/proc/last_kmsg` the boot is not judged; with
  `hyos.boot_timeout=0` (timer off) no boot is ever confirmed. Built on the HyOS990 A/B kernel ZIP:
  `out/build/v021-ab/` (`.img` `d355fd8a…a93a`, `.zip` `a3b952e3…c5`). Not tested on the device.

### 27/11/2026 — kexec on the LineageOS kernel: the old kernel never reaches the purgatory

- Base: the HyOS990 LineageOS base (kernel `lineage-universal9830` with patch `0009`), SBL 0.2.1
  built over the installed boot.img (`out/build/v021-lineage*`, NDK from HyOS990 via
  `SBL_NDK_DIR`). Logs in HyOS990 `out/logs/sbl021-lineage-*-20261127/`.
- The reliable reset evidence is `/proc/reset_summary` (Samsung dump summary: upload cause, core
  PCs, reset history `D26112…` per dump, last kernel log lines). `/proc/last_kmsg` is a ring with
  older boots and misled the first reading; the per-boot dump history is what counts.
- Every test ended in `WATCHDOG RESET`: plain kexec, checkpoint stages 6, 4 and 1, and the purgatory
  PSCI-reset diagnosis. So, unlike ExtremeKRNL on 24/11, the purgatory never runs: the hang is in
  the old kernel. S-Boot reports CPU0 in `queued_spin_lock_slowpath` (LR `_raw_spin_lock`).
- Lowering the console log level to 1 right before the kexec (now always done in `kexec_now()`)
  did not change it.
- HyOS990 patch `0015` (machine_kexec steps printed with `pr_emerg`, which reach the reset
  summary): the old kernel prints steps 1, 3, 4, `Bye!`, 5, 6 (interrupts masked), 7 (no EL2
  soft-restart request) and 8 (identity map installed): the hang is after the call to the physical
  `__cpu_soft_restart`, i.e. with the MMU going off / `arm64_relocate_new_kernel`. The S-Boot PC
  is therefore not the real point of the hang.
- Ruled out: `cpu-reset.{h,S}`, `relocate_kernel.S`, `machine_kexec.c`, `kexec_core.c` and
  `exynos-el3_mon.c` are identical to ExtremeKRNL; no CFI/Samsung CFP; same S2MPU/kernel
  protection config; the EL3 read-only kernel text (0x80160000–0x814d0000) and every static
  reserved-memory region miss the kexec segments (Image 0x83880000, dtb 0x99400000, purgatory
  0x99600000, ramdisk 0x99800000; `secure_camera` ends at 0x99200000).
- The DRAM records (`log_pstore` tail of debug-snapshot, linear map) did not survive the reset;
  only the reset summary's kernel log does. arm64 `ioremap()` refuses that RAM, which is why the
  ExtremeKRNL `0022` trace never wrote anything.
- `previous_boot_confirmed()` now also accepts an orderly reboot (`sec_reboot`) without a panic or
  a kexec in the last boot of `/proc/last_kmsg` (the 2 MiB ring has already
  dropped the boot timer message by the end of a long session), so a normal safe-mode session no longer counts as
  a failure. Built, not yet exercised by a normal reboot.
- Boot partition back to the HyOS990 ROM boot.img (`a44ecf23…adf`). Next ideas: compare the
  EL1/EL2 environment of both kernels at the jump (SCTLR, HCR via EL2, whether the LineageOS
  kernel leaves an SError pending), try kexec with the caches cleaned by set/way, or a trivial
  purgatory placed inside the reboot code page.

### 28/11/2026 — the 27/11 reading corrected; the new kernel's fault found

- The physical PCs of the 27/11 dumps show that kexec works: the purgatory PSCI-reset test stopped
  at the purgatory's `b .` after `hvc` (PC 0x9960000c) and the head.S/setup_arch checkpoints at
  their own loops. PSCI SYSTEM_RESET through `hvc` returns instead of resetting under this
  kernel, so those diagnoses can only "hang", never reset. The new kernel then takes a synchronous
  external abort (ESR 0x96000010) and `die()` spins on `die_lock` (x0) until the watchdog.
- `src/slots.c`: the old kernel's "Kernel code" range (/proc/iomem) goes to the `/memreserve/` map
  of the new device tree, since the EL3 keeps it read-only (`exynos_protect_kernel_text`) across
  kexec. Checked on the host with the device's FDT and `dtc` (no warnings, rest of the tree
  identical); on the device it did not change the fault, kept as a correct reservation.
- New diagnostic stage 240 (`/cache/shitbootloader/kexec_diag`), served by HyOS990 patch `0016`:
  the external abort leaves FAR/ESR/ELR/LR/SP in x0–x4 ("HYOSABRT" in x5) of the reset summary.
  Result: `pmucal_system_init` → `pmucal_rae_write` reading a CMU HCHGEN register (offset 0x840)
  of `pmucal_lpm_init`. HyOS990 patch `0017` skips that sequence on `sbl.kexec=1`; test pending.
- Builds: `out/build/v021-lineage-memreserve/` (ROM boot.img base), `out/build/v021-lineage-0016/`.
- Reference studied: pulpoff's S20 FE chain (S-Boot → `r8s-ubshim.S` → U-Boot → FIT), patches in
  `pulpoff/vibeos` `patches/u-boot-s20` (GPL-2.0-or-later). Ideas worth reusing: the boot counter
  in PMU 0x1586085c that survives resets and INFORM3 recovery/normal values. Plan B: an SBL stage
  in the kernel slot, so the Samsung kernel runs only once.

### 28/11/2026 — 0.3.0: touch, bootloop prompt, kexec off (user request)

- User decisions: A/B boot slots are not needed for now; the SBL is for `androidboot` props (next),
  a smart recovery (this delivery) and a future Linux dual boot. Start with the smart recovery and
  enable the touchscreen.
- `src/sbl.c`: the touchscreen (first device with `ABS_MT_POSITION_X/Y`; `sec_touchscreen`,
  range 0..4095, scaled to the screen) is opened during the menu, rescanned every 0.5 s. A tap on a
  button chooses it; any touch pauses the countdown (30 s); with touch the first window is 5 s
  (3 s was too short to tap, user report). From the 2nd failed boot in a row, `bootloop_prompt()`
  shows "Boot problem" with Recovery, Try booting again and Download (touch or Volume +/−), and
  Recovery after 15 s without an answer. kexec only with `/cache/shitbootloader/kexec_enable`.
- `src/display.{c,h}`: `display_size()` and `display_hit()` (same geometry as the drawing).
- Device (ROM boot.img base, `out/build/v030-touch2/`): the user chose Recovery by touch
  (`touch: option 1 (979, 1417)`); with `boot_failures=2` the prompt appeared and "Try booting
  again" by touch booted HyperOS (`bootloop prompt: touch on option 1`). The boot partition keeps
  this SBL 0.3.0.
- Pending: a sturdier boot confirmation than `/proc/last_kmsg` (an Android-side marker on CACHE),
  `androidboot` props through a kernel node, removal of the kexec diagnostics from the ROM kernel
  (HyOS990 `0015`–`0018`, only with the user's agreement).
- Boot confirmation from CACHE (same day, user design: the kernel watches the boot and keeps 30 s
  dumps in a safe place until it is confirmed): HyOS990 kernel patch `0019` adds `boot_id` and
  `boot=waiting|confirmed|timeout` to each slot of its CACHE log collector, plus a copy when
  Android confirms. `src/sbl.c`: `boot_pending` holds the `boot_id`; `judge_from_cache()` finds
  the previous boot's slot and sets the reason shown on "Boot problem" (panic line from the pstore
  `dmesg-ramoops` record, now erased after it is saved; timeout; reboot before booting; stop at
  about N s; stopped early). Fallback to `/proc/last_kmsg` for kernels without `0019`. Built on
  the HyOS990 kernel ZIP of 28/11 06:48 (`out/build/v030-bootstate/`, ZIP `ee7aac40…`); not
  tested on the device (the user tests at home).

### 01/12/2026 — Loader mode: kexec boot works with a TEE-less loader kernel

- User decision: a minimal kernel in `boot` that never touches the secure world and always kexecs.
- `src/slots.c`: loader mode (`/sbl/loader` in the ramdisk, `sbl_loader()`); slot images are files
  `/sbl_cache/shitbootloader/boot_{a,b}.img` (`open_slot()`); `androidboot.slot_suffix` is passed to
  the real kernel (its HyOS990 `0001` then keeps the slot) and the copied one is dropped.
- `src/sbl.c`: `loader_boot()` (chosen slot, fallback to the other one, Recovery when neither starts),
  skips the kexec_enable switch and the safe mode; `/dev/fb0` is no longer closed before kexec; the
  second kernel's SBL rewrites `boot_pending` with its own `boot_id` (the loader's id never matched the
  real kernel's CACHE slots, so every kexec boot counted as a failure: this was the false failure
  noted above, and the 7th boot went to Recovery).
- `scripts/build.sh --loader-kernel IMAGE`: loader boot.img (that kernel, `/sbl/loader`, no
  `/hyos990.ab`), named `ShitBootloader_loader_<model>_<date>`.
- Device tests (HyOS990 `out/diagnostics/loader-20261201/`): loader panic on an S2MPU fault (UFS
  without FMP, fixed in the loader config); black screen (panel turned off by `decon_shutdown`,
  HyOS990 patch `0021`); real kernel panic on an inherited EINT (HyOS990 `0022`). Final run
  (`out/build/loader10*`): HyperOS boots through loader → kexec → real kernel with TEEGRIS, screen, PIN,
  fingerprint, Wi-Fi, data and camera (user confirmed). The device keeps this setup.
- Pending: durable slot storage (CACHE is wiped by the recovery), OTA install of the new slot's kernel,
  boot time of the loader stage.

### 01/12/2026 — Slot images on prism

- `src/slots.c`: in loader mode the slot images are read from prism (`/hyos990-boot/boot_<a|b>.img`,
  ext4 `hyos_rescue`, mounted read-only at `/sbl_prism` and unmounted before kexec), CACHE as a
  fallback. HyOS990 writes them: ROM zip (slot `_a`), boot-time copy by its vendor rescue module, and
  the A/B OTA postinstall for the new slot (`port/system/Kernel slots for the ShitBootloader`,
  `scripts/kernel_slot.sh`, which also builds the loader through this repository's `build.sh`).
- Device: slot `_a` booted from prism with no CACHE copy (`out/build/loader11`).

### 02/12/2026 — Kernel rollback in loader mode (kernel trial tested on the device, slot rollback pending)

- Request (HyOS990 user): a working kernel rollback before the loader reaches the testers through an
  OTA. User decisions: automatic failures of a kernel started by the loader restart normally (HyOS990
  kernel patch `0023`) so the loader sees them; the loader may write the `boot` partition, with a
  byte-by-byte check.
- `src/slots.c`: `slot_index()`, `slot_roll_back()` (marks the failed slot unbootable, makes the
  other active when it can boot) and `restore_boot_from_prism()` (prism file → `boot`, fsync, read
  back through a new descriptor and compare; plain file names only).
- `src/sbl.c`: `last_slot` written before kexec; `prev_confirmed` from `count_failures()`;
  `loader_rollback()` before Boot problem: the kernel trial of the last slot ends after a confirmed
  boot of the started trial (`started=1`, added by `mark_trial_started()` at the first kexec of that slot:
  the trial is written during a confirmed boot of the old kernel, which must not end it); from `MAX_FAILURES` failed boots, a trial restores the boot partition and reboots, an
  unconfirmed slot rolls back to the other one; Boot problem only when nothing applies.
  `rollback` keeps the note for the system. Test hook `test_fail_boots` (N boots fail on purpose and
  the hook ends by itself).
- README: "Rollback" in the loader mode section.
- Checks: static build with the NDK r25c (`-Wall -Werror`) passes. Device tests pending (planned on
  the HyOS990 maintainer's phone: kernel trial with an identical backup and `test_fail_boots=2`;
  slot rollback with the next A/B OTA and `test_fail_boots=2` before its reboot).
- Device test of the kernel trial (02/12/2026, maintainer's phone, slot `_b`): backups of `boot`
  (19f9676b…) and prism `boot_b.img` (f0b9c1b7…) in `out/diagnostics/rollback-test-20261202/`; new
  `loader.img` (769297fe…) flashed to `boot`, new `boot_slot.img` (b61d3263…) as `boot_b.img`,
  `boot_test.img` = `loader.img`, `kernel_trial` (`slot=_b`, `restore=boot_test.img`) and
  `test_fail_boots=2`. Result in `sbl.log`: "kernel trial of slot _b started", two "simulated failed
  boot" (failures 1, 2), then "restore: …boot_test.img written to boot (61865984 bytes) and checked",
  "rollback: kernel trial of slot _b failed 2 times; boot restored", reboot, kexec of `_b` and a
  normal Android boot. Afterwards: `boot` 769297fe…, `kernel_trial` and `test_fail_boots` gone,
  `boot_failures` 0, `rollback` note present, `sbl.kexec=1`, slot `_b`. The restore was of an
  identical image, so it proves the path (write, check, reboot), not recovery from a broken kernel.

### 14/12/2026 — 0.3.0 source rebuilt from the session log (user request)

- The 0.3.0 working tree (old Ubuntu PC) was never committed and was lost; HyOS990 needs this
  repository with loader mode to build its images (`scripts/kernel_slot.sh`).
- Rebuilt from the Claude Code session log by replaying every logged read and edit; details, the
  exact and rewritten parts and the validation are in [RECOVERY.md](RECOVERY.md). Exact:
  `src/slots.c`, `src/slots.h`, `src/display.h`, `scripts/build.sh`, 1,225 of 1,380 lines of
  `src/sbl.c`. Rewritten: the rest of `sbl.c` (log, vibrator and firmware helpers), most of
  `src/display.c`, `scripts/dependencies.sh` (stb_truetype pinned to `21866938`, v1.28; Roboto
  2.138 `roboto-unhinted.zip`, the same file as in the 0.3.0 image), the installer, the kernel
  check script, the kernel patch notes and these documents. Lost: `scripts/slot.sh`,
  `scripts/preview.sh`.
- Checks: `-Wall -Werror` static build with the NDK r25c passes; every string of the 0.3.0 binary
  recovered from the HyOS990 loader image is in the rebuilt one (only the embedded stb build path
  differs). Not tested on the device.
- Device test of the rebuilt loader (14/12/2026, maintainer's phone, HyOS990 0.2.9, slot `_b`): the
  installed 06/12 `loader.img` (`e4248510…`) with only `/init` replaced by the rebuilt SBL
  (`loader-sbl-rebuilt.img`, `5288259a…`, HyOS990 `out/diagnostics/sbl-rebuilt-test-20261214/`),
  written to `boot` and read back; backup in prism `boot_sbltest_prev.img` and a `kernel_trial`
  (`slot=_b`, `restore=boot_sbltest_prev.img`). First boot: "ShitBootloader 0.3.0 started", display
  1440x3200, volume keys and touchscreen found, choice android after the 5 s window, previous boot
  judged confirmed, kexec of `_b`, "kernel trial of slot _b started", HyperOS booted (~70 s). Second
  boot: "kernel trial of slot _b passed (confirmed boot)", trial file removed, HyperOS booted. The
  boot partition keeps the rebuilt loader. The user checked the menu on screen: it looks right (most
  of `display.c` was rewritten). Not checked yet: the Boot problem prompt and the rollback paths with
  the rebuilt code.
- Boot problem with the rebuilt loader (14/12/2026, same phone): `test_fail_boots=2`, no kernel
  trial. Two kexec boots of `_b` rebooted on purpose ("simulated failed boot"); the loader counted
  them ("failed boots in a row: 1", then 2, from `boot=waiting` in the kernel log slots), logged
  "rollback: slot _b is confirmed; nothing to roll back" and showed Boot problem; the user tapped
  Try booting again ("bootloop prompt: touch on option 1", ~10 s), the kexec followed and HyperOS
  booted; the hook removed itself. Not checked yet: the Recovery and Download choices and the slot
  rollback with an A/B OTA.
- 0.3.1 (17/12/2026): one-shot test kernel for the HyAndSSM 6.18 work. When
  `/cache/shitbootloader/test_boot.img` exists, the loader renames it to `test_boot.img.used`
  (directory fsync), shows "Booting test kernel..." and kexecs it with the device tree from its own
  boot.img v2 dtb section (refused without one) and `sbl.test=1` on the command line. No slot
  state, failure counter, kexec marker or kernel trial is written, so the next start is a normal
  one whatever the test kernel does. `kexec_slot` became `kexec_fd` (shared) with `kexec_slot` and
  `kexec_test_image` on top; `image_dtb` reads the dtb section. Built for the S20+ LTE on the exact
  loader kernel of the HyOS990 0028 loader (kernel bytes identical): HyOS990
  `out/diagnostics/sbl-0.3.1/loader-0.3.1.img` (af862dd6...).
- 0.3.1 on the device (17/12/2026, owner present): written to `boot` of the y2slte (the 0028 loader backup stays
  on prism as `boot_loader_0028.img`). Six 6.18 test images ran through it: each was renamed, kexec'd once with its
  own dtb, and the next start went back to HyperOS normally (watchdog resets, a panic restart and one forced
  restart after a hang). Normal boots (slot `_a`, kexec, Android) are unchanged. The 6.18 reached userspace on the
  sixth run (see HyAndSSM-Kernel AGENTS). Seen: the 6.18 did not find the ramdisk passed with the test image
  (rdinit=/init missing); its /init was built into the Image instead. Not investigated yet.
- 0.3.2 (17/12/2026): `fdt_with_chosen` writes bootargs and linux,initrd-start/end right after the /chosen
  BEGIN_NODE instead of before its END_NODE. In a flattened tree a node's properties come before its subnodes and
  Linux ignores a property after one; the Samsung /chosen has no subnode, but the HyAndSSM 6.18 one has a
  simple-framebuffer, so the 6.18 saw no initrd and not the loader's command line. Host test (the function built
  with gcc against both trees): the 6.18 tree gets the three properties first; the Samsung tree
  (/sys/firmware/fdt) gives the same content as 0.3.1 (sorted dtc output identical). Built with HyOS990's NDK
  r25c (`SBL_NDK_DIR`) on the 0028 loader kernel: HyOS990 `out/diagnostics/sbl-0.3.2/loader/` (fe11ff99...).
  On the device the same day (0.3.1 kept on prism as `boot_loader_0.3.1.img`): the 6.18 test image showed the
  initrd in /chosen, "Unpacking initramfs..." and the file only the loader's ramdisk carries; the normal boot to
  HyperOS is unchanged.
- 0.3.3 (17/12/2026, on the device, not committed yet): before a one-shot test kernel the loader writes `Y` to
  `/sys/module/decon/parameters/kexec_keep_config` (HyOS990 lineage patch 0029, loader kernel only), so the DECON is
  stopped without its software reset and keeps its output, DSIM interface and DSC set-up for the test kernel.
  Built on the 0029 loader kernel: HyOS990 `out/diagnostics/sbl-0.3.3/loader/` (44013a79...); 0.3.2 kept on prism as
  `boot_loader_0.3.2.img`. Seen working: "DECON configuration kept for the test kernel" and the 6.18 read the kept
  configuration. Normal boots unchanged.

## Galaxy M21s / F41 (SM-F415F), stage 1 image (21/12/2026)

`scripts/build.sh --model F415F` on the HyOS990 boot.img of the M21s builds without source changes (same boot.img layout as the S20+;
fbdev 1080x2340, two pages, `timed_output` vibrator that loads no firmware). It is a normal, non-loader build: menu, recovery, Download,
logs and failed boot counter, Android on the same kernel, no kexec. Flashed on 21/12/2026 (below). Do not create `kexec_enable` on this
phone: `KERNEL_LIMIT` in slots.c is still the S20+ one, and the 9611 has `el2_code` at 0x87000000. The missing `--firmware` warning now names
the S20+. Survey and next stages: HyOS990 `devices/f41/AGENTS.md`.

First boots on the M21s (21/12/2026): 0.3.3 opened the framebuffer (1080x2340), found the volume keys and the touchscreen, waited 5 s and
started Android. Every confirmed boot was counted as a failure, though: the HyOS990 log collector made its first copy, and its CACHE mount,
during the menu; the mount was lost with the SBL /dev and SELinux refused a new one, so boot=confirmed was never written.
**0.3.4** holds the collector with a plain file at its mount point until Android's init mounts /dev (non-kexec start only). Checked on
the device: slot-3 of hyos990-logs has motivo=boot-confirmed, boot=confirmed. Not run on the S20+.
**0.3.5**: the owner saw the menu only after the 5 s. The dpu20 driver (Exynos 9610/9611) does not set up the DECON window in
`decon_pan_display` and the DECON had hibernated before the first frame; on that SoC (device tree model with "Exynos961") the SBL now shows each
frame with FBIOPUT_VSCREENINFO. Confirmed by the owner: the menu shows during the countdown. The previous boot is judged confirmed, counter 0.
**0.3.6**: the selection was orange: the driver reports BGRA offsets but scans out ABGR, so red and blue are swapped for the
drawing on that SoC. Flashed and confirmed by the owner: colors, pause by
touch, tap on "Boot system", Volume + (recovery) and Volume - (Download). Vibration is not felt (60 ms pulse); left out by the owner. HyOS990
packages for this phone include the menu (`BOOTLOADER_MENU=yes` in its device.conf). The S20+ keeps FBIOPAN_DISPLAY and its offsets.
