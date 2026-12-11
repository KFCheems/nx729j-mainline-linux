# 5G SA VoNR / IMS & SMS over IMS on Mainline Linux (SM8550 / NX729J)

> **Verified live** on RedMagic 8 Pro (`NX729J`, Qualcomm SM8550 / Kailua MPSS `MPSS.DE.3.0-02351-KAILUA_GEN_PACK-1.24317.39.40606.38`), Mainline Linux `6.18.66`, Debian 13 (Trixie) ARM64, China Broadnet (`46015`, PDC profile `CBN` Active) on 5G SA (`5gnr`).

---

## 1. Background: Why 5G SA Cannot Receive SMS Without IMS

On 5G Standalone (SA) networks — especially pure-5G/VoNR carriers such as China Broadnet (`46015`) — legacy CSFB (Circuit-Switched Fallback) is unavailable and SMS delivery relies on **SMS over IMS (IP-SM-GW / SIP MESSAGE)** over a dedicated carrier `ims` PDN bearer.

On Qualcomm SM8550 running mainline Linux + `ModemManager`, the MPSS firmware handles the IMS SIP stack internally, **provided Linux brings up the dedicated `ims` PDN** and notifies the modem over QRTR QMI (`QMI_IMSDCM` / `81voltd`). Without `81voltd`:

- `ModemManager` connects only the default internet APN (e.g. `cbnet` / `3gnet` / `cmnet`).
- `QMI_IMSA` stays `not-registered` (`SMS service: no-service`).
- Incoming SMS messages are silently dropped or queued by the carrier network until expiry.

---

## 2. Two Blockers in Stock Debian 13 `81voltd 1.0.0-1`

1. **`PrivateNetwork=yes` breaks `AF_QIPCRTR` on Mainline Linux 6.18+**:
   The Debian-packaged `81voltd.service` isolates the daemon in a private network namespace, causing `libqrtr` to fail immediately:
   ```text
   ERROR libqrtr: socket(AF_QIPCRTR): Address family not supported by protocol
   ```
   **Fix**: Drop-in override `/etc/systemd/system/81voltd.service.d/override.conf` setting `PrivateNetwork=no`.

2. **Missing `profile_id` and `MM_BEARER_APN_TYPE_IMS` causes `call-already-present` collisions**:
   `81voltd 1.0.0` requests the `ims` bearer without binding the carrier's 3GPP `profile_id` (e.g., `profile-id=2` for pure-IPv6 `ims`, where IPv4 is rejected with `pdn-ipv4-call-disallowed`) or marking `MM_BEARER_APN_TYPE_IMS`. When the data PDN is already active, ModemManager fails with:
   ```text
   QMI protocol error (14): 'CallFailed' / internal error: call-already-present
   ```
   **Fix**: Build upstream **`81voltd 1.2.0`** (from `DebianOnMobile-team/81voltd`) with `CFLAGS="-std=gnu23 -O2"` (GCC 14 compatibility) and patch `qvd-modem.c` to also set:
   ```c
   mm_bearer_properties_set_allow_roaming(props, TRUE);
   if (g_ascii_strcasecmp(apn, "ims") == 0)
       mm_bearer_properties_set_apn_type(props, MM_BEARER_APN_TYPE_IMS);
   ```

---

## 3. Automated Build & Deployment

Run the included build script directly on the RedMagic 8 Pro:

```bash
chmod +x scripts/build_81voltd.sh
./scripts/build_81voltd.sh
```

What it does:
1. Installs build dependencies (`meson`, `ninja-build`, `libmm-glib-dev`, `libqmi-glib-dev`, `libqrtr-dev`, `81voltd`).
2. Clones `81voltd 1.2.0`, applies the `allow_roaming` + `MM_BEARER_APN_TYPE_IMS` patch to `qvd-modem.c`, and compiles with `CFLAGS="-std=gnu23 -O2"`.
3. Installs the binary to `/usr/local/bin/81voltd` and writes `/etc/systemd/system/81voltd.service.d/override.conf` (`PrivateNetwork=no`).
4. Enables `81voltd.service`.

> **Important**: Perform a **cold reboot** (`sudo reboot`) once after installation so IPA v5.5 initializes the pure-IPv6 `ims` PDN cleanly alongside the default IPv4v6 data PDN.

---

## 4. Live Verification via `qmicli` (QMI IMSA)

Verify IMS registration and SMS-over-IMS availability:

```bash
CID=$(qmicli -p -d qrtr://0 --client-no-release-cid --imsa-bind=0 \
  | sed -n "s/.*CID: '\([0-9]*\)'.*/\1/p")

qmicli -p -d qrtr://0 --client-cid="$CID" --client-no-release-cid \
  --imsa-get-ims-registration-status

qmicli -p -d qrtr://0 --client-cid="$CID" \
  --imsa-get-ims-services-status
```

Expected output on a live 5G SA connection:

```text
IMS registration status:
    Status: 'registered'
    Technology: 'wwan'

IMS services status:
    SMS service:     Status: 'available', Technology: 'wwan'
    Voice service:   Status: 'available', Technology: 'wwan'
    Video Telephony: Status: 'available', Technology: 'wwan'
    UE to TAS:       Status: 'available', Technology: 'wwan'
```

---

## 5. Real-Time SMS Receiver & Webhook Forwarder (`nx-smsd`)

`server_overlay/usr/local/sbin/nx-smsd` (managed by `nx-smsd.service`) listens to ModemManager's D-Bus `org.freedesktop.ModemManager1.Modem.Messaging.Added` signal with a 30s fallback poll (handles multipart SMS reassembly and ModemManager restarts):

- Extracts 4–8 digit OTP / verification codes automatically.
- Persists recent history in `/var/lib/nx-smsd/history.json` and live telemetry in `/run/nx729j-sms.json` (surfaced in the `:8088` Web Dashboard under **5G 短信收件箱**).
- Optionally forwards every incoming SMS as an interactive Feishu card when `/etc/nx-smsd.conf` is configured:

```bash
sudo tee /etc/nx-smsd.conf >/dev/null << 'EOF'
FEISHU_WEBHOOK_URL=https://open.feishu.cn/open-apis/bot/v2/hook/YOUR_HOOK_TOKEN
FEISHU_KEYWORD=SMS
EOF
sudo chmod 600 /etc/nx-smsd.conf
sudo systemctl enable --now nx-smsd.service

# Self-test webhook delivery
sudo python3 /usr/local/sbin/nx-smsd --test
```

If `FEISHU_WEBHOOK_URL` is omitted, `nx-smsd` operates in local-only mode and records all received SMS for the Web Dashboard and `/var/lib/nx-smsd/history.json`.
