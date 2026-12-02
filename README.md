# RedMagic 8 Pro (`NX729J`) Bare-Metal Mainline Linux Server

[![Linux](https://img.shields.io/badge/Linux-6.18.66%20Mainline-blue)](https://kernel.org)
[![SoC](https://img.shields.io/badge/SoC-Qualcomm%20SM8550%20(8%20Gen%202)-red)](#hardware-support-matrix)
[![OS](https://img.shields.io/badge/OS-Debian%2013%20(Trixie)%20ARM64-purple)](#ai-agent-server--lightweight-desktop)
[![License](https://img.shields.io/badge/License-GPL--2.0-green)](LICENSE)

将 **努比亚红魔 8 Pro (`NX729J` / Qualcomm SM8550)** 改造为 **24/7 原生主线 Linux 6.18.66 裸机服务器 & 轻量 AI Agent 主机** 的完整工程方案，原生适配**内置涡轮散热风扇（PWM 调速 + 霍尔测速）**、**硬件旁路供电（充电分离）**、**WCN7850 Wi-Fi 7**、**UFS 4.0**、**Docker** 与 **AMOLED 防烧屏**。

Bare-metal **Mainline Linux 6.18.66** port and turnkey **Debian 13 (Trixie) ARM64 AI-Agent Server** stack for the **Nubia RedMagic 8 Pro (`NX729J`, Snapdragon 8 Gen 2 / SM8550)**, featuring native **hardware bypass charging (Charge Separation)**, **24,462 RPM built-in turbo cooling fan control + tachometer**, **WCN7850 Wi-Fi 7**, **UFS 4.0**, **Docker**, and an ultra-lightweight **X11/VNC/noVNC + Chromium CDP** desktop for autonomous AI agents.

---

## Hardware Support Matrix / 硬件实测支持矩阵

All items below are **live-verified on real `NX729J` hardware** (Slot B, ~19s cold boot into Debian 13 `systemd` + OpenSSH):

| Subsystem | Status | Verified Details |
|---|---|---|
| **Boot Chain (Nubia ABL GKI v4)** | ✅ Working | 15.9 KiB bare-metal ARM64 DTB-swapper shim (`shim/`) + 16 KB no-op DTBO (`scripts/build_dtbo_noop.py`) — zero bootloader mods, zero GPT edits |
| **CPU / RAM / IOMMU** | ✅ Working | 8-core Kryo (A510/A710/A715/X3), 8 GB LPDDR5X, ARM SMMUv2 (70 context banks), `pstore` ramoops |
| **Built-in Turbo Cooling Fan** | ✅ Working | `pwm-fan` (25 kHz PWM) + GPIO174 hall tachometer: `0 RPM` / `14,150 RPM` (@160) / `18,816 RPM` (@128) / **`24,462 RPM`** (@255) |
| **Hardware Bypass Charging (充电分离)** | ✅ Working | Reverse-engineered ADSP PMIC GLINK (`qcom_battmgr.c`): `inhibit-charge` (`FCC=0 mA`, `0 mA` battery draw, USB powers board+fan directly), `force-discharge` (`USB 0.0 mA`, controlled battery discharge), `auto` charge. Automated 45%–55% SoC daemon (`nx729j-serverd`) |
| **WCN7850 Wi-Fi 7 (`ath12k_pci`)** | ✅ Working | PCIe `17cb:1107` via `CONFIG_PCI_PWRCTRL_PWRSEQ=y`, 2.4 GHz / 5 GHz scan & NetworkManager verified |
| **UFS 4.0 Internal Storage** | ✅ Working | All 8 LUNs (`/dev/sda..sdh`), 212 GB `ext4` rootfs on `/dev/sda12` (`userdata`) or zero-touch 8 GB dual-boot on unused LUNs `sdg`+`sdh` |
| **USB Gadget (ECM + ACM)** | ✅ Working | Failsafe USB Ethernet (`172.16.42.1/24`, ~36 MiB/s transfer) + CDC-ACM Serial (`/dev/ttyGS0`) |
| **Hands-Free Fastboot Reboot** | ✅ Working | `CONFIG_NVMEM_REBOOT_MODE` + PM8550 SDAM + `nx-reboot-bl` (`reboot(RESTART2, "bootloader")`, 3s to fastboot without touching buttons) |
| **AMOLED Burn-In Protection** | ✅ Working | `simple-framebuffer@b8000000` (`1116x2480x32`); `nx-oled-blank.service` clears `/dev/fb0` to pure `#000000` after boot (0 mW OLED pixel power) |
| **Docker & Virtualization** | ✅ Working | Docker `26.1.5` (`overlay2` + `cgroup v2` + `nftables` + `bridge`), `docker-compose`, `docker-buildx`, WireGuard, FUSE, 4 GB `zstd` ZRAM |

---

## Technical Deep Dives / 核心技术文档

- **[ABL Boot Chain & Bare-Metal ARM64 DTB-Swapper Shim](docs/ABL_SHIM_ARCHITECTURE.md)** — How we bypassed Nubia SM8550 ABL's proprietary `UpdateDeviceTree()` and DTBO `__fixups__` checks cleanly without touching ABL.
- **[Hardware Bypass Charging Reverse Engineering](docs/BYPASS_CHARGING_REVERSE_ENG.md)** — Exact ADSP PMIC GLINK opcodes (`0x31`/`0x33`/`0x100`/`0x101`), `BATT_FCC_USER` (`0x18`), `USB_INPUT_CURR_LIMIT` (`0x05`), `BATT_CHARGE_MODE` (`0x1e`), and live electrical verification data.

---

## Repository Structure / 仓库目录结构

```text
.
├── kernel/
│   ├── dts/                         # Mainline SM8550 RedMagic 8 Pro device trees
│   ├── patches/                     # Clean unified patches against Linux 6.18.x
│   └── config/                      # Server kernel defconfig (Docker, ZRAM, Wi-Fi 7, fan, bypass)
├── shim/                            # 15.9 KiB position-independent ARM64 DTB-swapper shim
├── tools/nx-reboot-bl/              # Hands-free Linux -> fastboot reboot utility
├── server_overlay/                  # Debian 13 systemd units, nx729j-serverd daemon & nx-* CLI tools
├── scripts/
│   ├── build_dtbo_noop.py           # Generates ABL-compatible 16 KB no-op DTBO from stock dtbo.img
│   ├── build_server_vendor_boot.sh  # Builds Alpine switch_root + USB rescue initramfs & vendor_boot_b
│   └── provision_debian_chroot.sh   # Native ARM64 Debian 13 + AI-Agent Desktop + Docker installer
└── docs/                            # Architecture & reverse-engineering notes
```

> **Note on proprietary files**: Per licensing rules, this repository contains **zero** Qualcomm/Nubia binary blobs (`adsp.mbn`, `*.jsn`, `stock_all_dtbs.dtb`, `bootconfig.txt`, `dtbo.img`, `WCN7850` firmware). Extract them from your own device's stock firmware as described below.

---

## Quick Build & Flash Guide / 编译与刷机指南

### 1. Prerequisites / 准备环境
On an x86_64 Linux host:
- Cross-compiler: `aarch64-linux-gnu-gcc`, `binutils-aarch64-linux-gnu`
- Android tools: `fastboot`, `mkbootimg`, `avbtool`, `dtc`, `lz4`, `zstd`, `python3`
- Extracted from your own RedMagic 8 Pro stock ROM (`vendor_boot.img`, `dtbo.img`, `modem`/`dsp` or `/vendor/firmware`):
  - `out/stock_all_dtbs.dtb` and `out/bootconfig.txt` (from stock `vendor_boot.img`)
  - `stock_dtb/vendor_dtb_2.dtb` (one stock DTB for shim host unit test)
  - `firmware/qcom/sm8550/nubia/nx729j/{adsp.mbn,adsp_dtb.mbn,adspr.jsn,adsps.jsn,adspua.jsn,battmgr.jsn}`
  - Linux firmware: `/usr/lib/firmware/ath12k/WCN7850/hw2.0/*` and `/usr/lib/firmware/regulatory.db{,.p7s}`

### 2. Build Mainline Linux 6.18.x Kernel + Shimmed `boot_b`
```bash
# Download vanilla Linux 6.18.x into ./linux/
cp kernel/dts/sm8550-nubia-nx729j*.dts linux/arch/arm64/boot/dts/qcom/
for p in kernel/patches/*.patch; do patch -d linux -p1 < "$p"; done

mkdir -p out
cp kernel/config/nx729j_server_defconfig out/.config
make -C linux O="$(pwd)/out" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make -C linux O="$(pwd)/out" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"$(nproc)" Image dtbs modules
make -C linux O="$(pwd)/out" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
     INSTALL_MOD_PATH="$(pwd)/out/modules_stage" modules_install

# Build hands-free reboot helper
make -C tools/nx-reboot-bl
cp tools/nx-reboot-bl/nx-reboot-bl out/rb_bl

# Assemble shimmed GKI v4 boot_b image
./shim/build_shimmed_boot.sh \
    out/arch/arm64/boot/dts/qcom/sm8550-nubia-nx729j.dtb \
    out/boot_shimmed_server_v6.img \
    "rdinit=/nxinit nokaslr panic=0 clk_ignore_unused pd_ignore_unused console=tty0 fbcon=font:TER16x32 loglevel=7"
```

### 3. Build No-Op `dtbo_b` & `switch_root` `vendor_boot_b`
```bash
python3 scripts/build_dtbo_noop.py /path/to/stock_dtbo.img out/dtbo_noop.img
./scripts/build_server_vendor_boot.sh
```

### 4. Flash to Slot B (Keep Slot A Intact!)
```bash
# Always specify -s <serial> if multiple Android devices are attached!
fastboot -s <SERIAL> set_active b
fastboot -s <SERIAL> flash dtbo_b out/dtbo_noop.img
fastboot -s <SERIAL> flash vendor_boot_b out/vendor_boot_server_v6.img
fastboot -s <SERIAL> flash boot_b out/boot_shimmed_server_v6.img
fastboot -s <SERIAL> reboot
```
On first boot (before `LABEL=nx729j-root` is formatted), `/nxinit` automatically enters the Alpine USB Gadget installer/rescue shell (`172.16.42.1:23`). Format `/dev/sda12` (`mkfs.ext4 -L nx729j-root /dev/sda12`, **no GPT edits**), extract Debian 13 ARM64 + `out/modules_stage` + `firmware/` + `server_overlay/`, run `scripts/provision_debian_chroot.sh` inside `chroot`, and reboot!

---

## AI-Agent Server & Lightweight Desktop

Optimized for **8 GB RAM** (~504 MiB total idle memory including desktop, leaving **6.3 GiB RAM + 4 GiB zstd ZRAM** free for AI agents, browsers, and Docker containers):

- **Virtual X11 Desktop**: `Xtigervnc :1` (`1280×720`, port `5901`) + **Openbox** + **tint2** + **noVNC** web UI (`http://<ip>:6080/vnc.html`)
- **Full AI GUI Automation**: `DISPLAY=:1` pre-exported globally; `xdotool`, `wmctrl`, `scrot`, `xclip`, `at-spi2` accessibility bus, CJK fonts (`fonts-noto-cjk`)
- **Native ARM64 Chromium (No Snap bloat)**: Ready for Playwright / Puppeteer / browser-use via CDP:
  ```bash
  chromium --no-sandbox --remote-debugging-port=9222 --disable-dev-shm-usage
  ```
- **Hardware Telemetry JSON**: `/run/nx729j-serverd.json` updated every 5s for monitoring dashboards or AI tools.

### Built-In Server CLI (`nx-*`)
```bash
nx-status                           # Full system, memory/ZRAM, temp, fan RPM, bypass & services dashboard
nx-fan [status|auto|off|max|0..255] # Turbo cooling fan control (auto thermal curve by default)
nx-bypass [status|auto|on|discharge|off] # Hardware bypass charging (45%-55% auto daemon by default)
nx-wifi [status|scan|connect SSID PASS]  # WCN7850 Wi-Fi 7 helper (NetworkManager)
nx-oled [off|on]                    # AMOLED pure-black burn-in protection
sudo nx-reboot-bl                   # Hands-free reboot directly into fastboot
```

---

## Safety Warnings / 安全须知

1. **Change default credentials immediately** after joining a LAN (`passwd`, `sudo passwd ai`, `tigervncpasswd`).
2. **Never run `qbootctl -s` blindly** inside Linux on Nubia ABL — always use `sudo nx-reboot-bl` and `fastboot set_active a/b` to switch slots safely.
3. **Do not pipe `fastboot getvar all | head`** in Nubia bootloader fastboot (can stall ABL USB until reboot).
4. **Never modify the UFS GPT partition table** unless you have a verified EDL firehose backup; formatting existing `/dev/sda12` (`userdata`) or using unused UFS LUNs (`sdg`/`sdh`) requires zero GPT modifications.

---

## License

Released under **GPL-2.0-only** (see [LICENSE](LICENSE)).
