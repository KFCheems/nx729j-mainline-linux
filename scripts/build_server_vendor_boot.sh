#!/bin/bash
set -euo pipefail

WORK="${WORK:-$(cd "$(dirname "$0")/.." && pwd)}"
ROOTFS="$WORK/initramfs_server_v6"
OUT="$WORK/out"
MODSRC="$OUT/modules_stage/lib/modules/6.18.66"

rm -rf "$ROOTFS"
mkdir -p "$ROOTFS"

echo "=== 1. Extracting Alpine ARM64 minirootfs + apks + e2fsprogs ==="
tar -xzf "$WORK/alpine/alpine-minirootfs.tar.gz" -C "$ROOTFS"
for apk in "$WORK/alpine/apks/"*.apk "$WORK/alpine/e2fs_apks/"*.apk; do
    [ -f "$apk" ] || continue
    tar -xzf "$apk" -C "$ROOTFS" --exclude='.PKGINFO' --exclude='.SIGN*' --exclude='.pre-*' --exclude='.post-*' --exclude='.trigger' 2>/dev/null || true
done
sed -i 's|^root:[^:]*:|root::|' "$ROOTFS/etc/shadow" 2>/dev/null || true

echo "=== 2. Installing v6 kernel modules (qcom_q6v5_pas + ath12k) ==="
MODDST="$ROOTFS/lib/modules/6.18.66"
mkdir -p "$MODDST"
cp -a "$MODSRC"/modules.* "$MODDST/"
python3 - "$MODSRC" "$MODDST" <<'PYEOF'
import os, shutil, sys
src, dst = sys.argv[1], sys.argv[2]
deps = {}
for line in open(os.path.join(src, "modules.dep")):
    if ":" not in line: continue
    k, v = line.strip().split(":", 1)
    deps[k] = v.split()
wanted = set()
def add(mod):
    if mod in wanted: return
    wanted.add(mod)
    for d in deps.get(mod, []):
        add(d)
for k in deps:
    if os.path.basename(k) in ("qcom_q6v5_pas.ko", "ath12k.ko", "qcom_q6v5_adsp.ko"):
        add(k)
for rel in sorted(wanted):
    s = os.path.join(src, rel)
    d = os.path.join(dst, rel)
    os.makedirs(os.path.dirname(d), exist_ok=True)
    shutil.copy2(s, d)
print(f"Installed {len(wanted)} modules into server initramfs")
PYEOF

echo "=== 3. Installing ADSP + WCN7850 + regulatory.db firmware ==="
mkdir -p "$ROOTFS/lib/firmware/qcom/sm8550/nubia/nx729j"
mkdir -p "$ROOTFS/lib/firmware/ath12k/WCN7850/hw2.0"
cp -a "$WORK/firmware/qcom/sm8550/nubia/nx729j/"{adsp.mbn,adsp_dtb.mbn,adspr.jsn,adsps.jsn,adspua.jsn,battmgr.jsn} \
    "$ROOTFS/lib/firmware/qcom/sm8550/nubia/nx729j/"
cp -a /usr/lib/firmware/ath12k/WCN7850/hw2.0/{amss.bin.xz,board-2.bin.xz,m3.bin.xz} \
    "$ROOTFS/lib/firmware/ath12k/WCN7850/hw2.0/" 2>/dev/null || true
cp -a /usr/lib/firmware/regulatory.db /usr/lib/firmware/regulatory.db.p7s \
    "$ROOTFS/lib/firmware/" 2>/dev/null || true

echo "=== 4. Installing /nxinit (switch_root + USB Gadget rescue fallback) ==="
mkdir -p "$ROOTFS/usr/local/bin"
cp -a "$OUT/rb_bl" "$ROOTFS/usr/local/bin/nx-reboot-bl"
chmod +x "$ROOTFS/usr/local/bin/nx-reboot-bl"

cat > "$ROOTFS/nxinit" <<'INITEOF'
#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts /run /tmp /sys/kernel/config /sys/fs/pstore /mnt/root
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp
mount -t configfs none /sys/kernel/config 2>/dev/null || true
mount -t pstore pstore /sys/fs/pstore 2>/dev/null || true

RESCUE=0
ROOT_SPEC="LABEL=nx729j-root"
for arg in $(cat /proc/cmdline); do
    case "$arg" in
        nx729j_rescue=1) RESCUE=1 ;;
        nx729j_root=*)   ROOT_SPEC="${arg#nx729j_root=}" ;;
    esac
done

if [ "$RESCUE" -eq 0 ]; then
    for i in 1 2 3 4 5 6; do
        DEV_PATH=""
        case "$ROOT_SPEC" in
            LABEL=*)
                LBL="${ROOT_SPEC#LABEL=}"
                DEV_PATH=$(blkid 2>/dev/null | grep "LABEL=\"$LBL\"" | head -n 1 | cut -d: -f1)
                ;;
            /dev/*)
                [ -b "$ROOT_SPEC" ] && DEV_PATH="$ROOT_SPEC"
                ;;
        esac
        if [ -n "$DEV_PATH" ] && [ -b "$DEV_PATH" ]; then
            if mount -t ext4 -o rw,noatime "$DEV_PATH" /mnt/root 2>/dev/null; then
                INIT_BIN=""
                [ -x /mnt/root/sbin/init ] && INIT_BIN="/sbin/init"
                [ -z "$INIT_BIN" ] && [ -x /mnt/root/lib/systemd/systemd ] && INIT_BIN="/lib/systemd/systemd"
                if [ -f /mnt/root/etc/nx729j-boot-ready ] && [ -n "$INIT_BIN" ]; then
                    echo "[nxinit] Switching root to $DEV_PATH ($INIT_BIN)..." > /dev/kmsg
                    umount /sys/fs/pstore 2>/dev/null || true
                    umount /sys/kernel/config 2>/dev/null || true
                    umount /dev/pts 2>/dev/null || true
                    umount /run 2>/dev/null || true
                    umount /tmp 2>/dev/null || true
                    mount --move /dev /mnt/root/dev
                    mount --move /proc /mnt/root/proc
                    mount --move /sys /mnt/root/sys
                    exec switch_root /mnt/root "$INIT_BIN"
                fi
                umount /mnt/root 2>/dev/null || true
                break
            fi
        fi
        sleep 1
    done
fi

echo "[nxinit] Entering Alpine USB Gadget rescue/installer shell (172.16.42.1:23)..." > /dev/kmsg

# Bring up USB Gadget (CDC-ECM Ethernet + CDC-ACM Serial)
G=/sys/kernel/config/usb_gadget/nx729j
mkdir -p "$G"
echo 0x1d6b > "$G/idVendor"
echo 0x0104 > "$G/idProduct"
echo 0x0100 > "$G/bcdDevice"
echo 0x0200 > "$G/bcdUSB"
mkdir -p "$G/strings/0x409"
SERIAL=$(tr -d '\0' < /proc/device-tree/serial-number 2>/dev/null || echo "nx729j01")
echo "$SERIAL" > "$G/strings/0x409/serialnumber"
echo "Nubia" > "$G/strings/0x409/manufacturer"
echo "NX729J Rescue Linux" > "$G/strings/0x409/product"
mkdir -p "$G/configs/c.1/strings/0x409"
echo "ECM+ACM" > "$G/configs/c.1/strings/0x409/configuration"
echo 500 > "$G/configs/c.1/MaxPower"
mkdir -p "$G/functions/ecm.usb0"
echo "02:72:9a:00:00:01" > "$G/functions/ecm.usb0/dev_addr"
echo "02:72:9a:00:00:02" > "$G/functions/ecm.usb0/host_addr"
ln -sf "$G/functions/ecm.usb0" "$G/configs/c.1/"
mkdir -p "$G/functions/acm.usb0"
ln -sf "$G/functions/acm.usb0" "$G/configs/c.1/"

for i in 1 2 3 4 5 6 7 8 9 10; do
    UDC=$(ls /sys/class/udc 2>/dev/null | head -n 1)
    [ -n "$UDC" ] && echo "$UDC" > "$G/UDC" && break
    sleep 1
done

sleep 1
ip link set lo up 2>/dev/null || true
ip addr add 172.16.42.1/24 dev usb0 2>/dev/null || ifconfig usb0 172.16.42.1 netmask 255.255.255.0 up 2>/dev/null || true
ip link set usb0 up 2>/dev/null || true

/usr/sbin/telnetd -l /bin/sh -b 172.16.42.1 -p 23 2>/tmp/telnetd.log || \
    busybox-extras telnetd -l /bin/sh -b 172.16.42.1 -p 23 2>>/tmp/telnetd.log || true

(
    while true; do
        [ -c /dev/ttyGS0 ] && setsid /bin/sh </dev/ttyGS0 >/dev/ttyGS0 2>&1 || true
        sleep 1
    done
) &

(
    sleep 2
    modprobe qcom_q6v5_pas 2>/tmp/modprobe.log || true
    modprobe ath12k 2>>/tmp/modprobe.log || true
) &

while true; do sleep 60; done
INITEOF
chmod +x "$ROOTFS/nxinit"
cp -a "$ROOTFS/nxinit" "$ROOTFS/init"

echo "=== 5. Packing LZ4 legacy initramfs + vendor_boot_server_v6.img ==="
(cd "$ROOTFS" && find . | cpio -o -H newc --quiet | lz4 -l -9 -c > "$OUT/initramfs_server_v6.cpio.lz4")
ls -lh "$OUT/initramfs_server_v6.cpio.lz4"

mkbootimg \
    --header_version 4 \
    --pagesize 4096 \
    --base 0x00000000 \
    --kernel_offset 0x00008000 \
    --ramdisk_offset 0x01000000 \
    --tags_offset 0x00000100 \
    --dtb_offset 0x01f00000 \
    --dtb "$OUT/stock_all_dtbs.dtb" \
    --vendor_cmdline "rdinit=/nxinit nokaslr panic=0 clk_ignore_unused pd_ignore_unused bootconfig loglevel=7" \
    --vendor_ramdisk "$OUT/initramfs_server_v6.cpio.lz4" \
    --vendor_bootconfig "$OUT/bootconfig.txt" \
    --vendor_boot "$OUT/vendor_boot_server_v6.img"

ls -lh "$OUT/vendor_boot_server_v6.img"
