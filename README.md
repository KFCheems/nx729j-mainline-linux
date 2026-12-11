# RedMagic 8 Pro (`NX729J`) Bare-Metal Mainline Linux Server

[![Linux](https://img.shields.io/badge/Linux-6.18.66%20Mainline-blue)](https://kernel.org)
[![SoC](https://img.shields.io/badge/SoC-Qualcomm%20SM8550%20(8%20Gen%202)-red)](#hardware-support-matrix)
[![OS](https://img.shields.io/badge/OS-Debian%2013%20(Trixie)%20ARM64-purple)](#ai-agent-server--lightweight-desktop)
[![License](https://img.shields.io/badge/License-GPL--2.0-green)](LICENSE)

将 **努比亚红魔 8 Pro (`NX729J` / Qualcomm SM8550)** 改造为 **24/7 原生主线 Linux 6.18.66 裸机服务器 & 轻量 AI Agent 主机** 的完整工程方案，原生适配**5G SA / 4G SIM 蜂窝网络自动灾备（永不断网）**、**5G VoNR / IMS 注册与实时短信接收转发 (`81voltd 1.2.0` + `nx-smsd`)**、**Adreno 740 GPU（OpenGL 4.6 / ES 3.2）**、**内置涡轮散热风扇（PWM 调速 + 霍尔测速）**、**硬件旁路供电（充电分离）+ 12% 低电自动保护**、**红魔 AW22127 风扇 RGB 灯效**、**WCN7850 Wi-Fi 7 & 蓝牙 5.3**、**Web 运维仪表盘 (`:8088`)**、**Tailscale**、**Docker** 与 **AMOLED 防烧屏**。

Bare-metal **Mainline Linux 6.18.66** port and turnkey **Debian 13 (Trixie) ARM64 AI-Agent Server** stack for the **Nubia RedMagic 8 Pro (`NX729J`, Snapdragon 8 Gen 2 / SM8550)**, featuring **live-verified 5G SA / 4G SIM cellular failover** (`remoteproc_mpss` + fixed **IPA v5.5** + `ModemManager`), **5G VoNR / IMS registration & real-time SMS over IMS** (patched `81voltd 1.2.0` + `nx-smsd` webhook/Feishu forwarder), **Adreno 740 GPU** (`msm` + Freedreno), **hardware bypass charging (Charge Separation) + 12% power-loss guard**, **24,462 RPM built-in turbo cooling fan**, **AW22127 RGB fan LEDs**, **WCN7850 Wi-Fi 7 & Bluetooth 5.3**, **Web Operations Dashboard (`:8088`)**, **Tailscale**, **Docker**, and **Playwright + native ARM64 Chromium** over an ultra-lightweight X11/VNC/noVNC desktop.

---

## Hardware Support Matrix / 硬件实测支持矩阵

All items below are **live-verified on real `NX729J` hardware** (Slot B, ~19s cold boot into Debian 13 `systemd` + OpenSSH):

| Subsystem | Status | Verified Details |
|---|---|---|
| **Boot Chain (Nubia ABL GKI v4)** | ✅ Working | 15.9 KiB bare-metal ARM64 DTB-swapper shim (`shim/`) + 16 KB no-op DTBO (`scripts/build_dtbo_noop.py`) — zero bootloader mods, zero GPT edits |
| **CPU / RAM / IOMMU** | ✅ Working | 8-core Kryo (A510/A710/A715/X3), 8 GB LPDDR5X, ARM SMMUv2 (70 context banks), `pstore` ramoops |
| **Built-in Turbo Cooling Fan** | ✅ Working | `pwm-fan` (25 kHz PWM) + GPIO174 hall tachometer: `0 RPM` / `14,150 RPM` (@160) / `18,816 RPM` (@128) / **`24,462 RPM`** (@255) |
| **Hardware Bypass Charging + Power-Loss Guard** | ✅ Working | Reverse-engineered ADSP PMIC GLINK (`qcom_battmgr.c`): `inhibit-charge` (`FCC=0 mA`, `0 mA` battery draw, USB powers board+fan directly), `force-discharge` (`USB 0.0 mA`), `auto` charge. `nx729j-serverd` maintains 45%–55% SoC and triggers safe `poweroff` on mains loss at `<= 12%` SoC |
| **5G SA / 4G SIM Cellular Failover** | ✅ Working | `remoteproc_mpss` + `ipa` (with SM8550 **IPA v5.5** patch `0004`: fixed `EP 24 / CH 1`, `EP 17 / CH 14`, `EP 22`, `ENDP_INIT_PROD_CFG`, `ENDP_ROUTER_CACHE_CFG`, QMI v5.5 TLVs, QSB fix) + `rmtfs` + `tqftpserv` + `pd-mapper` + `ModemManager` + `nx-modem-nas-pref` (data-centric / PS-only) + `nx-netfailover` (Wi-Fi metric `100` -> SIM metric `400`). Live-verified >3h uninterrupted 5G SA (`5gnr`, `0%` packet loss, HTTPS `200 OK`) |
| **5G VoNR / IMS, Two-Way SMS & Call Alerts** | ✅ Working | Patched `81voltd 1.2.0` (`scripts/build_81voltd.sh`: `MM_BEARER_APN_TYPE_IMS` + `allow_roaming=TRUE` + `PrivateNetwork=no`) brings up pure-IPv6 `ims` PDN alongside 5G SA data; live-verified `QMI_IMSA` `registered` (`SMS`/`Voice`/`VT` `available` on `wwan`) + two-way SMS (`nx-sms-send`, dashboard UI) + real-time incoming SMS/OTP & Voice Call Feishu webhook alerts via `nx-smsd.service` |
| **Adreno 740 GPU (`msm` / Freedreno)** | ✅ Working | `FD740` hardware acceleration, OpenGL 4.6 / OpenGL ES 3.2, `/dev/dri/card0` & `/dev/dri/renderD128` (with `msm.separate_gpu_kms=1`) |
| **Native MIPI-DSI OLED & Hardware Screen Power-Off** | ✅ Working | Custom BOE/Raydium `BF068_RM692H0` 1116×2480 DSC OLED driver (`patch 0005` on `panel-raydium-rm692e5.c`) + `&mdss` / `&dispcc` (`/dev/dri/card1`, `card1-DSI-1`, `fb0`), DCS `0x51` hardware backlight (`0–3515`) & true panel power-off (`nx-display off/on/brightness`) |
| **USB-C Dual-Role OTG Host & DP Alt Mode** | ✅ Working | `pmic-glink` `usb-c-connector` + `ucsi_glink` + `pmic_glink_altmode` (`/sys/class/typec/port0`, `a600000.usb-role-switch`) + `&mdss_dp0` (`card1-DP-1`), preserving automatic USB gadget mode when plugged into a host PC |
| **Hexagon CDSP / NPU (`remoteproc_cdsp`)** | ✅ Working | `remoteproc2: cdsp -> running` + `/dev/fastrpc-cdsp` & `/dev/fastrpc-cdsp-secure` compute accelerator nodes |
| **Qualcomm Iris VPU30 Hardware Video Codec** | ✅ Working | `qcom-iris` (`aa00000.video-codec`) with stock-signed `vpu30_4v.mbn` -> `/dev/video0` (**Iris Decoder**) & `/dev/video1` (**Iris Encoder**) V4L2 M2M |
| **AudioReach Audio (`wcd938x` + `q6apm`)** | ✅ Working | `wcd938x` SoundWire RX/TX + `q6apm` + `Nubia-NX729J-tplg.bin` -> ALSA card `NubiaNX729J` (5 PCM playback/capture streams + 1 compressed offload); dual `tfa98xx` speaker amps responsive at `0x34`/`0x35` |
| **Dual Linear Haptics (`aw86927`)** | ✅ Working | Left (`994000.i2c@0x5a`) & Right (`990000.i2c@0x5a`) LRA motors registered as `evdev` FF devices (`nx-haptic [left\|right\|both]`) |
| **Dual Capacitive Shoulder Triggers (`aw9620x`)** | ✅ Working | Left (`i2c8@0x12`, IRQ GPIO62, `&gpi_dma2`) & Right (`i2c_hub_3@0x13`, IRQ GPIO63) SAR ICs live (`chip_id=20001f00`, `nx-triggers`) |
| **Side Red Physical Game Switch** | ✅ Working | TLMM GPIO17 / GPIO85 monitored live via `nx-gamesw.service` |
| **WCN7850 Wi-Fi 7 & Bluetooth 5.3** | ✅ Working | Wi-Fi 7 (`ath12k_pci`, PCIe `17cb:1107` via `CONFIG_PCI_PWRCTRL_PWRSEQ=y`) + Bluetooth 5.3 (`hci_uart` / `btqca` + `nx-bt-init.service`, cold-boot `hci0 UP RUNNING`, `Powered: yes`) |
| **RedMagic AW22127 Fan RGB LEDs** | ✅ Working | I2C `i2c-0` @ `0x6a` with GPIO14 reset-release hog in DTS; status-linked colors (`green`/`cyan`/`amber`/`red`/`off`) via `nx-rgb` & `nx729j-serverd` |
| **UFS 4.0 Internal Storage** | ✅ Working | All 8 LUNs (`/dev/sda..sdh`), 212 GB `ext4` rootfs on `/dev/sda12` (`userdata`) or zero-touch 8 GB dual-boot on unused LUNs `sdg`+`sdh` |
| **USB Gadget (ECM + ACM)** | ✅ Working | Failsafe USB Ethernet (`172.16.42.1/24`, ~36 MiB/s transfer) + CDC-ACM Serial (`/dev/ttyGS0`) |
| **Hands-Free Fastboot Reboot** | ✅ Working | `CONFIG_NVMEM_REBOOT_MODE` + PM8550 SDAM + `nx-reboot-bl` (`reboot(RESTART2, "bootloader")`, 3s to fastboot without touching buttons) |
| **AMOLED Burn-In Protection** | ✅ Working | `simple-framebuffer@b8000000` (`1116x2480x32`); `nx-oled-blank.service` clears `/dev/fb0` to pure `#000000` after boot (0 mW OLED pixel power) |
| **Web Ops Dashboard, Tailscale & Docker** | ✅ Working | Real-time Web UI on `:8088` (`nx-dashboard.service`, `/api/status`, live IMS status & 5G SMS inbox), `tailscaled`, Docker `26.1.5` (`overlay2` + `cgroup v2` + `nftables`), 4 GB `zstd` ZRAM, Playwright + ARM64 Chromium headless verified live over 5G |

---

## Technical Deep Dives / 核心技术文档

- **[ABL Boot Chain & Bare-Metal ARM64 DTB-Swapper Shim](docs/ABL_SHIM_ARCHITECTURE.md)** — How we bypassed Nubia SM8550 ABL's proprietary `UpdateDeviceTree()` and DTBO `__fixups__` checks cleanly without touching ABL.
- **[Hardware Bypass Charging Reverse Engineering](docs/BYPASS_CHARGING_REVERSE_ENG.md)** — Exact ADSP PMIC GLINK opcodes (`0x31`/`0x33`/`0x100`/`0x101`), `BATT_FCC_USER` (`0x18`), `USB_INPUT_CURR_LIMIT` (`0x05`), `BATT_CHARGE_MODE` (`0x1e`), and live electrical verification data.
- **[5G SA VoNR / IMS & SMS over IMS](docs/5G_IMS_SMS_OVER_IP.md)** — Root cause of Debian Trixie `81voltd 1.0.0` failures (`AF_QIPCRTR` `PrivateNetwork` isolation & `call-already-present` PDN collision), patched `81voltd 1.2.0` build, `qmicli` IMSA verification, and `nx-smsd` real-time SMS/OTP webhook forwarding.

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
├── server_overlay/                  # Debian 13 systemd units, nx729j-serverd, nx-smsd, nx-dashboard & nx-* CLI tools
├── scripts/
│   ├── build_81voltd.sh             # Builds & installs patched 81voltd 1.2.0 for 5G IMS / SMS over IMS
│   ├── build_dtbo_noop.py           # Generates ABL-compatible 16 KB no-op DTBO from stock dtbo.img
│   ├── build_server_vendor_boot.sh  # Builds Alpine switch_root + USB rescue initramfs & vendor_boot_b
│   └── provision_debian_chroot.sh   # Native ARM64 Debian 13 + AI-Agent Desktop + Docker installer
└── docs/                            # Architecture, bypass charging & 5G IMS/SMS notes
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
- **Native ARM64 Chromium + Playwright (`/opt/ai-venv`)**: Ready for Playwright / Puppeteer / browser-use via CDP or headless automation (`nx-chrome`), live-verified over 5G SA.
- **Web Operations Dashboard (`http://<ip>:8088`)**: Live telemetry UI & `/api/status` JSON combining `/run/nx729j-serverd.json` (thermals, battery bypass, fan RPM, RGB state), `/run/nx729j-net.json` (Wi-Fi/5G failover, signal, carrier, Tailscale), live `QMI_IMSA` IMS registration status, and the **5G SMS inbox** (`/run/nx729j-sms.json` + `/api/sms/test`).

### Built-In Server CLI (`nx-*`)
```bash
nx-status                           # Full system, memory/ZRAM, temp, fan RPM, bypass, 5G/Wi-Fi, GPU/BT & services
nx-net [status|failover]            # Wi-Fi (metric 100) + 5G/4G SIM (metric 400) failover status & diagnostics
nx-fan [status|auto|off|max|0..255] # Turbo cooling fan control (auto thermal curve by default)
nx-bypass [status|auto|on|discharge|off] # Hardware bypass charging (45%-55% auto daemon + 12% power-loss guard)
nx-rgb [status|auto|green|cyan|amber|red|off] # AW22127 turbo fan RGB LED control
nx-wifi [status|scan|connect SSID PASS]  # WCN7850 Wi-Fi 7 helper (NetworkManager)
nx-chrome                           # Launch headless/CDP ARM64 Chromium for AI browser agents
nx-oled [off|on]                    # AMOLED pure-black burn-in protection
sudo nx-smsd [--once|--test]        # Real-time 5G SMS over IMS receiver & Feishu webhook forwarder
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
