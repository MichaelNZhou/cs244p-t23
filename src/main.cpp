#include <Arduino.h>
#include "soc/rtc.h"        // needed to lower the CPU clock to 80 MHz for the HX711 (see setup)
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <Wire.h>
#include <HX711.h>          // "HX711 Arduino Library" by Bogdan Necula (bogde)
#include <SparkFun_ATECCX08a_Arduino_Library.h>   // ATECC608A secure element (device key in slot 0)
#include <mbedtls/md.h>                           // SHA-256 of each payload before the chip signs it
#include "iot_common.h"
#include "iot_display.h"
#include "iot_provision.h"
#include "iot_ca_certs.h"   // BROKER_CA_PEM (the broker's root CA) and WRONG_CA_PEM (for the CA WRONG test)

// HX711 load cell over MQTT/TLS, with status LEDs and an OLED list of recent weights.
// Pipeline:
//   HX711 load cell --> ESP32 --(Wi-Fi, TLS, MQTT, port 8883)--> HiveMQ Cloud broker
//                                                                   |
//                              Node-RED on your laptop  <-----------+  (subscribes to iot/<TEAM_ID>/#)
//
// Topics:
//   iot/T23/telemetry   JSON incl. a timestamp "ts", every PERIOD_MS, QoS 0, not retained.
//                       These exact bytes are what gets signed.
//   iot/T23/telemetry/sig  {"seq":42,"ts":1764000000,"alg":"ES256","sig":"<128 hex = r||s>"}
//                       Published for every reading; nothing is printed to the serial terminal for it.
//   iot/T23/pubkey      <128 hex = X||Y>, retained: P-256 public key of ATECC608A slot 0
//   iot/T23/status      "online" / "offline", retained. "offline" is the Last Will.
//   iot/T23/alert       (device SUBSCRIBES) one line of plain text per dashboard alert,
//                       published by Node-RED. The newest one is shown on the OLED.
//
// Signing: every reading is hashed (SHA-256) and signed by the private key inside the ATECC608A,
// which never leaves the chip. The subscriber verifies the signature with the public key and
// rejects forged, replayed or stale readings (the timestamp is inside the signed bytes, so it
// needs the NTP clock). The code only READS the chip's configuration and never locks anything:
// a chip that is not provisioned is reported, not "fixed" (ask a TA).
//
// LEDs (same bands as the dashboard gauge):
//   GREEN   0 .. 1000 g   (also below 0)
//   ORANGE  >1000 .. 2500 g
//   RED     >2500 .. 5000 g (and above)
//   All LEDs are off if the HX711 is missing or LED mode is OFF.
//
// OLED: current weight, the last 5 readings as scrolling text (newest on top), and the latest alert text.
//
// Secrets (Wi-Fi password, MQTT password) are stored in NVS via Preferences, not in this file.
//
// Serial commands at startup:  PROVISION (re-enter credentials), FORGET (erase them)
// Serial commands while running: HELP, STATUS, PUB, TARE, CAL <weight>, LED AUTO, LED OFF,
//                                CA GOOD, CA WRONG, PUBKEY, PROVISION, FORGET
//
// Calibrating the load cell:
//   1. Remove everything from the scale and type TARE.
//   2. Place a known weight (e.g. 500 g) and type CAL 500.

// ---------------- Team settings (not secret) ----------------
#define TEAM_ID "T23"

// HX711 wiring (same pins as the working calibration sketch).
constexpr int HX711_DOUT_PIN = 32;   // VP; rewired from GPIO 16, which is the OLED DC pin
constexpr int HX711_SCK_PIN  = 33;   // rewired from GPIO 4, which is now the yellow LED

// LED wiring on the kit: LED_1 = red (GPIO 2), LED_2 = yellow (GPIO 4), LED_3 = green (GPIO 15).
constexpr int LED_RED_PIN    = 2;
constexpr int LED_ORANGE_PIN = 4;    // the yellow LED
constexpr int LED_GREEN_PIN  = 15;

// Weight bands (grams). Green <= GREEN_MAX_G < Orange <= ORANGE_MAX_G < Red. Keep in sync with the gauge.
constexpr float GREEN_MAX_G  = 1000.0f;
constexpr float ORANGE_MAX_G = 2500.0f;

// OLED: iot_display.h returns the Adafruit_SSD1306 (128x64, SPI) from iotDisplay().
#define OLED iotDisplay()
constexpr uint16_t OLED_ON = 1;               // SSD1306_WHITE
constexpr uint32_t ALERT_SHOW_MS = 30000;     // how long an alert stays on the OLED

constexpr uint16_t MQTT_PORT        = 8883;
constexpr uint16_t MQTT_KEEPALIVE_S = 15;
constexpr uint32_t WIFI_RETRY_MS    = 20000;
constexpr uint32_t BACKOFF_START_MS = 1000;
constexpr uint32_t BACKOFF_MAX_MS   = 30000;
constexpr uint32_t CLOCK_WAIT_MS    = 20000;   // how long to wait for NTP before trying TLS anyway

// Publish (and graph sample) period. 2 s = 43,200 messages/day.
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

bool useWrongCa = false;       // "CA WRONG" demo: verification must make the handshake fail

const String TOPIC_TELEMETRY = String("iot/") + TEAM_ID + "/telemetry";
const String TOPIC_STATUS    = String("iot/") + TEAM_ID + "/status";
const String TOPIC_ALERT     = String("iot/") + TEAM_ID + "/alert";
const String TOPIC_SIG       = String("iot/") + TEAM_ID + "/telemetry/sig";
const String TOPIC_PUBKEY    = String("iot/") + TEAM_ID + "/pubkey";
String clientId;

HX711 scale;
bool scaleOk = false;
// Counts per unit. -28 is the divisor from the working calibration sketch.
// A factor saved in NVS by the CAL command overrides this default.
constexpr float DEFAULT_CAL_FACTOR = -28.0f;

uint32_t backoffMs   = BACKOFF_START_MS;
uint32_t lastMqttTry = 0;
uint32_t seqNo       = 0;
uint32_t pubOk = 0, pubFail = 0, reconnects = 0;

// Latest reading + the last few readings for the OLED text list.
constexpr int HIST_N = 5;          // rows of text that fit between the header and the alert area
float hist[HIST_N];
uint32_t histMs[HIST_N];         // millis() when each sample was taken
int histHead = 0, histCount = 0;     // histHead = next write index
float lastWeight = 0.0f;
bool haveWeight = false;

// LEDs
bool ledAuto = true;
int  ledLevel = -1;                  // -1 off, 0 green, 1 orange, 2 red
const char* LEVEL_NAMES[] = { "GREEN", "ORANGE", "RED" };

// Latest alert received from Node-RED
String alertText;
uint32_t alertAt = 0;
bool haveAlert = false;

ATECCX08A atecc;
bool eccSigning = false;       // true only if the chip is provisioned (locked) and we read its key
uint8_t devicePubKey[64];      // X||Y of the slot 0 key
uint32_t sigOk = 0, sigFail = 0;

// Bytes -> lowercase hex. out needs 2*len+1 chars.
void toHex(const uint8_t* data, size_t len, char* out) {
  static const char* digits = "0123456789abcdef";
  for (size_t i = 0; i < len; i++) {
    out[2 * i]     = digits[data[i] >> 4];
    out[2 * i + 1] = digits[data[i] & 0x0F];
  }
  out[2 * len] = '\0';
}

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
// LEDs
// ============================================================================================

int weightLevel(float w) {
  if (w <= GREEN_MAX_G)  return 0;
  if (w <= ORANGE_MAX_G) return 1;
  return 2;
}

void setLeds(int level) {
  ledLevel = level;
  digitalWrite(LED_GREEN_PIN,  level == 0 ? HIGH : LOW);
  digitalWrite(LED_ORANGE_PIN, level == 1 ? HIGH : LOW);
  digitalWrite(LED_RED_PIN,    level == 2 ? HIGH : LOW);
}

void initLeds() {
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_ORANGE_PIN, OUTPUT);
  pinMode(LED_RED_PIN, OUTPUT);
  setLeds(-1);
}

void updateLeds(bool valid, float w) {
  if (!ledAuto || !valid) { setLeds(-1); return; }
  setLeds(weightLevel(w));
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

// One measurement: updates the LEDs and the graph history, whether or not MQTT is up.
struct Reading { bool ok; float w; long raw; };

Reading takeReading() {
  Reading r = { false, 0.0f, 0 };
  if (scaleOk && scale.wait_ready_timeout(300)) {
    r.raw = scale.read_average(10);            // 10 samples; ~1 s at 10 SPS
    r.w   = (float)(r.raw - scale.get_offset()) / scale.get_scale();
    r.ok  = true;
    lastWeight = r.w;
    haveWeight = true;
    hist[histHead] = r.w;
    histMs[histHead] = millis();
    histHead = (histHead + 1) % HIST_N;
    if (histCount < HIST_N) histCount++;
  }
  updateLeds(r.ok, r.w);
  return r;
}

// ============================================================================================
// MQTT over TLS
// ============================================================================================

// Alerts from Node-RED arrive as one plain-text line; keep the newest for the OLED.
void onMqttMessage(char* topic, byte* payload, unsigned int len) {
  if (TOPIC_ALERT != topic) return;
  String s;
  for (unsigned int i = 0; i < len && i < 60; i++) {
    char c = (char)payload[i];
    if (c >= 32 && c < 127) s += c;            // printable ASCII only (the OLED font)
  }
  if (s.length() == 0) return;
  alertText = s;
  alertAt = millis();
  haveAlert = true;
  Serial.print("ALERT "); Serial.println(s);
}

void configureMqtt() {
  // Verify the broker: the ESP32 checks the certificate chain up to this root CA AND that the
  // certificate name matches creds.mqttHost. Certificate dates are checked too, so the clock
  // must be set first (see maintainMqtt).
  if (useWrongCa) {
    net.setCACert(WRONG_CA_PEM);
    Serial.println("TLS: using the WRONG CA (demo, the handshake must fail)");
  } else {
    net.setCACert(BROKER_CA_PEM);
    Serial.println("TLS: using the broker root CA (iot_ca_certs.h)");
  }
  mqtt.setServer(creds.mqttHost.c_str(), MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(512);
}

const char* mqttStateText(int s) {
  switch (s) {
    case MQTT_CONNECTION_TIMEOUT:      return "-4 CONNECTION_TIMEOUT (no answer: host/port/firewall?)";
    case MQTT_CONNECTION_LOST:         return "-3 CONNECTION_LOST (network dropped)";
    case MQTT_CONNECT_FAILED:          return "-2 CONNECT_FAILED (TCP/TLS failed: see the TLS error and diagnostics lines)";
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

// Called after a failed connect with state -2 (TCP/TLS never completed). Tells you WHICH step
// failed: DNS, the TCP connection, or the TLS handshake.
void diagnoseConnection() {
  Serial.println("--- connection diagnostics ---");
  Serial.print("  IP "); Serial.print(WiFi.localIP());
  Serial.print("  gateway "); Serial.print(WiFi.gatewayIP());
  Serial.print("  DNS "); Serial.println(WiFi.dnsIP());
  Serial.print("  free heap "); Serial.print(ESP.getFreeHeap());
  Serial.print(" bytes, CPU "); Serial.print(getCpuFrequencyMhz()); Serial.println(" MHz");
  Serial.print("  host \""); Serial.print(creds.mqttHost); Serial.println("\"");   // quotes reveal stray spaces

  IPAddress ip;
  if (!WiFi.hostByName(creds.mqttHost.c_str(), ip)) {
    Serial.println("  DNS: lookup FAILED -> wrong host name, or DNS is blocked on this network");
    IPAddress ip2;
    if (WiFi.hostByName("example.com", ip2)) {
      Serial.println("  DNS: example.com resolves -> the network's DNS works, so THIS host name is wrong or unknown");
    } else {
      Serial.println("  DNS: example.com ALSO fails -> no working DNS/internet on this network (captive portal? hotspot data off?)");
    }
    Serial.println("------------------------------");
    return;
  }
  Serial.print("  DNS: "); Serial.print(creds.mqttHost); Serial.print(" -> "); Serial.println(ip);

  uint32_t t0 = millis();
  bool ok = net.connect(creds.mqttHost.c_str(), MQTT_PORT);   // use the name, not the IP, so SNI is sent
  uint32_t dt = millis() - t0;
  if (ok) {
    Serial.print("  TCP+TLS OK in "); Serial.print(dt);
    Serial.println(" ms -> network and TLS are fine; look at the broker side");
    net.stop();
  } else {
    char err[100] = "";
    int e = net.lastError(err, sizeof err);
    Serial.print("  TCP/TLS FAILED after "); Serial.print(dt); Serial.print(" ms, error ");
    Serial.print(e); Serial.print(" "); Serial.println(err);
    Serial.println("  fast failure + socket error -> port 8883 blocked / captive portal; try a phone hotspot");
    Serial.println("  slow failure (~5 s or more)  -> timeout: firewall dropping packets");
    Serial.println("  handshake/cert error          -> TLS problem (CA, clock, or CPU speed)");
  }
  Serial.println("------------------------------");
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
    // Why did TLS fail? With the wrong CA or a bad clock this prints an X509 verification error.
    char err[128];
    int code = net.lastError(err, sizeof err);
    if (code != 0) {
      Serial.print("TLS error ");
      Serial.print(code);
      Serial.print(": ");
      Serial.println(err);
    }
    return false;
  }

  mqtt.publish(TOPIC_STATUS.c_str(), "online", true);
  mqtt.subscribe(TOPIC_ALERT.c_str(), 1);        // alerts for the OLED
  if (eccSigning) {
    char hex[129];
    toHex(devicePubKey, 64, hex);
    mqtt.publish(TOPIC_PUBKEY.c_str(), hex, true);   // retained, so a verifier can find it
  }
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

// Certificate validation needs the date. SNTP is started in setup(); wait for it here.
bool clockValid() { return time(nullptr) > 1700000000; }   // later than Nov 2023

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;

  if (!clockValid()) {
    static uint32_t waitStart = 0;
    static bool warned = false;
    if (waitStart == 0) {
      waitStart = millis();
      Serial.println("Clock: waiting for NTP before connecting (needed to check the certificate dates)...");
    }
    if (millis() - waitStart < CLOCK_WAIT_MS) return;
    if (!warned) {
      warned = true;
      Serial.println("Clock: NTP not available (UDP 123 blocked?), trying anyway: the TLS handshake will probably fail");
    }
  }

  if (millis() - lastMqttTry < backoffMs) return;   // not time yet, do NOT block
  lastMqttTry = millis();

  if (mqttConnect()) {
    Serial.println("MQTT: connected over TLS, broker certificate verified");
    backoffMs = BACKOFF_START_MS;
    reconnects++;
  } else {
    Serial.print("MQTT: failed, state ");
    Serial.println(mqttStateText(mqtt.state()));
    if (mqtt.state() == MQTT_CONNECT_FAILED) diagnoseConnection();
    backoffMs = min(backoffMs * 2, BACKOFF_MAX_MS) + (millis() % 500);
  }
}

// ============================================================================================
// Device key on the ATECC608A (read-only use: never write the config zone, never lock anything)
// ============================================================================================

void initSecureElement() {
  if (!atecc.begin(IoTPins::ATECC608A_ADDR, Wire, Serial)) {
    Serial.println("ATECC608A not found at 0x60 (check the Qwiic cable). Readings will NOT be signed.");
    return;
  }

  // A READ of the configuration zone: it changes nothing.
  // NEVER call writeConfigSparkFun(), lockConfig(), lockDataAndOTP(), lockDataSlot0(), lock() or
  // createNewKeyPair() here: locking is permanent and the kit is reused.
  if (!atecc.readConfigZone(false)) {
    Serial.println("ATECC608A: could not read the configuration zone. Readings will NOT be signed.");
    return;
  }

  char sn[2 * SERIAL_NUMBER_SIZE + 1];
  toHex(atecc.serialNumber, SERIAL_NUMBER_SIZE, sn);
  Serial.print("ATECC608A serial number: "); Serial.println(sn);
  Serial.print("  config locked: ");    Serial.println(atecc.configLockStatus ? "yes" : "NO");
  Serial.print("  data/OTP locked: ");  Serial.println(atecc.dataOTPLockStatus ? "yes" : "NO");
  Serial.print("  slot 0 locked: ");    Serial.println(atecc.slot0LockStatus ? "yes" : "NO");

  if (!atecc.configLockStatus || !atecc.dataOTPLockStatus) {
    Serial.println("ATECC608A NOT PROVISIONED - ask a TA (do not lock it yourself). Readings will NOT be signed.");
    return;
  }

  // Computes the public half of the slot 0 key; the private key never leaves the chip.
  if (!atecc.generatePublicKey(0, false)) {
    Serial.println("ATECC608A: could not read the slot 0 public key. Readings will NOT be signed.");
    return;
  }
  memcpy(devicePubKey, atecc.publicKey64Bytes, sizeof(devicePubKey));

  char hex[129];
  toHex(devicePubKey, sizeof(devicePubKey), hex);
  Serial.print("ATECC608A public key (X||Y), pin this in Node-RED: "); Serial.println(hex);
  eccSigning = true;
}

// Sign the exact payload bytes (SHA-256, then ECDSA P-256 inside the chip). sigHex needs 129 chars.
// The 64-byte signature is r||s. Returns false on any error.
bool signPayload(const char* payload, char* sigHex) {
  uint8_t digest[32];
  if (mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                 (const unsigned char*)payload, strlen(payload), digest) != 0) {
    return false;
  }
  if (!atecc.createSignature(digest, 0)) return false;
  toHex(atecc.signature, 64, sigHex);
  return true;
}

// ============================================================================================
// Telemetry
// ============================================================================================

// Take one reading (always: it drives the LEDs and the OLED graph), then publish it if MQTT is up.
// Example payload:
//   {"seq":42,"ts":1764000000,"weight":501.37,"raw":-123456,"rssi":-61,"uptime_s":420}
// Returns true if PubSubClient accepted the telemetry message.
bool publishTelemetry() {
  Reading r = takeReading();
  if (!mqtt.connected()) return false;
  if (!clockValid()) {   // the timestamp is part of the signed data: never publish a wrong one
    Serial.println("ERR clock not set yet (NTP): not publishing");
    return false;
  }

  char raw[16] = "null", weight[16] = "null";   // JSON null if the HX711 is missing/not ready
  if (r.ok) {
    snprintf(raw, sizeof raw, "%ld", r.raw);
    snprintf(weight, sizeof weight, "%.2f", r.w);
  }

  const unsigned long seq = ++seqNo;
  const unsigned long ts  = (unsigned long)time(nullptr);   // UTC seconds, from NTP

  char buf[192];
  int n = snprintf(buf, sizeof buf,
                   "{\"seq\":%lu,\"ts\":%lu,\"weight\":%s,\"raw\":%s,\"rssi\":%d,\"uptime_s\":%lu}",
                   seq, ts, weight, raw, (int)WiFi.RSSI(), (unsigned long)(millis() / 1000));
  if (n < 0 || n >= (int)sizeof buf) return false;

  bool ok = mqtt.publish(TOPIC_TELEMETRY.c_str(), buf, false);
  if (!ok) Serial.println("PUB FAILED");   // no per-message print on success

  if (ok && eccSigning) {
    char sigHex[129];
    if (signPayload(buf, sigHex)) {
      char sigMsg[256];
      snprintf(sigMsg, sizeof sigMsg, "{\"seq\":%lu,\"ts\":%lu,\"alg\":\"ES256\",\"sig\":\"%s\"}",
               seq, ts, sigHex);
      mqtt.publish(TOPIC_SIG.c_str(), sigMsg, false);
      sigOk++;
    } else {
      Serial.println("SIG FAILED (ATECC608A did not sign)");
      sigFail++;
    }
  }
  return ok;
}

// ============================================================================================
// OLED: scrolling list of recent weights + latest alert
// ============================================================================================

// i = 0 is the NEWEST stored sample, i = 1 the one before it, ...
int histIndex(int i) { return (histHead - 1 - i + 2 * HIST_N) % HIST_N; }

void drawOled() {
  OLED.clearDisplay();
  OLED.setTextSize(1);
  OLED.setTextColor(OLED_ON);

  // Header (y 0): current weight and link state.
  OLED.setCursor(0, 0);
  if (haveWeight) { OLED.print(lastWeight, 1); OLED.print(" g"); } else OLED.print("no HX711");
  OLED.setCursor(84, 0);
  OLED.print(mqtt.connected() ? "MQTT ok" : "MQTT --");

  // Recent weights, newest on top; each new sample pushes the older ones down a row (y 9..41).
  for (int i = 0; i < histCount; i++) {
    const int idx = histIndex(i);
    char line[24];
    const uint32_t ageS = (millis() - histMs[idx]) / 1000;
    if (ageS == 0) snprintf(line, sizeof line, "%8.1f g    now", hist[idx]);
    else           snprintf(line, sizeof line, "%8.1f g   -%lus", hist[idx], (unsigned long)ageS);
    OLED.setCursor(0, 9 + 8 * i);
    OLED.print(line);
  }

  // Bottom 16 px: the latest alert if it is recent, otherwise the LED colour and publish count.
  if (haveAlert && millis() - alertAt < ALERT_SHOW_MS) {
    OLED.setCursor(0, 48); OLED.print(alertText.substring(0, 21));
    OLED.setCursor(0, 56); OLED.print(alertText.substring(21, 42));
  } else {
    OLED.setCursor(0, 48);
    OLED.print("LED: "); OLED.print(ledLevel >= 0 ? LEVEL_NAMES[ledLevel] : "off");
    OLED.setCursor(0, 56);
    OLED.print("Published: "); OLED.print((unsigned long)pubOk);
  }
  OLED.display();
}

// ============================================================================================
// Serial console
// ============================================================================================

void printHelp() {
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | TARE | CAL <weight> | LED AUTO | LED OFF | CA GOOD | CA WRONG | PUBKEY | PROVISION | FORGET");
}

void printStatus() {
  Serial.print("Team "); Serial.print(TEAM_ID); Serial.print("  client id "); Serial.println(clientId);
  printCredentials();
  Serial.print("  Wi-Fi: "); Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttStateText(mqtt.state()));
  Serial.print("  TLS CA: "); Serial.println(useWrongCa ? "WRONG CA (demo)" : "broker root CA");
  Serial.print("  clock : "); Serial.println(clockValid() ? "set (NTP)" : "NOT set");
  Serial.print("  signing: "); Serial.println(eccSigning ? "ATECC608A slot 0 (ES256)" : "OFF: readings are UNSIGNED");
  Serial.print("  signed ok/failed: "); Serial.print(sigOk); Serial.print("/"); Serial.println(sigFail);
  Serial.print("  LEDs  : "); Serial.print(ledAuto ? "AUTO" : "OFF");
  Serial.print(", now "); Serial.println(ledLevel >= 0 ? LEVEL_NAMES[ledLevel] : "off");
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
  if (line == "PUBKEY") {
    if (!eccSigning) { Serial.println("ERR no device key (chip missing or not provisioned)"); return; }
    char hex[129];
    toHex(devicePubKey, sizeof(devicePubKey), hex);
    Serial.println(hex);
    return;
  }
  if (line == "LED AUTO") { ledAuto = true;  updateLeds(haveWeight, lastWeight); Serial.println("OK LEDs follow the weight"); return; }
  if (line == "LED OFF")  { ledAuto = false; setLeds(-1); Serial.println("OK LEDs off"); return; }
  if (line == "CA WRONG" || line == "CA GOOD") {
    useWrongCa = (line == "CA WRONG");
    goOfflineCleanly();
    net.stop();
    configureMqtt();
    backoffMs = BACKOFF_START_MS;
    lastMqttTry = millis() - backoffMs;   // try again right away
    Serial.println("OK reconnecting with the selected CA");
    return;
  }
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

  // Run the CPU at 80 MHz: at 240 MHz the library's bit-banged clock is too fast for the HX711.
  // Done before Wi-Fi starts; Wi-Fi works fine at 80 MHz.
  rtc_cpu_freq_config_t config;
  rtc_clk_cpu_freq_get_config(&config);
  rtc_clk_cpu_freq_to_config(RTC_CPU_FREQ_80M, &config);
  rtc_clk_cpu_freq_set_config_fast(&config);

  initLeds();
  iotInitI2C();
  iotInitSPI();
  iotInitDisplay();
  initSecureElement();   // I2C stays at the default 100 kHz: the ATECC608A wake-up pulse relies on it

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
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");   // UTC; needed to validate certificate dates
  configureMqtt();
  printHelp();
}

void loop() {
  pollConsole();
  maintainWiFi();
  maintainMqtt();
  mqtt.loop();   // EVERY pass: sends keepalive pings, reads incoming packets (incl. alerts)

  // Sample every period (LEDs + graph keep working offline); publish only when connected.
  static uint32_t lastPub = 0;
  if (iotEvery(PERIOD_MS, lastPub)) {
    const bool wasConnected = mqtt.connected();
    const bool ok = publishTelemetry();
    if (wasConnected) { if (ok) pubOk++; else pubFail++; }
  }

  static uint32_t lastDraw = 0;
  if (iotEvery(1000, lastDraw)) drawOled();
}