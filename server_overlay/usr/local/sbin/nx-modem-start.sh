#!/bin/bash
# nx-modem-start.sh: Ordered Qualcomm SM8550 subsystem bring-up
# Ensures rmtfs + tqftpserv + pd-mapper are UP BEFORE MPSS/IPA/ModemManager start!
set -u

log() { echo "[nx-modem-start] $*"; }

# Ensure Qualcomm firmware/EFS symlinks exist for rmtfs (/dev/disk/by-partlabel)
udevadm settle --timeout=5 2>/dev/null || true

# Start core QCOM userspace daemons first so MPSS can fetch EFS/carrier configs immediately
for svc in qrtr-ns rmtfs tqftpserv pd-mapper; do
    systemctl start "${svc}.service" 2>/dev/null || true
done
sleep 1

# Load kernel modules cleanly (non-fatal per subsystem)
for mod in qcom_q6v5_pas ath12k ipa rmnet hci_uart btqca msm; do
    modprobe "$mod" 2>/dev/null || log "note: modprobe $mod returned $?"
done

# Ensure MPSS remoteproc is started if present and offline
for rp in /sys/class/remoteproc/remoteproc*; do
    [ -d "$rp" ] || continue
    name=$(cat "$rp/name" 2>/dev/null || true)
    state=$(cat "$rp/state" 2>/dev/null || true)
    log "remoteproc $(basename "$rp"): name=$name state=$state"
    if [ "$state" = "offline" ]; then
        echo start > "$rp/state" 2>/dev/null || true
    fi
done

# Kick ModemManager, bluetooth & BT BDADDR init asynchronously (avoid Before= deadlock)
systemctl start --no-block ModemManager.service 2>/dev/null || true
systemctl start --no-block bluetooth.service 2>/dev/null || true
systemctl start --no-block nx-bt-init.service 2>/dev/null || true
log "Subsystem bring-up complete"
