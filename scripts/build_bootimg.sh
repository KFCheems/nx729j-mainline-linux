#!/bin/bash
set -euo pipefail

WORK="${WORK:-$(cd "$(dirname "$0")/.." && pwd)}"
OUT="$WORK/out"
KIMG_RAW="$OUT/arch/arm64/boot/Image"
KIMG_GZ="$OUT/arch/arm64/boot/Image.gz"
DTB="$OUT/arch/arm64/boot/dts/qcom/sm8550-nubia-nx729j.dtb"
RAMDISK="$OUT/initramfs.cpio.gz"

CMDLINE="${1:-nokaslr clk_ignore_unused pd_ignore_unused console=ttyMSM0,115200n8 loglevel=8}"

echo "=== 1. Building GKI v4 boot_v4.img (uncompressed Image, matching stock boot.img) ==="
mkbootimg \
    --header_version 4 \
    --kernel "$KIMG_RAW" \
    --cmdline "" \
    -o "$OUT/boot_v4.img"

avbtool add_hash_footer \
    --image "$OUT/boot_v4.img" \
    --partition_size 100663296 \
    --partition_name boot \
    --algorithm NONE \
    --rollback_index 0 \
    --prop com.android.build.boot.os_version:13 \
    --prop com.android.build.boot.security_patch:2024-08-01

echo "=== 2. Building GKI v4 vendor_boot_v4.img (mainline DTB + Alpine initramfs + cmdline) ==="
mkbootimg \
    --header_version 4 \
    --pagesize 4096 \
    --base 0x00000000 \
    --kernel_offset 0x00008000 \
    --ramdisk_offset 0x01000000 \
    --tags_offset 0x00000100 \
    --dtb_offset 0x01f00000 \
    --dtb "$DTB" \
    --vendor_cmdline "$CMDLINE" \
    --vendor_ramdisk "$RAMDISK" \
    --vendor_boot "$OUT/vendor_boot_v4.img"

echo "=== 3. Building empty GKI v4 init_boot_empty_v4.img (so Android init doesn't override /init) ==="
TMP_EMPTY=$(mktemp -d)
mkdir -p "$TMP_EMPTY/.nx729j_empty"
(cd "$TMP_EMPTY" && find . | cpio -o -H newc --quiet | gzip -9 > "$OUT/empty_ramdisk.cpio.gz")
rm -rf "$TMP_EMPTY"

mkbootimg \
    --header_version 4 \
    --ramdisk "$OUT/empty_ramdisk.cpio.gz" \
    -o "$OUT/init_boot_empty_v4.img"

avbtool add_hash_footer \
    --image "$OUT/init_boot_empty_v4.img" \
    --partition_size 8388608 \
    --partition_name init_boot \
    --algorithm NONE \
    --rollback_index 0 \
    --prop com.android.build.init_boot.os_version:13 \
    --prop com.android.build.init_boot.security_patch:2024-02-01

echo "=== 4. Building valid empty DTBO (0 entries, prevents Android dtbo overlay) ==="
OUT="$OUT" python3 - <<'EOF'
import os, struct
hdr = struct.pack(">IIIIIIII", 0xd7b7ab1e, 32, 32, 32, 0, 32, 4096, 0)
open(os.path.join(os.environ.get("OUT", "out"), "dtbo_empty.img"), "wb").write(hdr.ljust(4096, b"\x00"))
EOF

ls -lh "$OUT/boot_v4.img" "$OUT/vendor_boot_v4.img" "$OUT/init_boot_empty_v4.img" "$OUT/dtbo_empty.img"
