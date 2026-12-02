# Nubia RedMagic 8 Pro (`NX729J`) ABL Boot Chain & Bare-Metal ARM64 DTB-Swapper Shim

## The Problem: Why Upstream Mainline DTBs Fail in Nubia SM8550 ABL

Qualcomm SM8550 (`kalama`) Android Boot Loader (ABL) with GKI v4 boot images performs strict proprietary FDT mutations (`UpdateDeviceTree()`) and DTBO overlay merging **before** jumping to the kernel in `boot_b`:

1. **DTBO overlay validation**:
   - Flashing an empty `dtbo_b` or a DTBO using `target-path = "/"` (missing `__fixups__` and `compatible`) causes ABL to abort and fall back to fastboot after ~14 seconds.
   - Re-signing `dtbo_b` with AVB footers using mismatched sizes can cause fastboot/ABL to reject the table.
   - **Fix**: `scripts/build_dtbo_noop.py` generates a raw 16 KB DTBO mirroring all 29 stock board/rev/custom IDs, with a valid `compatible` string and a real `target = <&chosen>` `__fixups__` fragment (`nx729j,dtbo-noop = <1>;`).

2. **Vendor DTB proprietary node expectations**:
   - Replacing the stock DTB inside `vendor_boot_b` directly with an upstream mainline DTB causes Nubia ABL's `UpdateDeviceTree()` to reject the boot because proprietary downstream nodes expected by Nubia's ABL patches do not exist in mainline DTS.

## The Solution: 15.9 KiB Position-Independent ARM64 DTB-Swapper Shim

Instead of hacking downstream Qualcomm nodes into upstream DTS or risking bootloader modifications, we keep **stock DTBs verbatim inside `vendor_boot_b`** (so ABL passes 100% cleanly) and prepend a **15.9 KiB bare-metal ARM64 shim** (`shim/`) directly in front of the uncompressed mainline Linux `Image` inside `boot_b`:

```
+----------------------------+  base + 0x000000
| ARM64 Linux Image Header   |  text_offset=0, total_image_size = 0x200000 + kern_size
| shim/start.S + shim.c      |  ~15.9 KiB, zero .data, zero .bss, zero PAC/SIMD
+----------------------------+  base + 0x040000
| Embedded Mainline DTB      |  sm8550-nubia-nx729j.dtb (~119 KiB)
+----------------------------+  base + 0x100000
| Runtime Merged DTB Buffer  |  Spliced FDT handed to Linux in x0
+----------------------------+  base + 0x200000
| Uncompressed Mainline      |  Linux 6.18.66 ARM64 Image
| Linux Kernel Image         |
+----------------------------+
```

### What `shim` Executes (MMU Off, EL1/EL2)

1. `start.S` saves ABL's registers (`x0` = ABL-patched stock FDT address), resolves its own load address via PC-relative `adr`, sets up a 32 KiB stack inside the reserved shim window, and calls `shim_merge_fdt()`.
2. `shim_merge_fdt()` (compiled with `-ffreestanding -fno-pic -mstrict-align -mgeneral-regs-only -mbranch-protection=none -fno-tree-loop-distribute-patterns`, verified zero `.data`/`.bss`/GOT/PAC):
   - Opens the embedded mainline DTB (`base + 0x040000`) into `base + 0x100000` using upstream `libfdt`.
   - Copies dynamic boot-time properties patched by ABL from `orig_fdt` (`x0`) into the mainline DTB:
     - `/memory` `reg` (exact 8 GB / 12 GB / 16 GB LPDDR5X RAM regions reported by XBL/ABL)
     - `/chosen/linux,initrd-start` & `/chosen/linux,initrd-end` (exact ramdisk load range)
   - Enforces a clean mainline `/chosen/bootargs` (avoiding Android's `fw_devlink.strict=1`, which blocks mainline probing), while preserving ABL's original bootargs under `nx729j,abl-bootargs` for debugging.
   - Packs the merged FDT.
3. `start.S` flushes data cache lines (`dc cvau`), invalidates instruction cache (`ic iallu`), puts the merged DTB pointer (`base + 0x100000`) in `x0`, clears `x1..x3`, and branches directly to the mainline Linux `Image` at `base + 0x200000`.

### Boot Partition Matrix (Slot B)

| Partition | Contents | Notes |
|---|---|---|
| `vbmeta_b`, `vbmeta_system_b` | Stock (`Flags: 2`, verification disabled) | Standard unlocked AVB disable |
| `init_boot_b` | Stock Android `init_boot.img` | Harmless — `rdinit=/nxinit` runs our Alpine initramfs cleanly |
| `dtbo_b` | 16 KB raw no-op DTBO (`build_dtbo_noop.py`) | Matches all 29 stock IDs with real `<&chosen>` `__fixups__` |
| `vendor_boot_b` | Stock DTBs + Alpine LZ4 `switch_root` initramfs + stock `bootconfig` | Satisfies ABL `UpdateDeviceTree()` 100% |
| `boot_b` | Shimmed mainline Linux 6.18.66 `Image` + AVB `NONE` hash footer | Swaps to mainline DTB before kernel entry |
