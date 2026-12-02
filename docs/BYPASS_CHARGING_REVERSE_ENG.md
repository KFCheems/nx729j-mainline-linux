# Hardware Bypass Charging (充电分离) Reverse Engineering Notes (`NX729J`)

## Hardware Architecture

The Nubia RedMagic 8 Pro (`NX729J`) uses a **2S dual-cell battery pack** (`~8.9V` full, `~2655 mAh @ 8.9V ≈ 23.6 Wh`, marketed as 6000 mAh single-cell equivalent) managed by the **PM8550B** PMIC charger (`sw_8550b`) + external fuel gauge (`SH366003` / `bq27z561` compatible) running inside the **Qualcomm ADSP (`adsp.mbn`)** `battmngr_plat_scpqchg2s_extfg_r1` firmware, communicating with Linux over **PMIC GLINK (`qcom_battmgr`)**.

## Reverse-Engineered ADSP PMIC GLINK Protocol

By inspecting RedMagic 8 Pro's stock `qti_battery_charger.ko`, `charger_policy_service.ko`, `init.vendor.rc`, `init.qcom.rc`, and `adsp.mbn`, we mapped the exact GLINK commands used by Nubia's official **"Charge Separation" (充电分离)** and **24/7 Retail Demo Battery Protection (`charger_policy_service`)**:

| Feature | Stock sysfs node | GLINK Opcode | Property ID | Value | ADSP Effect |
|---|---|---|---|---|---|
| **Hardware Bypass ON** (`inhibit-charge`) | `/sys/class/qcom-battery/battery_charging_enabled = 0` | `0x31` (`BATTMGR_BAT_PROPERTY_SET`) | `24` (`0x18`, `BATT_FCC_USER`) | `0` | Votes `0 mA` on `Aggregator 1` (FCC, `hEffClient=5`, `name="User"`), keeping USB ICL open (`Aggregator 0`) so USB powers the motherboard directly while battery current = **0 mA** |
| **Normal Charging** (`auto`) | `battery_charging_enabled = 1` + `charging_enabled = 1` | `0x33` (`USB_PROPERTY_SET`) + `0x31` (`BAT_PROPERTY_SET`) | USB `5` (`USB_INPUT_CURR_LIMIT`) & BAT `24` (`BATT_FCC_USER`) | `0xffffffff` (`U32_MAX`) | Restores normal USB ICL and FCC voting |
| **Force Discharge** (`force-discharge`) | `charging_enabled = 0` + `battery_charging_enabled = 0` | `0x33` + `0x31` | USB `5` (`USB_INPUT_CURR_LIMIT`) & BAT `24` (`BATT_FCC_USER`) | `49000` (49 mA) & `0` | Cuts USB input draw (`0.0 mA` measured on hardware) while keeping USB session alive (`> 2000 uA` avoids PMIC USBIN suspend reset), discharging battery safely toward target SoC |
| **Charge Mode** | `/sys/class/qcom-battery/charge_mode` | `0x30` / `0x31` | `30` (`0x1e`, `BATT_CHARGE_MODE`) | `0..4` | Exposed read/write on `pmic_glink.power-supply.0/charge_mode` |
| **USB Suspend Status** | `/sys/class/qcom-battery/usb_suspend` | `0x32` (`USB_PROPERTY_GET`) | `14` (`0x0e`, `USB_SUSPEND`) | — | Reads ADSP `usbin_suspend` state |
| **ADSP Debug Log** | `/sys/class/qcom-battery/adsp_debug` | `0x100` (set) / `0x101` (async msg) | — | `0` / `1` | Upstream `qcom_battmgr.c` mis-handled async `0x101` in `default:` (spamming dmesg and prematurely calling `complete(&battmgr->ack)`). Fixed cleanly and gated behind `qcom_battmgr.adsp_log` |

## Live Hardware Verification Measurements

Measured on a real Nubia RedMagic 8 Pro (`NX729J`) running Mainline Linux 6.18.66:

1. **Force Discharge (`force-discharge`)** — active when SoC > 55%:
   - `USB In`: `4.98 V`, **`0.0 mA`** (`online=1`)
   - `Battery`: `8.84 V`, **`-112 mA` to `-188 mA`** (clean controlled discharge)
2. **Hardware Bypass (`inhibit-charge`)** — active in 45%–55% band:
   - ADSP live log: `Aggregator 1: Result=0, hEffClient=5, name=Use` (FCC forced to `0 mA`), `Aggregator 0: Result=3000` (USB ICL open)
   - Under turbo cooling fan load (`PWM=200/255`, ~16,000 RPM): **`Battery = 0.0 mA`**, **`USB In = 225 mA @ 4.90 V`** (motherboard + fan powered 100% from USB!)
3. **Normal Charging (`auto`)** — active when SoC < 45%:
   - Immediately resumes positive charging current (`+38 mA` even at 99.8% trickle, full fast charge below 95%).

## 24/7 Server Protection State Machine (`nx729j-serverd`)

The daemon maintains the Li-ion battery strictly in the low-stress **45%–55% SoC window**:
- `SoC > 55%` → `force-discharge` until `SoC <= 50%`
- `45% <= SoC <= 55%` → `inhibit-charge` (true hardware bypass, 0 mA battery current)
- `SoC < 45%` → `auto` charge until `SoC >= 50%`
