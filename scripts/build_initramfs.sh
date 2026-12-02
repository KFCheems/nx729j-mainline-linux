#!/bin/bash
set -euo pipefail

WORK="${WORK:-$(cd "$(dirname "$0")/.." && pwd)}"
ROOTFS="$WORK/initramfs_root"
OUT_CPIO="$WORK/out/initramfs.cpio.gz"

rm -rf "$ROOTFS"
mkdir -p "$ROOTFS"

echo "=== 1. Extracting Alpine ARM64 minirootfs + extra APKs ==="
tar -xzf "$WORK/alpine/alpine-minirootfs.tar.gz" -C "$ROOTFS"
for apk in "$WORK/alpine/apks/"*.apk; do
    [ -f "$apk" ] || continue
    tar -xzf "$apk" -C "$ROOTFS" --exclude='.PKGINFO' --exclude='.SIGN*' --exclude='.pre-*' --exclude='.post-*' --exclude='.trigger' 2>/dev/null || true
done
mkdir -p "$ROOTFS/etc/dropbear"
# Allow root login with empty password in local USB rescue bring-up initramfs
sed -i 's|^root:[^:]*:|root::|' "$ROOTFS/etc/shadow" 2>/dev/null || true

echo "=== 2. Installing ONLY needed kernel modules (qcom_q6v5_pas + ath12k) ==="
MODSRC="$WORK/mod_install/lib/modules/6.18.66"
MODDST="$ROOTFS/lib/modules/6.18.66"
mkdir -p "$MODDST"
cp -a "$MODSRC"/modules.* "$MODDST/"
# Copy only remoteproc + wireless modules and their dependencies (~3MB instead of 129MB)
python3 - "$MODSRC" "$MODDST" <<'PYEOF'
import os, shutil, sys
src, dst = sys.argv[1], sys.argv[2]
depfile = os.path.join(src, "modules.dep")
deps = {}
for line in open(depfile):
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
    base = os.path.basename(k)
    if base in ("qcom_q6v5_pas.ko", "ath12k.ko", "qcom_q6v5_adsp.ko"):
        add(k)
for rel in sorted(wanted):
    s = os.path.join(src, rel)
    d = os.path.join(dst, rel)
    os.makedirs(os.path.dirname(d), exist_ok=True)
    shutil.copy2(s, d)
print(f"Installed {len(wanted)} modules into initramfs")
PYEOF

echo "=== 3. Installing ADSP/battmgr + WCN7850 Wi-Fi 7 firmware ==="
mkdir -p "$ROOTFS/lib/firmware/qcom/sm8550/nubia/nx729j"
mkdir -p "$ROOTFS/lib/firmware/ath12k/WCN7850/hw2.0"

cp -a "$WORK/firmware/qcom/sm8550/nubia/nx729j/"{adsp.mbn,adsp_dtb.mbn,adspr.jsn,adsps.jsn,adspua.jsn,battmgr.jsn} \
    "$ROOTFS/lib/firmware/qcom/sm8550/nubia/nx729j/"

if [ -d /usr/lib/firmware/ath12k/WCN7850/hw2.0 ]; then
    cp -a /usr/lib/firmware/ath12k/WCN7850/hw2.0/{amss.bin.xz,board-2.bin.xz,m3.bin.xz} \
        "$ROOTFS/lib/firmware/ath12k/WCN7850/hw2.0/" 2>/dev/null || true
fi

echo "=== 4. Installing /init and helper tools ==="
cat > "$ROOTFS/init" <<'INITEOF'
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

# Check if persistent Linux rootfs requested (slot B server mode)
ROOT_DEV=""
for arg in $(cat /proc/cmdline); do
    case "$arg" in
        nx729j_root=*) ROOT_DEV="${arg#nx729j_root=}" ;;
    esac
done

if [ -n "$ROOT_DEV" ]; then
    for i in 1 2 3 4 5 6 7 8 9 10; do
        DEV_PATH=""
        case "$ROOT_DEV" in
            LABEL=*) DEV_PATH=$(blkid -L "${ROOT_DEV#LABEL=}" 2>/dev/null || true) ;;
            UUID=*)  DEV_PATH=$(blkid -U "${ROOT_DEV#UUID=}" 2>/dev/null || true) ;;
            /dev/*)  [ -b "$ROOT_DEV" ] && DEV_PATH="$ROOT_DEV" ;;
        esac
        if [ -n "$DEV_PATH" ] && mount -t ext4 "$DEV_PATH" /mnt/root 2>/dev/null; then
            if [ -x /mnt/root/sbin/init ]; then
                mount --move /dev /mnt/root/dev 2>/dev/null || true
                mount --move /proc /mnt/root/proc 2>/dev/null || true
                mount --move /sys /mnt/root/sys 2>/dev/null || true
                exec switch_root /mnt/root /sbin/init
            fi
            umount /mnt/root 2>/dev/null || true
        fi
        sleep 1
    done
fi

# Bring-up / rescue mode: immediately expose USB Gadget (CDC-ECM Ethernet + CDC-ACM Serial)
setup_usb_gadget() {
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
    echo "NX729J Mainline Linux" > "$G/strings/0x409/product"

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
        if [ -n "$UDC" ]; then
            echo "$UDC" > "$G/UDC"
            break
        fi
        sleep 1
    done

    sleep 1
    ip link set lo up 2>/dev/null || true
    ip addr add 172.16.42.1/24 dev usb0 2>/dev/null || ifconfig usb0 172.16.42.1 netmask 255.255.255.0 up 2>/dev/null || true
    ip link set usb0 up 2>/dev/null || true
}

setup_usb_gadget

# Start local USB shell daemons (dropbear SSH + telnetd + serial ttyGS0)
mkdir -p /etc/dropbear
dropbear -R -B -p 172.16.42.1:22 2>/tmp/dropbear.log || true
/usr/sbin/telnetd -l /bin/sh -b 172.16.42.1 -p 23 2>/tmp/telnetd.log || \
    busybox-extras telnetd -l /bin/sh -b 172.16.42.1 -p 23 2>>/tmp/telnetd.log || true
(
    while true; do
        if [ -c /dev/ttyGS0 ]; then
            setsid /bin/sh </dev/ttyGS0 >/dev/ttyGS0 2>&1 || true
        fi
        sleep 1
    done
) &

# Load ADSP (for pmic_glink + qcom_battmgr bypass charging) and Wi-Fi modules in background
(
    sleep 2
    modprobe qcom_q6v5_pas 2>/tmp/modprobe.log || true
    modprobe ath12k 2>>/tmp/modprobe.log || true
    sleep 3
    # Write bring-up status snapshot
    {
        echo "=== UNAME ==="
        uname -a
        echo "=== CMDLINE ==="
        cat /proc/cmdline
        echo "=== UDC & NET ==="
        ls -la /sys/class/udc 2>/dev/null || true
        ip addr 2>/dev/null || ifconfig -a 2>/dev/null || true
        echo "=== UFS BLOCKS ==="
        ls -la /dev/sd* 2>/dev/null || true
        echo "=== HWMON (FAN) ==="
        for h in /sys/class/hwmon/hwmon*; do
            echo "--- $h: $(cat "$h/name" 2>/dev/null) ---"
            ls -la "$h" 2>/dev/null
        done
        echo "=== REMOTEPROC ==="
        for r in /sys/class/remoteproc/remoteproc*; do
            echo "$r: $(cat "$r/name" 2>/dev/null) = $(cat "$r/state" 2>/dev/null)"
        done
        echo "=== POWER SUPPLY (BYPASS CHARGING) ==="
        for p in /sys/class/power_supply/*; do
            echo "--- $p ---"
            grep . "$p"/* 2>/dev/null | head -n 30
        done
        echo "=== PCI (WCN7850) ==="
        ls -la /sys/bus/pci/devices 2>/dev/null || true
        echo "=== PSTORE ==="
        ls -la /sys/fs/pstore 2>/dev/null || true
    } > /tmp/boot-report.txt 2>&1
) &

# Keep PID 1 alive forever
while true; do
    sleep 60
done
INITEOF
chmod +x "$ROOTFS/init"
cp -a "$ROOTFS/init" "$ROOTFS/nxinit"

# Convenience scripts inside initramfs for live testing fan & bypass charging
cat > "$ROOTFS/usr/local/bin/nx-fan" <<'EOF'
#!/bin/sh
HW=""
for h in /sys/class/hwmon/hwmon*; do
    [ "$(cat "$h/name" 2>/dev/null)" = "pwmfan" ] && HW="$h" && break
done
if [ -z "$HW" ]; then
    echo "pwmfan hwmon not found!"
    exit 1
fi
case "${1:-status}" in
    status)
        echo "hwmon: $HW"
        echo "pwm1:  $(cat "$HW/pwm1" 2>/dev/null)/255"
        echo "rpm:   $(cat "$HW/fan1_input" 2>/dev/null) RPM"
        ;;
    [0-9]*)
        echo "$1" > "$HW/pwm1"
        sleep 1
        echo "Set pwm1=$1 -> RPM=$(cat "$HW/fan1_input" 2>/dev/null)"
        ;;
    *)
        echo "Usage: nx-fan [status | 0..255]"
        ;;
esac
EOF

cat > "$ROOTFS/usr/local/bin/nx-bypass" <<'EOF'
#!/bin/sh
BAT="/sys/class/power_supply/qcom-battmgr-bat"
USB="/sys/class/power_supply/qcom-battmgr-usb"
if [ ! -d "$BAT" ]; then
    echo "qcom-battmgr-bat not ready! Check remoteproc ADSP & dmesg."
    exit 1
fi
case "${1:-status}" in
    on|bypass)
        echo inhibit-charge > "$BAT/charge_behaviour"
        echo "Hardware bypass ENABLED (inhibit-charge)"
        ;;
    off|normal|auto)
        echo auto > "$BAT/charge_behaviour"
        echo "Normal charging ENABLED (auto)"
        ;;
    discharge)
        echo force-discharge > "$BAT/charge_behaviour"
        echo "Force discharge ENABLED (USB input suspended)"
        ;;
    status)
        echo "behaviour: $(cat "$BAT/charge_behaviour" 2>/dev/null)"
        echo "status:    $(cat "$BAT/status" 2>/dev/null)"
        echo "capacity:  $(cat "$BAT/capacity" 2>/dev/null)%"
        echo "batt_uV:   $(cat "$BAT/voltage_now" 2>/dev/null)"
        echo "batt_uA:   $(cat "$BAT/current_now" 2>/dev/null)"
        echo "batt_temp: $(cat "$BAT/temp" 2>/dev/null)"
        echo "usb_on:    $(cat "$USB/online" 2>/dev/null)  usb_uV: $(cat "$USB/voltage_now" 2>/dev/null)  usb_uA: $(cat "$USB/current_now" 2>/dev/null)"
        ;;
    *)
        echo "Usage: nx-bypass [status | on | off | discharge]"
        ;;
esac
EOF
chmod +x "$ROOTFS/usr/local/bin/nx-fan" "$ROOTFS/usr/local/bin/nx-bypass"
[ -f "$WORK/out/rb_bl" ] && cp -a "$WORK/out/rb_bl" "$ROOTFS/usr/local/bin/nx-reboot-bl" && chmod +x "$ROOTFS/usr/local/bin/nx-reboot-bl"

echo "=== 5. Packing initramfs.cpio.gz and initramfs_full.cpio.lz4 ==="
(cd "$ROOTFS" && find . | cpio -o -H newc --quiet | gzip -6 > "$OUT_CPIO")
(cd "$ROOTFS" && find . | cpio -o -H newc --quiet | lz4 -l -6 -f - "$WORK/out/initramfs_full.cpio.lz4")
ls -lh "$OUT_CPIO" "$WORK/out/initramfs_full.cpio.lz4"
