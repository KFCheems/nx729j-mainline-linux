#!/bin/bash
# nx-bt-init.sh: Provision a persistent locally-administered BDADDR for WCN7850
# when hmtnv20.bin leaves the Qualcomm default unconfigured address (00:00:00:00:5A:AD).
set -u

for _ in $(seq 1 30); do
    [ -d /sys/class/bluetooth/hci0 ] && dmesg | grep -q "QCA setup on UART is completed" && break
    sleep 0.5
done
[ -d /sys/class/bluetooth/hci0 ] || exit 0
sleep 1

cur=$(hciconfig hci0 2>/dev/null | awk '/BD Address:/ {print toupper($3)}')
if [ -z "$cur" ] || [ "$cur" = "00:00:00:00:5A:AD" ] || [ "$cur" = "00:00:00:00:00:00" ]; then
    mid=$(cat /etc/machine-id 2>/dev/null || echo "729a000002")
    b3=${mid:0:2}; b4=${mid:2:2}; b5=${mid:4:2}
    mac="02:72:9A:${b3^^}:${b4^^}:${b5^^}"
    echo "[nx-bt-init] Setting WCN7850 public BDADDR -> $mac"
    (sleep 3) | timeout 8 btmgmt --index 0 public-addr "$mac" 2>&1 || true
    # Kernel re-registers hci0 after setting public-addr (~1.5-2.5s)
    sleep 3
fi

for _ in $(seq 1 5); do
    if (sleep 2) | timeout 5 btmgmt --index 0 power on 2>&1 | grep -qiE "powered|Set Powered"; then
        break
    fi
    hciconfig hci0 up 2>/dev/null || true
    sleep 1
done
(sleep 1) | timeout 5 bluetoothctl power on >/dev/null 2>&1 || true
