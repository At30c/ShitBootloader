# Instructions for Claude — ShitBootloader (SM)

Read [AGENTS.md](AGENTS.md) in full before working: rules, design and record.

Summary: second-stage mini bootloader for the Galaxy S20+, the `/init` of the `boot.img` ramdisk.
Version 0.3.0: menu on screen with touch, TWRP/Download/Android, previous boot logs, failed boot
detection with a "Boot problem" prompt, and loader mode (a TEE-less loader kernel that kexecs the
real kernel of the A/B slot, slot images on prism, kernel trial and slot rollback). HyOS990 builds
its `loader.img` and slot images through `scripts/build.sh`. The source was rebuilt on 14/12/2026
from the session log after the working tree was lost (RECOVERY.md).

Chat with the user only in Brazilian Portuguese; code, docs and commits in English. No Python.
Everything generated goes to `out/`. Commit and push finished work when the user asks.
