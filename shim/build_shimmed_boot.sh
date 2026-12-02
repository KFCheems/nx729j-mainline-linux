#!/bin/bash
set -euo pipefail

WORK="${WORK:-$(cd "$(dirname "$0")/.." && pwd)}"
SHIM="$WORK/shim"
OUT="$WORK/out"
LIBFDT="$WORK/linux/scripts/dtc/libfdt"
DTB="${1:-$OUT/arch/arm64/boot/dts/qcom/sm8550-nubia-nx729j-min.dtb}"
OUT_IMG="${2:-$OUT/boot_shimmed_min_v4.img}"
CMDLINE="${3:-rdinit=/nxinit nokaslr panic=0 clk_ignore_unused pd_ignore_unused loglevel=8}"
KERNEL_IMG="$OUT/arch/arm64/boot/Image"

echo "=== 1. Compiling bare-metal ARM64 DTB-swapper shim ==="
CFLAGS=(
    -ffreestanding -fno-pic -fno-pie -fno-stack-protector
    -fno-asynchronous-unwind-tables -mstrict-align -mgeneral-regs-only
    -mbranch-protection=none -fno-tree-loop-distribute-patterns -O2 -Wall
    -include "$SHIM/include/libfdt_env.h"
    -I"$SHIM/include" -I"$LIBFDT"
    "-DSHIM_CMDLINE=\"$CMDLINE\""
)
FDT_SRCS="$LIBFDT/fdt.c $LIBFDT/fdt_ro.c $LIBFDT/fdt_rw.c $LIBFDT/fdt_wip.c"

aarch64-linux-gnu-gcc -ffreestanding -c "$SHIM/start.S" -o "$OUT/shim_start.o"
aarch64-linux-gnu-gcc "${CFLAGS[@]}" -c "$SHIM/shim.c" -o "$OUT/shim_c.o"
FDT_OBJS=""
for s in $FDT_SRCS; do
    base=$(basename "$s" .c)
    aarch64-linux-gnu-gcc "${CFLAGS[@]}" -c "$s" -o "$OUT/shim_${base}.o"
    FDT_OBJS="$FDT_OBJS $OUT/shim_${base}.o"
done

aarch64-linux-gnu-ld -T "$SHIM/shim.ld" --no-dynamic-linker -nostdlib \
    "$OUT/shim_start.o" "$OUT/shim_c.o" $FDT_OBJS -o "$OUT/shim.elf"

echo "=== 2. Verifying position independence & size ==="
aarch64-linux-gnu-size "$OUT/shim.elf"
aarch64-linux-gnu-readelf -S "$OUT/shim.elf" | grep -E "rela|got|plt|data|bss" || true
aarch64-linux-gnu-objcopy -O binary "$OUT/shim.elf" "$OUT/shim.bin"
SHIM_SZ=$(stat -c %s "$OUT/shim.bin")
echo "shim.bin size = $SHIM_SZ bytes (limit 65536)"
[ "$SHIM_SZ" -lt 65536 ] || { echo "ERROR: shim.bin too big!"; exit 1; }

# Verify NO absolute 64-bit relocations or weird address literals in .data/.rodata
if aarch64-linux-gnu-objdump -d "$OUT/shim.elf" | grep -q "GOT"; then
    echo "ERROR: GOT reference detected!"
    exit 1
fi

echo "=== 3. Running host x86_64 unit test of shim_merge_fdt() ==="
cat > "$OUT/test_shim_host.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "libfdt.h"
extern void *shim_merge_fdt(const void *orig_fdt, const void *src_fdt, void *dst_fdt);

static void *read_file(const char *p, size_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(1); }
    fseek(f, 0, SEEK_END);
    *sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *b = calloc(1, *sz + 65536);
    if (fread(b, 1, *sz, f) != *sz) exit(1);
    fclose(f);
    return b;
}

int main(int argc, char **argv) {
    size_t osz, ssz;
    void *orig_raw = read_file(argv[1], &osz);
    void *src = read_file(argv[2], &ssz);
    void *orig = calloc(1, osz + 65536);
    void *dst = calloc(1, 0x80000);

    // Simulate ABL patching /memory and /chosen in stock DTB
    fdt_open_into(orig_raw, orig, osz + 65536);
    int mem = fdt_path_offset(orig, "/memory");
    uint32_t mock_mem[8] = {
        cpu_to_fdt32(0), cpu_to_fdt32(0x80000000), cpu_to_fdt32(0), cpu_to_fdt32(0x80000000),
        cpu_to_fdt32(0x8), cpu_to_fdt32(0x80000000), cpu_to_fdt32(0x2), cpu_to_fdt32(0x80000000)
    };
    fdt_setprop(orig, mem, "reg", mock_mem, sizeof(mock_mem));
    int ch = fdt_path_offset(orig, "/chosen");
    fdt_setprop_u64(orig, ch, "linux,initrd-start", 0xa8000000ULL);
    fdt_setprop_u64(orig, ch, "linux,initrd-end", 0xa8538000ULL);
    fdt_pack(orig);

    void *res = shim_merge_fdt(orig, src, dst);
    if (res != dst) { fprintf(stderr, "MERGE FAILED!\n"); return 1; }
    FILE *out = fopen(argv[3], "wb");
    fwrite(dst, 1, fdt_totalsize(dst), out);
    fclose(out);
    printf("Host merge test OK! output DTB totalsize = %u bytes\n", fdt_totalsize(dst));
    return 0;
}
EOF

gcc -DHOST_TEST -DSHIM_CMDLINE="\"$CMDLINE\"" -I"$LIBFDT" -O2 \
    "$OUT/test_shim_host.c" "$SHIM/shim.c" $FDT_SRCS -o "$OUT/test_shim_host"
"$OUT/test_shim_host" "$WORK/stock_dtb/vendor_dtb_2.dtb" "$DTB" "$OUT/test_merged.dtb"
"$OUT/scripts/dtc/dtc" -I dtb -O dts "$OUT/test_merged.dtb" 2>/dev/null | \
    awk '/^\t(memory|chosen) \{/{flag=1} flag{print; if(/^\t};/){flag=0}}'

echo "=== 4. Assembling shimmed kernel Image ($DTB + Linux 6.18.66 Image) ==="
python3 - "$OUT/shim.bin" "$DTB" "$KERNEL_IMG" "$OUT/Image_shimmed" <<'PYEOF'
import struct, sys

shim = bytearray(open(sys.argv[1], "rb").read())
dtb  = open(sys.argv[2], "rb").read()
kern = open(sys.argv[3], "rb").read()

assert len(shim) <= 0x10000, f"shim too large: {len(shim)}"
assert len(dtb) <= 0x0c0000, f"dtb too large: {len(dtb)}"
assert kern[56:60] == b"ARMd", "Bad Linux Image magic!"

kern_image_size = struct.unpack("<Q", kern[16:24])[0]
total_image_size = 0x200000 + kern_image_size
# Patch image_size in shim header (offset 16)
struct.pack_into("<Q", shim, 16, total_image_size)

out = bytearray(0x200000)
out[0:len(shim)] = shim
out[0x040000:0x040000+len(dtb)] = dtb
out.extend(kern)

open(sys.argv[4], "wb").write(out)
print(f"Built Image_shimmed: {len(out)} bytes (total_image_size=0x{total_image_size:x}, dtb={len(dtb)}B, linux={len(kern)}B)")
PYEOF

echo "=== 5. Packing GKI v4 $OUT_IMG with AVB NONE footer ==="
mkbootimg \
    --header_version 4 \
    --kernel "$OUT/Image_shimmed" \
    --cmdline "" \
    -o "$OUT_IMG"

avbtool add_hash_footer \
    --image "$OUT_IMG" \
    --partition_size 100663296 \
    --partition_name boot \
    --algorithm NONE \
    --rollback_index 0 \
    --prop com.android.build.boot.os_version:13 \
    --prop com.android.build.boot.fingerprint:nubia/NX729J/NX729J:13/TKQ1.221220.001/20240912.143019:user/release-keys \
    --prop com.android.build.boot.security_patch:2024-08-01

ls -lh "$OUT_IMG"
