#!/usr/bin/env bash
# Build & install patched 81voltd 1.2.0 on Debian 13 (Trixie) ARM64 for SM8550 5G IMS / SMS over IMS.
#
# Why not Debian Trixie's packaged 81voltd 1.0.0-1?
#   1. Upstream 1.0.0 does not pass 3GPP profile_id or apn-type=ims to ModemManager,
#      causing QMI WDS "call-already-present" collisions when a data bearer is active.
#   2. The stock systemd unit sets PrivateNetwork=yes, which breaks socket(AF_QIPCRTR)
#      on mainline Linux 6.18+ with EAFNOSUPPORT.
set -euo pipefail

SRC_DIR="${1:-/tmp/81voltd}"

sudo DEBIAN_FRONTEND=noninteractive apt-get update
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y \
  81voltd git gcc meson ninja-build pkg-config \
  libmm-glib-dev libqmi-glib-dev libqrtr-dev

rm -rf "$SRC_DIR"
git clone --depth 1 https://salsa.debian.org/DebianOnMobile-team/81voltd.git "$SRC_DIR"
cd "$SRC_DIR"

python3 - << 'PYEOF'
p = "qvd-modem.c"
s = open(p, "r", encoding="utf-8").read()
needle = "if (profile_idx_3gpp != 0xffff)\n\t\t\tmm_bearer_properties_set_profile_id(props, profile_idx_3gpp);"
add = needle + (
    "\n\t\tmm_bearer_properties_set_allow_roaming(props, TRUE);"
    "\n\t\tif (g_ascii_strcasecmp(apn, \"ims\") == 0)"
    "\n\t\t\tmm_bearer_properties_set_apn_type(props, MM_BEARER_APN_TYPE_IMS);"
)
assert needle in s, "Expected profile_idx_3gpp snippet not found in qvd-modem.c"
if "MM_BEARER_APN_TYPE_IMS" not in s:
    s = s.replace(needle, add, 1)
    open(p, "w", encoding="utf-8").write(s)
    print("Patched qvd-modem.c: added allow_roaming + MM_BEARER_APN_TYPE_IMS")
PYEOF

CFLAGS="-std=gnu23 -O2" meson setup build --wipe
ninja -C build
sudo install -m 0755 build/81voltd /usr/local/bin/81voltd

sudo mkdir -p /etc/systemd/system/81voltd.service.d
sudo tee /etc/systemd/system/81voltd.service.d/override.conf >/dev/null << 'EOF'
[Service]
ExecStart=
ExecStart=/usr/local/bin/81voltd
PrivateNetwork=no
Restart=on-failure
RestartSec=5
EOF

sudo systemctl daemon-reload
sudo systemctl enable --now 81voltd.service
echo "Installed /usr/local/bin/81voltd. Reboot once for clean IPA IPv6 + IMS PDN bring-up."
