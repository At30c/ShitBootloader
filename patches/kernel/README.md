# ShitBootloader kernel patches

The kernel patches the ShitBootloader needs live here, apart from the projects. Each project that
uses the SBL (HyOS990, ShitStockMod) applies this folder to its own kernel tree, after its own
patches, and checks the final `.config` with `scripts/check_kernel.sh`.

| Phase | Patches | Requirements |
|---|---|---|
| 0.1 (safe mode, TWRP, Download, logs) | none | already in the kernel (`requirements.txt`, phase `0.1`) |
| slots (kexec) | kept in each project for now (HyOS990: `patches/kernel/lineage`, kexec and loader patches) | `CONFIG_KEXEC=y` |

Patch format, when there are any: `NNNN-description.patch` (`git format-patch`), applied in numeric
order with `git apply`, with author, origin and license in the header.
