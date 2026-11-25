# ESP32 HX711 Load Cell → MQTT → Node-RED Dashboard

An ESP32 reads a load cell through an HX711 amplifier and publishes the weight to a cloud MQTT broker over TLS. A Node-RED flow subscribes to the data, shows it on a live dashboard (gauge and history chart), and publishes an alert to the broker when the weight changes suddenly.

```
Load cell → HX711 → ESP32 ──(Wi-Fi, TLS, MQTT :8883)──► MQTT broker
                                                            │
                         Node-RED ◄─────────────────────────┘
                         ├─ dashboard: weight gauge + chart + device status
                         └─ sudden-change alert ──► iot/<TEAM_ID>/alert (retained)
```

## Features

- Weight readings from an HX711, published as JSON every 2 s
- Serial `TARE` and `CAL <weight>` commands; the calibration factor is saved to flash
- Wi-Fi and MQTT credentials entered once over Serial and stored in NVS, never in the source
- MQTT over TLS with a Last Will, so the dashboard shows when the device goes offline
- Automatic Wi-Fi and MQTT reconnection with exponential backoff
- Node-RED dashboard with a weight gauge, a history chart and device status
- Sudden-weight-change detection that publishes a retained alert message

## Repository contents

| File | Purpose |
|------|---------|
| `main.cpp` (`main_hx711.cpp`) | ESP32 firmware |
| `flows_hx711.json` | Node-RED flow and dashboard (import into Node-RED) |
| `iot_common.h`, `iot_display.h`, `iot_provision.h` | Helper headers the firmware includes (serial setup, display and provisioning helpers). They must be in your project. |

## Hardware

- ESP32 development board
- HX711 load cell amplifier module
- Load cell (4-wire)
- Display used by the `iot_display.h` helpers

### Wiring

| HX711 | ESP32 |
|-------|-------|
| VCC | 3V3 |
| GND | GND |
| DT (DOUT) | GPIO 16 |
| SCK | GPIO 4 |

Power the HX711 from **3.3 V**, not 5 V, so its data output is safe for the ESP32's pins.

Load cell to HX711, typical wire colors (check your cell's datasheet):

| Load cell | HX711 |
|-----------|-------|
| Red | E+ |
| Black | E- |
| White | A- |
| Green | A+ |

To use different pins, change `HX711_DOUT_PIN` and `HX711_SCK_PIN` at the top of the firmware.

## Software requirements

- Arduino IDE or PlatformIO with ESP32 board support
- Libraries:
  - **HX711 Arduino Library** by Bogdan Necula (bogde)
  - **PubSubClient**
  - Any libraries required by your `iot_display.h` helper
- An MQTT broker with TLS on port 8883 (for example HiveMQ Cloud or EMQX) and a username and password
- Node-RED with the Dashboard 2 package (`@flowfuse/node-red-dashboard`) for the dashboard

The values are saved in the board's NVS flash.

> The CPU is set to 80 MHz at startup. At 240 MHz the HX711 library's bit-banged clock is too fast and readings come out wrong.

## Calibration

1. With the scale empty, type `TARE`.
2. Place a known weight on the scale and type `CAL <weight>`, for example `CAL 500` for a 500 g weight.
3. The factor is saved to NVS and reused after a reboot. Readings are then in the unit you calibrated with.

Until you calibrate, the firmware uses a default factor of `-28`. A negative factor is normal if the raw value falls as weight increases.

## Serial commands

| Command | Description |
|---------|-------------|
| `HELP` | List commands |
| `STATUS` | Show Wi-Fi, MQTT, HX711 and publish statistics |
| `PUB` | Publish a reading immediately |
| `TARE` | Set the current load as zero |
| `CAL <weight>` | Calibrate against a known weight |
| `PROVISION` | Re-enter credentials and reboot |
| `FORGET` | Erase stored settings and reboot |

## MQTT topics

| Topic | Direction | Content |
|-------|-----------|---------|
| `iot/T23/telemetry` | device → broker | JSON reading, QoS 0, not retained |
| `iot/T23/status` | device → broker | `online` / `offline`, retained. `offline` is the Last Will. |
| `iot/T23/alert` | Node-RED → broker | JSON alert, QoS 1, retained |

Telemetry payload:

```json
{"seq":42,"weight":501.37,"raw":-123456,"rssi":-61,"uptime_s":420}
```

- `seq` increments with each message, so gaps show lost messages.
- `weight` and `raw` are `null` if the HX711 is not responding.

Alert payload:

```json
{"type":"weight_change","direction":"increase","delta":79,"previous":101,"current":180,"time":"2026-11-25T00:57:53.602Z"}
```

## Node-RED dashboard

1. In Node-RED, install `@flowfuse/node-red-dashboard` from Manage palette.
2. Import `flows_hx711.json` (Menu → Import).
3. Open any MQTT node, edit the **HiveMQ Cloud** broker config, and set your host, port 8883, TLS enabled and your credentials.
4. Change `T23` to your team ID in the two MQTT-in nodes and the MQTT-out alert node.
5. Set the gauge minimum, maximum and color zones to match your load cell's capacity (default 0 to 1000 g).
6. Deploy and open `http://localhost:1880/dashboard/hx711`.

The dashboard shows the device status, a weight gauge and a chart of the last hour.

### Sudden-change alerts

The "sudden weight change" function compares each reading with the previous one. If the weight moves by `THRESHOLD_G` (default 50) or more, it publishes an alert to `iot/T23/alert`. `COOLDOWN_MS` (default 5000) limits how often alerts fire. Edit both constants in the function node. Because readings arrive about every 2 s, a slow ramp may not trigger an alert.

The alert is retained, so any client that subscribes later receives the most recent alert immediately. Publish an empty retained message to the topic to clear it.

The flow also has an "offline detector" function that is currently a stub. It receives the `online` / `offline` status messages and is where you can add an offline alert.

## Configuration summary

| Setting | Where | Default |
|---------|-------|---------|
| Team ID | `TEAM_ID` in firmware, topics in Node-RED | `T23` |
| HX711 pins | `HX711_DOUT_PIN`, `HX711_SCK_PIN` | 16, 4 |
| Publish period | `PERIOD_MS` | 2000 ms |
| MQTT keepalive | `MQTT_KEEPALIVE_S` | 15 s |
| Default calibration factor | `DEFAULT_CAL_FACTOR` | -28 |
| Alert threshold / cooldown | Node-RED function node | 50 / 5000 ms |

## Troubleshooting

| Symptom | Likely cause |
|---------|--------------|
| `HX711 not found` | Check DT and SCK wiring, 3V3 and GND |
| Weights are wrong or noisy | Confirm the 80 MHz CPU setting is active, firmly mount the load cell, and recalibrate |
| Weight is zero or negative with a load | Wrong calibration factor or swapped signal wires. Recalibrate with `CAL`. |
| MQTT state `-2 CONNECT_FAILED` | Wrong host name, or the network blocks port 8883 |
| MQTT state `4 BAD_CREDENTIALS` | Wrong MQTT username or password. Run `PROVISION`. |
| MQTT state `5 UNAUTHORIZED` | The credential lacks permission for the topic |
| No data on the dashboard | Check the team ID matches in firmware and Node-RED, and that the Node-RED broker node is connected |
| Alerts never reach the broker | Your credential needs permission to publish `iot/T23/alert` |

## Credits

The HX711 calibration approach follows the tutorial at RandomNerdTutorials.com ("ESP32 load cell HX711").