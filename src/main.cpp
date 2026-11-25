#include <Arduino.h>
#include "soc/rtc.h"        // needed to lower the CPU clock to 80 MHz for the HX711 (see setup)
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <Wire.h>
#include <HX711.h>          // "HX711 Arduino Library" by Bogdan Necula (bogde)
#include "iot_common.h"
#include "iot_display.h"
#include "iot_provision.h"

// HX711 load cell over MQTT/TLS: cloud communication.
// Pipeline:
//   HX711 load cell --> ESP32 --(Wi-Fi, TLS, MQTT, port 8883)--> HiveMQ Cloud broker
//                                                                   |
//                              Node-RED on your laptop  <-----------+  (subscribes to iot/<TEAM_ID>/#)
//
// Topics:
//   iot/T23/telemetry  JSON, every PERIOD_MS, QoS 0, not retained
//   iot/T23/status     "online" / "offline", retained. "offline" is the Last Will.
//
// Secrets (Wi-Fi password, MQTT password) are stored in NVS via Preferences, not in this file.
//
// Serial commands at startup:  PROVISION (re-enter credentials), FORGET (erase them)
// Serial commands while running: HELP, STATUS, PUB, TARE, CAL <weight>, PROVISION, FORGET
//
// Calibrating the load cell:
//   1. Remove everything from the scale and type TARE.
//   2. Place a known weight (e.g. 500 g) and type CAL 500.
//   The calibration factor is saved to NVS and reused after reboot.

// ---------------- Team settings (not secret) ----------------
#define TEAM_ID "T23"

// HX711 wiring (same pins as the working calibration sketch).
constexpr int HX711_DOUT_PIN = 16;
constexpr int HX711_SCK_PIN  = 4;

constexpr uint16_t MQTT_PORT        = 8883;
constexpr uint16_t MQTT_KEEPALIVE_S = 15;
constexpr uint32_t WIFI_RETRY_MS    = 20000;
constexpr uint32_t BACKOFF_START_MS = 1000;
constexpr uint32_t BACKOFF_MAX_MS   = 30000;

// Publish period: a weight can change quickly (someone puts an item on the scale), so we use
// 2 s. That is 43,200 messages/day; the HX711 itself samples at 10 SPS, so faster than ~1 s
// adds no new information. Raise this if you only log slow changes (e.g. a filling tank).
constexpr uint32_t PERIOD_MS = 2000;

// ---------------- Globals ----------------
struct Credentials {
  String wifiSsid, wifiPass;
  String mqttHost;
  String mqttUser, mqttPass;
};
Credentials creds;

Preferences prefs;
constexpr const char* NVS_NAMESPACE = "iot-hx711";

WiFiClientSecure net;
PubSubClient mqtt(net);

const String TOPIC_TELEMETRY = String("iot/") + TEAM_ID + "/telemetry";
const String TOPIC_STATUS    = String("iot/") + TEAM_ID + "/status";
String clientId;

HX711 scale;
bool scaleOk = false;
// Counts per unit. -28 is the divisor from the working calibration sketch
// (reading = get_units(10) / -28 with scale 1). The sign is part of the factor.
// A factor saved in NVS by the CAL command overrides this default.
constexpr float DEFAULT_CAL_FACTOR = -28.0f;

uint32_t backoffMs   = BACKOFF_START_MS;
uint32_t lastMqttTry = 0;
uint32_t seqNo       = 0;
uint32_t pubOk = 0, pubFail = 0, reconnects = 0;

// ============================================================================================
// Credentials in NVS
// ============================================================================================

bool loadCredentials() {
  prefs.begin(NVS_NAMESPACE, true);
  creds.wifiSsid = prefs.getString("wifi_ssid", "");
  creds.wifiPass = prefs.getString("wifi_pass", "");
  creds.mqttHost = prefs.getString("mqtt_host", "");
  creds.mqttUser = prefs.getString("mqtt_user", "");
  creds.mqttPass = prefs.getString("mqtt_pass", "");
  prefs.end();

  return (!creds.wifiSsid.isEmpty() && !creds.mqttHost.isEmpty() && !creds.mqttUser.isEmpty());
}

void saveCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString("wifi_ssid", creds.wifiSsid);
  prefs.putString("wifi_pass", creds.wifiPass);
  prefs.putString("mqtt_host", creds.mqttHost);
  prefs.putString("mqtt_user", creds.mqttUser);
  prefs.putString("mqtt_pass", creds.mqttPass);
  prefs.end();
}

void forgetCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.clear();
  prefs.end();
  creds = Credentials();
  Serial.println("Credentials erased from NVS.");
}

void printCredentials() {
  Serial.print("  Wi-Fi SSID    : "); Serial.println(creds.wifiSsid);
  Serial.print("  Wi-Fi password: "); Serial.println(iotMasked(creds.wifiPass));
  Serial.print("  MQTT host     : "); Serial.println(creds.mqttHost);
  Serial.print("  MQTT username : "); Serial.println(creds.mqttUser);
  Serial.print("  MQTT password : "); Serial.println(iotMasked(creds.mqttPass));
}

void runProvisioning() {
  Serial.println();
  Serial.println("=== Provisioning ===");
  Serial.println("Values are stored in this board's NVS flash, never in your source code.");
  Serial.println("Type each value and press Enter.");
  do {
    creds.wifiSsid = iotAsk("Wi-Fi SSID:");
  } while (creds.wifiSsid.length() == 0);
  creds.wifiPass = iotAsk("Wi-Fi password (leave empty for an open network):");
  do {
    creds.mqttHost = iotCleanHost(iotAsk("MQTT host (HiveMQ Cluster URL, e.g. abc123.s1.eu.hivemq.cloud):"));
  } while (creds.mqttHost.length() == 0);
  do {
    creds.mqttUser = iotAsk("MQTT username:");
  } while (creds.mqttUser.length() == 0);
  creds.mqttPass = iotAsk("MQTT password:");

  saveCredentials();
  Serial.println("Saved to NVS:");
  printCredentials();
  Serial.println("Tip: type FORGET at startup to erase them (do this before you return the kit).");
}

// ============================================================================================
// HX711 load cell: calibration stored in NVS
// ============================================================================================

float loadCalFactor() {
  prefs.begin(NVS_NAMESPACE, true);
  float f = prefs.getFloat("cal_factor", DEFAULT_CAL_FACTOR);
  prefs.end();
  if (f == 0.0f) f = DEFAULT_CAL_FACTOR;   // never divide by zero
  return f;
}

void saveCalFactor(float f) {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putFloat("cal_factor", f);
  prefs.end();
}

void initScale() {
  scale.begin(HX711_DOUT_PIN, HX711_SCK_PIN);
  scaleOk = scale.wait_ready_timeout(2000);
  if (!scaleOk) {
    Serial.println("HX711 not found (weight/raw will be null). Check wiring.");
    return;
  }
  scale.set_scale(loadCalFactor());
  scale.tare(10);   // current load becomes zero: start with the scale EMPTY
  Serial.print("HX711 OK, calibration factor ");
  Serial.println(scale.get_scale(), 4);
}

void doTare() {
  if (!scaleOk) { Serial.println("ERR HX711 not available"); return; }
  scale.tare(10);
  Serial.println("Tared (current load is now zero).");
}

// Place a known weight on the scale, then call with its value (e.g. 500 for 500 g).
void doCalibrate(float knownWeight) {
  if (!scaleOk) { Serial.println("ERR HX711 not available"); return; }
  if (knownWeight <= 0.0f) { Serial.println("ERR usage: CAL <known weight > 0>"); return; }
  long raw = scale.read_average(15);
  float factor = (float)(raw - scale.get_offset()) / knownWeight;
  if (factor == 0.0f) { Serial.println("ERR no change from tare. Is the weight on the scale?"); return; }
  scale.set_scale(factor);
  saveCalFactor(factor);
  Serial.print("Calibrated: factor "); Serial.print(factor, 4);
  Serial.println(" (saved to NVS)");
}

// ============================================================================================
// MQTT over TLS
// ============================================================================================

void configureMqtt() {
  // WARNING: setInsecure() encrypts the connection but does NOT verify the broker's
  // certificate, so a man-in-the-middle could impersonate the broker. Fine for a lab,
  // not for production (use net.setCACert() with the real root CA there).
  net.setInsecure();
  mqtt.setServer(creds.mqttHost.c_str(), MQTT_PORT);
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(512);
}

const char* mqttStateText(int s) {
  switch (s) {
    case MQTT_CONNECTION_TIMEOUT:      return "-4 CONNECTION_TIMEOUT (no answer: host/port/firewall?)";
    case MQTT_CONNECTION_LOST:         return "-3 CONNECTION_LOST (network dropped)";
    case MQTT_CONNECT_FAILED:          return "-2 CONNECT_FAILED (TCP/TLS failed: host name? Wi-Fi blocks 8883?)";
    case MQTT_DISCONNECTED:            return "-1 DISCONNECTED";
    case MQTT_CONNECTED:               return "0 CONNECTED";
    case MQTT_CONNECT_BAD_PROTOCOL:    return "1 BAD_PROTOCOL";
    case MQTT_CONNECT_BAD_CLIENT_ID:   return "2 BAD_CLIENT_ID";
    case MQTT_CONNECT_UNAVAILABLE:     return "3 UNAVAILABLE (broker busy)";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "4 BAD_CREDENTIALS (username/password)";
    case MQTT_CONNECT_UNAUTHORIZED:    return "5 UNAUTHORIZED (credential lacks permission)";
    default:                           return "unknown";
  }
}

bool mqttConnect() {
  Serial.print("MQTT: connecting to ");
  Serial.print(creds.mqttHost);
  Serial.print(":");
  Serial.print(MQTT_PORT);
  Serial.print(" as ");
  Serial.println(clientId);

  // Connect with a Last Will ("offline", QoS 1, retained), then announce "online".
  if (!mqtt.connect(clientId.c_str(), creds.mqttUser.c_str(), creds.mqttPass.c_str(),
                    TOPIC_STATUS.c_str(), 1, true, "offline")) {
    return false;
  }

  mqtt.publish(TOPIC_STATUS.c_str(), "online", true);
  return true;
}

void maintainWiFi() {
  static uint32_t lastBegin = 0;
  static bool started = false, wasUp = false;
  const bool up = (WiFi.status() == WL_CONNECTED);
  if (up && !wasUp) { Serial.print("Wi-Fi: connected, IP "); Serial.println(WiFi.localIP()); }
  if (!up && wasUp) Serial.println("Wi-Fi: connection lost");
  wasUp = up;
  if (!up && (!started || millis() - lastBegin >= WIFI_RETRY_MS)) {
    started = true;
    lastBegin = millis();
    Serial.print("Wi-Fi: connecting to ");
    Serial.println(creds.wifiSsid);
    WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());
  }
}

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;

  if (millis() - lastMqttTry < backoffMs) return;   // not time yet, do NOT block
  lastMqttTry = millis();

  if (mqttConnect()) {
    Serial.println("MQTT: connected");
    backoffMs = BACKOFF_START_MS;
    reconnects++;
  } else {
    Serial.print("MQTT: failed, state ");
    Serial.println(mqttStateText(mqtt.state()));
    backoffMs = min(backoffMs * 2, BACKOFF_MAX_MS) + (millis() % 500);
  }
}

// Read the load cell and publish one JSON message. Returns true if PubSubClient accepted it.
// Example payload:
//   {"seq":42,"weight":501.37,"raw":-123456,"rssi":-61,"uptime_s":420}
bool publishTelemetry() {
  if (!mqtt.connected()) return false;

  char raw[16] = "null", weight[16] = "null";   // JSON null if the HX711 is missing/not ready
  if (scaleOk && scale.wait_ready_timeout(300)) {
    long r = scale.read_average(10);            // 10 samples, same as get_units(10); ~1 s at 10 SPS
    snprintf(raw, sizeof raw, "%ld", r);
    float w = (float)(r - scale.get_offset()) / scale.get_scale();
    snprintf(weight, sizeof weight, "%.2f", w);
  }

  char buf[192];
  int n = snprintf(buf, sizeof buf,
                   "{\"seq\":%lu,\"weight\":%s,\"raw\":%s,\"rssi\":%d,\"uptime_s\":%lu}",
                   (unsigned long)(++seqNo), weight, raw,
                   (int)WiFi.RSSI(), (unsigned long)(millis() / 1000));
  if (n < 0 || n >= (int)sizeof buf) return false;

  Serial.println(buf);
  return mqtt.publish(TOPIC_TELEMETRY.c_str(), buf, false);
}

// ============================================================================================
// Serial console
// ============================================================================================

void printHelp() {
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | TARE | CAL <weight> | PROVISION | FORGET");
}

void printStatus() {
  Serial.print("Team "); Serial.print(TEAM_ID); Serial.print("  client id "); Serial.println(clientId);
  printCredentials();
  Serial.print("  Wi-Fi: "); Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttStateText(mqtt.state()));
  Serial.print("  HX711: "); Serial.print(scaleOk ? "OK, factor " : "not found");
  if (scaleOk) Serial.print(scale.get_scale(), 4);
  Serial.println();
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);
  Serial.print("  reconnects: "); Serial.println(reconnects);
  Serial.print("  period: "); Serial.print(PERIOD_MS); Serial.println(" ms");
}

void goOfflineCleanly() {
  if (mqtt.connected()) {
    mqtt.publish(TOPIC_STATUS.c_str(), "offline", true);
    mqtt.disconnect();
  }
}

void handleCommand(String line) {
  line.trim();
  line.toUpperCase();
  if (line.length() == 0) return;
  if (line == "HELP")   { printHelp(); return; }
  if (line == "STATUS") { printStatus(); return; }
  if (line == "TARE")   { doTare(); return; }
  if (line.startsWith("CAL")) { doCalibrate(line.substring(3).toFloat()); return; }
  if (line == "PUB") {
    if (!mqtt.connected()) { Serial.println("ERR not connected to the broker"); return; }
    if (publishTelemetry()) pubOk++; else pubFail++;
    return;
  }
  if (line == "FORGET") { goOfflineCleanly(); forgetCredentials(); Serial.println("Rebooting..."); ESP.restart(); return; }
  if (line == "PROVISION") { goOfflineCleanly(); runProvisioning(); Serial.println("Rebooting..."); ESP.restart(); return; }
  Serial.println("ERR unknown command. Type HELP");
}

void pollConsole() {
  static String buf;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleCommand(buf); buf = ""; continue; }
    if (buf.length() < 60) buf += c;
  }
}

// ============================================================================================

void setup() {
  iotStartSerial("HX711 Cloud Communication");

  // Same as the working HX711 sketch: run the CPU at 80 MHz. At 240 MHz the library's
  // bit-banged clock is too fast for the HX711 and the readings come out wrong.
  // Done before Wi-Fi starts; Wi-Fi works fine at 80 MHz.
  rtc_cpu_freq_config_t config;
  rtc_clk_cpu_freq_get_config(&config);
  rtc_clk_cpu_freq_to_config(RTC_CPU_FREQ_80M, &config);
  rtc_clk_cpu_freq_set_config_fast(&config);

  iotInitI2C();
  iotInitSPI();
  iotInitDisplay();

  uint64_t chip = ESP.getEfuseMac();
  char idbuf[32];
  snprintf(idbuf, sizeof idbuf, "iot-%s-%08lX", TEAM_ID, (unsigned long)(chip & 0xFFFFFFFF));
  clientId = idbuf;

  Serial.println("Type PROVISION (new credentials) or FORGET (erase) within 3 s...");
  iotDisplayLines("HX711 cloud", "PROVISION/FORGET?", "(3 s, Serial)");
  String cmd = iotReadLine(3000);
  cmd.toUpperCase();
  if (cmd == "FORGET") forgetCredentials();

  bool haveCreds = loadCredentials();
  if (cmd == "PROVISION" || !haveCreds) {
    if (!haveCreds) Serial.println("No credentials in NVS yet.");
    iotDisplayLines("HX711 cloud", "Provisioning:", "use Serial Monitor");
    runProvisioning();
  } else {
    Serial.println("Credentials loaded from NVS:");
    printCredentials();
  }

  initScale();   // keep the scale empty while this runs: it tares

  WiFi.mode(WIFI_STA);
  configureMqtt();
  printHelp();
}

void loop() {
  pollConsole();
  maintainWiFi();
  maintainMqtt();
  mqtt.loop();   // EVERY pass: sends keepalive pings, reads incoming packets

  static uint32_t lastPub = 0;
  if (iotEvery(PERIOD_MS, lastPub)) {
    if (mqtt.connected()) {
      if (publishTelemetry()) pubOk++; else pubFail++;
    }
  }

  static uint32_t lastDraw = 0;
  if (iotEvery(1000, lastDraw)) {
    const bool w = (WiFi.status() == WL_CONNECTED);
    String t = "no HX711";
    if (scaleOk && scale.is_ready()) t = String(scale.get_units(1), 1);
    iotDisplayLines(String("HX711  ") + TEAM_ID,
                    w ? "WiFi " + String((int)WiFi.RSSI()) + " dBm" : String("WiFi: down"),
                    mqtt.connected() ? String("MQTT: online") : String("MQTT: retrying"),
                    t + "  sent " + String((unsigned long)pubOk));
  }
}
