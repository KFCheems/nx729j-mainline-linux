#!/bin/bash
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

echo "=== [1/7] Fixing rootfs ownership & configs ==="
chown root:root / /etc /usr /usr/local /usr/local/bin /usr/local/sbin /etc/profile.d /etc/systemd /etc/systemd/system 2>/dev/null || true
chown -R root:root /etc/systemd/system/nx*.service /usr/local/bin/nx* /usr/local/sbin/nx* /etc/profile.d/nx-ai-agent.sh /lib/modules /lib/firmware 2>/dev/null || true
chmod 0755 /usr/local/bin/nx* /usr/local/sbin/nx*

mkdir -p /etc/modules-load.d /etc/sysctl.d /etc/NetworkManager/conf.d /etc/ssh/sshd_config.d /etc/docker

cat > /etc/modules-load.d/nx729j.conf <<'EOF'
qcom_q6v5_pas
ath12k
bridge
br_netfilter
wireguard
EOF

cat > /etc/sysctl.d/99-nx729j-docker.conf <<'EOF'
net.ipv4.ip_forward=1
net.bridge.bridge-nf-call-iptables=1
net.bridge.bridge-nf-call-ip6tables=1
EOF

cat > /etc/NetworkManager/conf.d/99-unmanaged-usb0.conf <<'EOF'
[keyfile]
unmanaged-devices=interface-name:usb0
EOF

cat > /etc/ssh/sshd_config.d/99-nx729j.conf <<'EOF'
PermitRootLogin yes
PasswordAuthentication yes
EOF

cat > /etc/docker/daemon.json <<'EOF'
{
  "storage-driver": "overlay2",
  "log-driver": "json-file",
  "log-opts": {
    "max-size": "20m",
    "max-file": "3"
  }
}
EOF

# Allow apt to use HTTP/HTTPS cleanly (ca-certificates may not be installed yet in minimal docker image!)
cat > /etc/apt/sources.list <<'EOF'
deb http://mirrors.tuna.tsinghua.edu.cn/debian/ trixie main contrib non-free non-free-firmware
deb http://mirrors.tuna.tsinghua.edu.cn/debian/ trixie-updates main contrib non-free non-free-firmware
deb http://mirrors.tuna.tsinghua.edu.cn/debian-security/ trixie-security main contrib non-free non-free-firmware
EOF

# Prevent daemons from trying to start inside chroot during dpkg configure
cat > /usr/sbin/policy-rc.d <<'EOF'
#!/bin/sh
exit 101
EOF
chmod +x /usr/sbin/policy-rc.d

echo "=== [2/7] apt-get update & core system + server packages ==="
apt-get update
apt-get install -y --no-install-recommends \
    systemd systemd-sysv dbus udev kmod \
    iproute2 iputils-ping dnsutils net-tools iptables nftables \
    network-manager wpasupplicant iw wireless-regdb rfkill \
    openssh-server sudo ca-certificates curl wget git jq htop tmux \
    ripgrep fd-find vim nano avahi-daemon chrony \
    e2fsprogs util-linux usbutils pciutils locales procps psmisc less bash-completion

echo "=== [3/7] Installing Python, Node.js, build tools & Docker ==="
apt-get install -y --no-install-recommends \
    python3 python3-pip python3-venv python3-dev \
    nodejs npm build-essential \
    docker.io docker-cli docker-buildx docker-compose containerd

echo "=== [4/7] Installing ultra-lightweight AI-Agent Desktop (TigerVNC + Openbox + noVNC + Chromium + X11/AT-SPI) ==="
apt-get install -y --no-install-recommends \
    tigervnc-standalone-server tigervnc-common tigervnc-tools \
    openbox tint2 lxterminal pcmanfm \
    novnc python3-websockify \
    chromium \
    xdotool wmctrl scrot xclip x11-xserver-utils x11-utils \
    dbus-x11 at-spi2-core libatk-adaptor \
    fonts-noto-cjk fonts-dejavu-core

echo "=== [5/7] Configuring locale, timezone, users (root & ai) & VNC ==="
sed -i 's/^# *en_US.UTF-8/en_US.UTF-8/' /etc/locale.gen
locale-gen
update-locale LANG=en_US.UTF-8
ln -sf /usr/share/zoneinfo/Asia/Shanghai /etc/localtime
echo "Asia/Shanghai" > /etc/timezone

echo "root:redmagic" | chpasswd
if ! id -u ai >/dev/null 2>&1; then
    useradd -m -s /bin/bash -G sudo,docker,video,netdev ai
fi
echo "ai:redmagic" | chpasswd
echo "ai ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/ai
chmod 0440 /etc/sudoers.d/ai

if [ -f /root/.ssh/authorized_keys ]; then
    mkdir -p /home/ai/.ssh
    cp /root/.ssh/authorized_keys /home/ai/.ssh/authorized_keys
    chown -R ai:ai /home/ai/.ssh
    chmod 700 /home/ai/.ssh
    chmod 600 /home/ai/.ssh/authorized_keys
fi

# Setup VNC password (redmagic) & Openbox AI menu
mkdir -p /home/ai/.vnc /home/ai/.config/openbox /home/ai/workspace
VNCPW=$(command -v tigervncpasswd || command -v vncpasswd)
printf 'redmagic\n' | "$VNCPW" -f > /home/ai/.vnc/passwd
chmod 600 /home/ai/.vnc/passwd

cat > /home/ai/.config/openbox/menu.xml <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu xmlns="http://openbox.org/3.4/menu">
  <menu id="root-menu" label="NX729J AI Desktop">
    <item label="Terminal">
      <action name="Execute"><command>lxterminal</command></action>
    </item>
    <item label="Chromium (CDP :9222)">
      <action name="Execute"><command>chromium --no-sandbox --remote-debugging-port=9222 --disable-dev-shm-usage</command></action>
    </item>
    <item label="File Manager">
      <action name="Execute"><command>pcmanfm</command></action>
    </item>
    <separator />
    <item label="Reconfigure Openbox"><action name="Reconfigure" /></item>
  </menu>
</openbox_menu>
EOF
chown -R ai:ai /home/ai

# Create default nx729j-serverd config
cat > /etc/nx729j-serverd.conf <<'EOF'
{
  "bypass_enabled": true,
  "soc_min": 45,
  "soc_target": 50,
  "soc_max": 55,
  "fan_mode": "auto",
  "fan_manual_pwm": 0,
  "fan_temp_off": 45.0,
  "fan_temp_min": 50.0,
  "fan_pwm_min": 64,
  "fan_temp_max": 75.0,
  "fan_pwm_max": 255,
  "batt_temp_fan_on": 38.0,
  "poll_interval": 5.0
}
EOF

# Upgrade apt sources back to HTTPS now that ca-certificates is installed
cat > /etc/apt/sources.list <<'EOF'
deb https://mirrors.tuna.tsinghua.edu.cn/debian/ trixie main contrib non-free non-free-firmware
deb https://mirrors.tuna.tsinghua.edu.cn/debian/ trixie-updates main contrib non-free non-free-firmware
deb https://mirrors.tuna.tsinghua.edu.cn/debian-security/ trixie-security main contrib non-free non-free-firmware
EOF

echo "=== [6/7] Enabling systemd services ==="
rm -f /usr/sbin/policy-rc.d
systemctl enable ssh NetworkManager docker avahi-daemon chrony \
    nx-usb-gadget.service nx-zram.service nx729j-serverd.service \
    nx-oled-blank.service nx-vnc-desktop.service nx-novnc.service

# Generate SSH host keys now so first boot is instant
ssh-keygen -A

# Run depmod for 6.18.66
depmod -a 6.18.66 || true

echo "=== [7/7] Cleaning apt cache and marking rootfs boot-ready ==="
apt-get clean
rm -rf /var/lib/apt/lists/*
date -u > /etc/nx729j-boot-ready
echo "=== PROVISIONING COMPLETE ==="
