#!/bin/bash
set -e
modprobe libcomposite 2>/dev/null || true
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config 2>/dev/null || true

G=/sys/kernel/config/usb_gadget/nx729j
if [ ! -d "$G" ]; then
    mkdir -p "$G"
    echo 0x1d6b > "$G/idVendor"
    echo 0x0104 > "$G/idProduct"
    echo 0x0100 > "$G/bcdDevice"
    echo 0x0200 > "$G/bcdUSB"
    mkdir -p "$G/strings/0x409"
    SERIAL=$(tr -d '\0' < /proc/device-tree/serial-number 2>/dev/null || echo "nx729j01")
    echo "$SERIAL" > "$G/strings/0x409/serialnumber"
    echo "Nubia" > "$G/strings/0x409/manufacturer"
    echo "NX729J Debian Linux Server" > "$G/strings/0x409/product"

    mkdir -p "$G/configs/c.1/strings/0x409"
    echo "ECM+ACM" > "$G/configs/c.1/strings/0x409/configuration"
    echo 500 > "$G/configs/c.1/MaxPower"

    mkdir -p "$G/functions/ecm.usb0"
    echo "02:72:9a:00:00:01" > "$G/functions/ecm.usb0/dev_addr"
    echo "02:72:9a:00:00:02" > "$G/functions/ecm.usb0/host_addr"
    ln -sf "$G/functions/ecm.usb0" "$G/configs/c.1/"

    mkdir -p "$G/functions/acm.usb0"
    ln -sf "$G/functions/acm.usb0" "$G/configs/c.1/"
fi

CUR_UDC=$(cat "$G/UDC" 2>/dev/null || true)
if [ -z "$CUR_UDC" ]; then
    for i in $(seq 1 15); do
        UDC=$(ls /sys/class/udc 2>/dev/null | head -n 1)
        if [ -n "$UDC" ]; then
            echo "$UDC" > "$G/UDC"
            break
        fi
        sleep 1
    done
fi

sleep 1
ip addr replace 172.16.42.1/24 dev usb0 2>/dev/null || true
ip link set usb0 up 2>/dev/null || true
