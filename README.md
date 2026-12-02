# HX711 Cloud Scale (Team T23)

An ESP32 reads a load cell (HX711), signs every reading with a hardware secure element (ATECC608A), and publishes it over MQTT/TLS to a HiveMQ Cloud broker. A Node-RED flow on your laptop verifies each signature, rejects forged, replayed or stale readings, and only then shows the data on a dashboard. Alerts raised by the flow are sent back to the device and displayed on its OLED.

```
HX711 load cell --> ESP32 --(Wi-Fi, TLS, MQTT, port 8883)--> HiveMQ Cloud broker
                      |                                          |
              LEDs + OLED + ATECC608A                  Node-RED (subscribes to iot/T23/#)
                      ^                                          |
                      +---------- iot/T23/alert -----------------+
```

## Features

- **Weight measurement** with an HX711, tared at boot, calibration stored in NVS.
- **Signed telemetry**: each reading is hashed (SHA-256) and signed with ECDSA P-256 by the private key in slot 0 of the ATECC608A. The key never leaves the chip.
- **Verification in Node-RED**: signature check, freshness check, replay protection, public-key pinning.
- **TLS with certificate verification** against the broker's root CA, including hostname and validity dates (the clock is set via NTP first).
- **Status LEDs** (green/orange/red) that use the same bands as the dashboard gauge.
- **OLED**: current weight, the last 5 readings (newest on top, with age), MQTT state, and the latest alert.
- **Dashboard alerts** (also sent to the OLED): weight change, device offline/online, security problems, and no verified data.
- **Secrets in NVS**, not in source code. Wi-Fi and MQTT credentials are entered over the serial console.

## Hardware

| Part | Connection |
|---|---|
| HX711 DOUT | GPIO 32 |
| HX711 SCK | GPIO 33 |
| Red LED (LED_1) | GPIO 2 |
| Yellow/orange LED (LED_2) | GPIO 4 |
| Green LED (LED_3) | GPIO 15 |
| OLED CS | GPIO 5 |
| OLED DC | GPIO 16 |
| OLED RST | GPIO 17 |
| SPI SCK (shared VSPI bus) | GPIO 18 |
| SPI MOSI (shared VSPI bus) | GPIO 23 |
| SPI MISO (not used by the OLED) | GPIO 19 |
| I2C SDA | GPIO 21 |
| I2C SCL | GPIO 22 |
| ATECC608A (Qwiic, I2C) | address 0x60 |

Pin numbers come from the kit's pin map (`IoTPins` in `iot_common.h`), for the ESP32 DevKit V1 (ESP32-WROOM-32). The LED pins and the HX711 pins are defined in `main.cpp`.

The HX711 pins were moved from GPIO 16 (OLED DC) and GPIO 4 (now the yellow LED) to avoid conflicts.

**Pins used by other kit parts.** GPIO 32 and 33 are `BUTTON_1` and `BUTTON_2` in the kit pin map, so the HX711 takes over those pins. This firmware does not use the buttons, but do not wire or enable them while the HX711 is connected. The buzzer (27), potentiometer (34), servo (13), MPU6050 interrupt (35) and LoRa pins (14, 25, 26) are unused here.

The CPU is lowered to 80 MHz in `setup()` because the HX711 library's bit-banged clock is too fast at 240 MHz. Wi-Fi works fine at 80 MHz.

## Software requirements

**Firmware** (Arduino / PlatformIO, ESP32):

- `PubSubClient`
- `HX711 Arduino Library` by Bogdan Necula (bogde)
- `SparkFun ATECCX08a Arduino Library`
- Project headers: `iot_common.h`, `iot_display.h`, `iot_provision.h`, `iot_ca_certs.h` (`BROKER_CA_PEM` and `WRONG_CA_PEM`)

**Dashboard**:

- Node-RED with [Node-RED Dashboard 2.0](https://dashboard.flowfuse.com/) (`@flowfuse/node-red-dashboard`)
- `functionExternalModules: true` in Node-RED's `settings.js`, because the verify node uses Node's built-in `crypto` module
- A HiveMQ Cloud cluster with a username and password

## Setup

### 1. Firmware

1. Set `TEAM_ID` in `main.cpp` (default `T23`).
2. Make sure `iot_ca_certs.h` contains the broker's root CA.
3. Build and flash, then open the Serial Monitor.
4. Within 3 seconds of boot, type `PROVISION` to enter credentials (or `FORGET` to erase them). On first boot with no stored credentials, provisioning starts automatically. You will be asked for:
   - Wi-Fi SSID and password
   - MQTT host (HiveMQ cluster URL, e.g. `abc123.s1.eu.hivemq.cloud`)
   - MQTT username and password
5. Keep the scale **empty** during boot, since it tares at startup.
6. Note the public key printed in the boot log (`ATECC608A public key (X||Y)`), or type `PUBKEY` at any time.

> The code only **reads** the ATECC608A configuration. It never writes or locks anything. If the chip reports "NOT PROVISIONED", the device keeps running but readings are **unsigned** (and the dashboard will not display them). Ask a TA to provision the chip; do not lock it yourself.

### 2. Node-RED

1. Import `flows.json`.
2. Open the **HiveMQ Cloud** broker config node and set:
   - Server: your cluster host (replace `YOUR-CLUSTER-ID.s1.eu.hivemq.cloud`)
   - Port: `8883`, TLS enabled (server certificate verification is on)
   - Security tab: your MQTT username and password
3. If you changed `TEAM_ID`, update the topics (`iot/T23/...`) in the MQTT nodes.
4. **Pin the device key** (recommended): open the `pin device public key` function node, go to the **On Start** tab, and paste the 128-hex-character public key into `PINNED`. Deploy.
5. Open the dashboard at `http://localhost:1880/dashboard/hx711`.

Without a pinned key, the flow trusts the first key it sees on `iot/T23/pubkey` (trust on first use) and raises an alert if it later changes.

## MQTT topics

| Topic | Direction | Content |
|---|---|---|
| `iot/T23/telemetry` | device -> broker | JSON, every 2 s, QoS 0, not retained. These exact bytes are signed. |
| `iot/T23/telemetry/sig` | device -> broker | `{"seq":42,"ts":1764000000,"alg":"ES256","sig":"<128 hex = r||s>"}` for every reading |
| `iot/T23/pubkey` | device -> broker | 128 hex chars (X\|\|Y) of the slot 0 P-256 public key, retained |
| `iot/T23/status` | device -> broker | `online` / `offline`, retained. `offline` is the Last Will. |
| `iot/T23/alert` | Node-RED -> device | One line of plain text per alert, shown on the OLED |

Telemetry payload example:

```json
{"seq":42,"ts":1764000000,"weight":501.37,"raw":-123456,"rssi":-61,"uptime_s":420}
```

`weight` and `raw` are `null` when the HX711 is not responding. `ts` is UTC seconds from NTP; the device refuses to publish until the clock is set.

## How verification works

1. The flow stashes the **exact bytes** of each telemetry message (keyed by `seq:ts`, kept for 30 s). Nothing is trusted yet.
2. When the matching signature message arrives, the flow checks that the signature is well-formed and that it has a public key.
3. It verifies ES256 (ECDSA P-256 over SHA-256 of the stashed bytes, r||s encoding) against the pinned or first-seen key.
4. **Freshness**: the signed timestamp must be within 60 s of the laptop's clock.
5. **Replay protection**: time must move forward (`ts` decides, since `seq` restarts at 1 after a reboot). A gap in `seq` is logged as a warning.
6. Only a reading that passes all checks reaches the gauge and chart.

Security problems (invalid or malformed signature, missing telemetry, stale or replayed reading, changed or mismatched public key) raise a `SECURITY:` alert.

## LEDs

| LED | Weight |
|---|---|
| Green | 0 to 1000 g (also below 0) |
| Orange (yellow LED) | above 1000 to 2500 g |
| Red | above 2500 g |

All LEDs are off if the HX711 is missing or LED mode is `OFF`. The bands match the dashboard gauge segments; keep them in sync if you change one.

## OLED

- Header: current weight and `MQTT ok` / `MQTT --`
- Five most recent readings, newest on top, with their age (`now`, `-3s`, ...)
- Bottom two lines: the latest alert for 30 s; afterwards the LED colour and publish count

## Dashboard and alerts

The dashboard shows device status, a weight gauge (0 to 5000 g), a one-hour weight chart, and a scrolling alert list (newest first, last 100 kept).

Alerts are raised for:

| Alert | Trigger |
|---|---|
| Weight change | Reading moves by 100 g or more compared with the previous verified reading |
| Device offline / back online | Change on `iot/T23/status` (Last Will) |
| SECURITY: ... | Signature, key, staleness or replay problems |
| SECURITY: no VERIFIED data for 15 s | No verified reading for 15 seconds |

Every alert is also published on `iot/T23/alert` as one ASCII line prefixed with `HH:MM`, so it fits on the OLED.

## Serial commands

At startup (first 3 s): `PROVISION`, `FORGET`.

While running:

| Command | Action |
|---|---|
| `HELP` | List commands |
| `STATUS` | Credentials (masked), Wi-Fi/MQTT/TLS/clock state, signing state, counters |
| `PUB` | Take and publish a reading now |
| `TARE` | Set the current load as zero |
| `CAL <weight>` | Calibrate with a known weight in grams, saved to NVS |
| `LED AUTO` / `LED OFF` | LEDs follow the weight / LEDs off |
| `CA GOOD` / `CA WRONG` | Use the real broker CA / a wrong CA (the TLS handshake must fail) |
| `PUBKEY` | Print the device public key |
| `PROVISION` / `FORGET` | Re-enter or erase credentials (reboots) |

### Calibrating the load cell

1. Remove everything from the scale and type `TARE`.
2. Place a known weight (e.g. 500 g) and type `CAL 500`.

The factor is saved in NVS and overrides the default (`-28`).

## Troubleshooting

- **MQTT state -2 (CONNECT_FAILED)**: the firmware prints connection diagnostics (DNS, TCP/TLS timing, error code). A fast socket error usually means port 8883 is blocked or a captive portal is in the way; try a phone hotspot.
- **TLS fails with a certificate error**: check that the clock is set (`STATUS` -> `clock`), that `BROKER_CA_PEM` is the right root CA, and that you are not on `CA WRONG`.
- **State 4 / 5**: wrong MQTT username/password, or the credential lacks permission on the topics.
- **Dashboard stays empty**: readings are shown only after verification. Check the debug sidebar for `SECURITY:` alerts, confirm the public key is pinned or accepted, and check that the device's `STATUS` shows `signing: ATECC608A slot 0 (ES256)`.
- **"stale reading" alerts**: the laptop clock and the device's NTP clock differ by more than 60 s.
- **"HX711 not found"**: check wiring (GPIO 32/33) and power; weight and raw will be `null` until it responds.
- **Before returning the kit**: type `FORGET` to erase credentials from NVS.