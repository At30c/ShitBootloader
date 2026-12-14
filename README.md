# ShitBootloader (SM)

Second-stage mini bootloader for the Galaxy S20+ (Exynos 990), kept apart from the
[HyOS990](https://github.com/At30c/HyOS990) port. It replaces `/init` in the `boot.img` ramdisk:
Samsung's S-Boot loads `boot.img` as usual and the kernel runs the ShitBootloader (SBL) before
Android.

> The 0.3.0 source in this repository was rebuilt on 14/12/2026 from the session log of the
> original work, after the original working tree was lost. See [RECOVERY.md](RECOVERY.md) for what
> is exact and what was rewritten.

## What it does (version 0.3.0)

1. Shows the menu on screen, in the style of Xiaomi's recovery (MIUI Recovery 5.0), and vibrates
   once: from then on there are 3 s to hold a key (5 s when the touchscreen is found). Tapping a
   button chooses it; the first touch anywhere pauses the countdown ("Paused: tap an option",
   30 s without touches before it boots the system).
2. Copies the previous boot's logs (`/proc/last_kmsg` and pstore) to
   `/cache/shitbootloader/logs/<0-3>/` and appends its own log to `/cache/shitbootloader/sbl.log`.
3. Acts on the key held (at least 0.4 s) or the button tapped:

| Input | Action |
|---|---|
| Volume + / tap "Recovery (TWRP)" | Reboot to recovery (TWRP) |
| Volume − / tap "Download mode" | Reboot to Download mode |
| None (or both) / tap "Boot system" | Continue to Android |

The touchscreen is the first multitouch input device (`sec_touchscreen`, range 0..4095 on both
axes, scaled to the screen as Android does); opening it powers the controller on, and it is closed
before Android's init takes over. The SBL does not need the Power button, and the display is
optional: without it everything else works the same.

Pending firmware requests made by the kernel at boot (vibrator) are served from copies in the
ramdisk (`/lib/firmware`); the ones left are cancelled before a reboot or a kexec, so the kernel
does not wait for the 60 s firmware timeout.

### Failed boots

Each Android start handed over by the SBL leaves `/cache/shitbootloader/boot_pending` with that
boot's `boot_id`. The HyOS990 kernel (patch `0019` of its LineageOS series) copies its log to
CACHE every 30 s until Android confirms the boot, in rotating slots
(`/cache/hyos990-logs/slot-N/`), each with the `boot_id` and `boot=waiting|confirmed|timeout` in
`snapshot.txt`; one more copy is made when Android confirms. On the next start the SBL finds the
slot of the previous boot by its `boot_id`: `confirmed` is a good boot (also when a reset came
later); otherwise it is a failure, with its reason: the panic message (from the pstore record,
erased after it is saved so the next one is always fresh), a timeout of the boot timer, a reboot
before the boot finished, or a stop at about N s (freeze or reset), or "stopped early" when no
slot has that `boot_id`. With a kernel without `0019`, the previous boot counts as confirmed if
`/proc/last_kmsg` has the boot timer message (`boot confirmado`).

From the second failure in a row the SBL asks on screen ("Boot problem: the system did not
finish booting N times"), with the reason on the first line: tap **Recovery (TWRP)**, **Try
booting again** or **Download mode**, or hold Volume + (Recovery) or Volume − (try again). Without
an answer in 15 s it goes to recovery. Recovery and Download start the counter over; "Try booting
again" keeps it, so another failure asks again. In loader mode the rollback below comes first.

### kexec to boot slots on the full kernel (off)

Without loader mode, the kexec to the slot chosen in `misc` (A = `boot`, B = `prism`) only runs
when `/cache/shitbootloader/kexec_enable` exists. A Samsung kernel started by kexec after a full
kernel does not come up (see AGENTS.md, 27-28/11/2026), so the system boots on the same kernel.

## Loader mode (kernel slots with kexec, tested 01/12/2026)

The secure world of the Exynos 990 (TEEGRIS, secure camera, SRPMB) accepts its setup once per
physical boot, so a kernel started by kexec after a full kernel has no keymaster and cannot open an
encrypted `/data`. In loader mode the `boot` partition holds a kernel that never touches the secure
world (HyOS990 `scripts/lineage_kernel.sh --loader`, `configs/kernel/lineage/loader.config`,
kernel patches `0021`/`0022`); the SBL shows the menu and always starts the real kernel of the
chosen slot with kexec:

```bash
# slot image: a normal build of the real kernel
scripts/build.sh --base HyOS990_kernel_y2slte_<date>.zip --out out/build/slot --firmware ...
# boot partition: the loader kernel with the same ramdisk and /sbl/loader
scripts/build.sh --base HyOS990_kernel_y2slte_<date>.zip --out out/build/loader \
    --loader-kernel <HyOS990>/out/kernel/out-lineage/y2slte-loader/Image --firmware ...
```

- The slot images are files on prism (the HyOS990 ext4 `hyos_rescue`): `/hyos990-boot/boot_a.img` and
  `boot_b.img`, with `/cache/shitbootloader/boot_<x>.img` as a fallback. HyOS990 writes them (ROM
  zip, boot-time copy, A/B OTA postinstall; its `scripts/kernel_slot.sh` runs this build).
- The slot follows the AOSP `bootloader_control` in `misc` (the system slot): the SBL spends the try
  of an unconfirmed slot and passes `androidboot.slot_suffix`. A missing image or a refused
  `kexec_load` falls back to the other slot; with neither, Recovery. There is no safe mode on the
  loader kernel.
- `/dev/fb0` stays open through the kexec: the loader kernel stops the DECON DMA and keeps the
  panel on, so the real kernel takes it over as after S-Boot.

### Rollback (02/12/2026; kernel trial tested on the device, slot rollback not yet)

From the 2nd failed boot in a row of the slot it started last (`/cache/shitbootloader/last_slot`),
the loader rolls back before asking (Boot problem):

- **Unconfirmed slot** (an update that does not boot): when the other slot can boot, the failed slot
  is marked unbootable in `bootloader_control` (no tries, not successful), as an AOSP bootloader does
  when the tries run out, and the other slot starts (the previous system and kernel). update_engine
  sees the rollback on that boot.
- **Kernel trial** (a new kernel on a slot that is already confirmed, such as the first install of
  the loader): whoever changes the kernel writes `/cache/shitbootloader/kernel_trial` with
  `slot=_x` and `restore=<file in prism /hyos990-boot>` (a copy of the boot partition before the
  change). The loader writes that file back to the `boot` partition, reads it back, compares every
  byte and reboots: the phone is back to the boot it had. The loader adds `started=1` when it
  first starts that slot; the first confirmed boot after that ends the trial (the file is removed).
- Only when neither applies (a confirmed slot without a trial, or a restore that did not check out)
  does the SBL show Boot problem.
- `/cache/shitbootloader/rollback` keeps what was rolled back and why, for the system to log.
- With HyOS990 kernel patch `0023`, the automatic failure reboots of a kernel started by the loader
  (init fatal, critical services, boot timer) restart normally instead of going to recovery, so the
  loader sees them.
- Test hook: `/cache/shitbootloader/test_fail_boots` with a number N makes the next N kernels started
  by the loader reboot before Android (unconfirmed boots); it ends by itself.

## Requirements

- Unlocked bootloader and `vbmeta` with flags=3 (verification off), as in HyOS990.
- A `boot.img` that already boots, header v2 with 2048-byte pages, no `second` section, gzip or
  legacy LZ4 ramdisk with a regular `/init`, a DTB and a `Sha256Rsa4096` AVB footer (for example
  the HyOS990 kernel ZIP, `HyOS990_kernel_<device>_<date>.zip`).
- Linux x86_64. Dependencies are declared in `scripts/dependencies.sh` (NDK r25c, ExtremeKRNL's
  `mkbootimg`, avbroot 3.37.1, stb_truetype, Roboto and system tools), with SHA-256 checks.

## Build

```bash
scripts/dependencies.sh install        # or SBL_NDK_DIR=<an installed NDK r25c>
scripts/build.sh --base HyOS990_kernel_y2slte_<date>.zip --firmware cs40l25a.wmfw \
    --firmware cs40l20.bin --firmware cs40l25a_exc.bin
```

Outputs in `out/build/`: `ShitBootloader_<model>_<date>.img`, the TWRP ZIP and the SHA-256 sums.
The installer writes only the `boot` partition and refuses another model (`ro.bootloader`). The AVB
footer key is generated in `out/keys/avb.pem` on the first run (not verified with flags=3). The
same base and sources give the same `boot.img`, apart from the AVB signature of each machine's key.

## Integration with the ROMs (HyOS990 and ShitStockMod)

The SBL does not build kernels and does not depend on a ROM. A project applies the patches of
`patches/kernel/` to its own kernel tree, checks the `.config` with
`scripts/check_kernel.sh --config <objects>/.config`, builds its `boot.img` as usual and passes it
through `scripts/build.sh --base boot.img --out <dir>`. HyOS990 does this in its
`scripts/kernel_slot.sh` (repository path in `HYOS_SBL_DIR`, default `../ShitBootloader`), which
builds both the slot image and the loader.

## Going back to the previous boot

Install through TWRP the kernel ZIP used as the base. If the SBL keeps the phone from booting and
TWRP does not open with Volume +, enter TWRP the usual way (Download mode and the cache flash).

## Planned

- Loader mode: an on-device test of the slot rollback with an A/B OTA (HyOS990).
- `androidboot` properties set from the SBL; a second system (Linux dual boot, idea kept).

## Credits and license

- `boot.img` assembly (mkbootimg parameters, `SEANDROIDENFORCE`, header fields and the AVB footer at
  the partition size) based on HyOS990's `scripts/cip_boot_teste.sh`.
- `mkbootimg`: AOSP, binary shipped in ExtremeKRNL/ExtremeXT (fork `At30c/SSM_990v2BYEXTREME`,
  commit `50782bcd`).
- avbroot: Andrew Gunnerson (chenxiaolong), GPL-3.0-only.
- stb_truetype: Sean Barrett (nothings/stb), public domain or MIT.
- Roboto 2.138: Christian Robertson, Google (googlefonts/roboto), Apache-2.0; its license ships in
  the ramdisk (`/sbl/LICENSE-Roboto.txt`) and in the ZIP.
- Android NDK r25c: Google.
- Kexec and boot slot ideas studied from pulpoff's S20 FE U-Boot chain (`pulpoff/vibeos`,
  GPL-2.0-or-later); no code taken.

ShitBootloader code: GPL-3.0-or-later (`LICENSE`).
