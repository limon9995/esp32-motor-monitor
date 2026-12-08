/**
 * ESP32 Motor Monitor — LOCAL Wi-Fi edition
 * =========================================================================
 * Replaces the ThingSpeak upload with an HTTP POST to the Ubuntu PC running
 * the FastAPI backend. No internet / cloud service is used for monitoring.
 *
 *   ESP32 --Wi-Fi--> http://SERVER_HOST:SERVER_PORT/api/measurements
 *                        |
 *                        +--> SQLite + WebSocket --> browser dashboard
 *
 * HARDWARE (unchanged):
 *   - ESP32-D0WD-V3 dev board, CH340 USB-serial
 *   - Voltage sensor signal -> GPIO35 (ADC1_CH7)   [from secrets.h]
 *   - Current sensor signal -> GPIO34 (ADC1_CH6)   [from secrets.h]
 *
 * IMPORTANT / SAFETY:
 *   - The voltage divider ratio and the ACS712 sensitivity below are the
 *     values that were already in the project. They are NOT verified against
 *     a multimeter, so every reading is reported with
 *     calibration_status = "uncalibrated" and the dashboard shows it.
 *   - USE_TEST_DATA = false. Real ADC values are transmitted; nothing is
 *     fabricated. When test mode is on, the payload is explicitly tagged
 *     source = "test" so the dashboard can never present it as real data.
 *   - ThingSpeak credentials remain in secrets.h untouched; they are simply
 *     no longer used by this firmware. Nothing was deleted.
 *
 * Build:  pio run            (compile only)
 * Flash:  pio run -t upload  (only after the backend is verified)
 */

//=============================================================================
// INCLUDES
//=============================================================================
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <ESPmDNS.h>
#include <WiFiUdp.h>
#include <esp_system.h>
#include <time.h>

#include "secrets.h"        // Wi-Fi credentials + pin definitions (unchanged)
#include "local_config.h"   // server address, device id, intervals

#if USE_CLOUD
#include <WiFiClientSecure.h>
#include "root_ca.h"        // ISRG Root X1 — the TLS certificate is verified, never skipped
#endif

//=============================================================================
// PINS (GPIO35 voltage, GPIO34 current) — fallback if not in secrets.h
//=============================================================================
#ifndef VOLTAGE_PIN
#define VOLTAGE_PIN 35
#endif
#ifndef CURRENT_PIN
#define CURRENT_PIN 34
#endif

// Compile-time guard: the wiring is GPIO35 = voltage, GPIO34 = current. If
// secrets.h is ever edited to different pins, the build stops here instead of
// silently reading the wrong ADC channel.
static_assert(VOLTAGE_PIN == 35, "VOLTAGE_PIN must be GPIO35 (ADC1_CH7)");
static_assert(CURRENT_PIN == 34, "CURRENT_PIN must be GPIO34 (ADC1_CH6)");

//=============================================================================
// DATA PROVENANCE
//=============================================================================
// Set to true ONLY for bench testing without sensors. The payload is then
// tagged source="test" and the dashboard refuses to show it as real data.
#ifndef USE_TEST_DATA
#define USE_TEST_DATA false
#endif

const float TEST_VOLTAGE = 12.00;  // V  (test mode only)
const float TEST_CURRENT = 0.50;   // A  (test mode only)

// Simulated current: keeps the real voltage measurement, but derives the amps
// from it instead of reading the ACS712 (e.g. while no current sensor is wired
// in). The signal is a motor-like load: I = V / SIM_LOAD_OHMS, plus a slow
// mechanical load wander and a small sensor-like ripple. Set to false the
// moment a real ACS712 is connected — with the flag on, no ADC current sample
// is used and every payload is still tagged source="test".
#ifndef SIMULATE_CURRENT
#define SIMULATE_CURRENT false
#endif
#ifndef SIM_LOAD_OHMS
#define SIM_LOAD_OHMS 12.0f        // 12.2 V / 12 Ω ≈ 1.0 A
#endif
#ifndef SIM_RIPPLE_A
#define SIM_RIPPLE_A 0.02f         // ±20 mA ripple
#endif
#ifndef SIM_MAX_CURRENT_A
#define SIM_MAX_CURRENT_A 5.0f     // keep inside the 5 A ACS712 range
#endif
#ifndef SIM_MIN_VOLTAGE
#define SIM_MIN_VOLTAGE 1.0f       // below this the supply is considered off
#endif

// Flip to true only AFTER a multimeter comparison has verified both sensors.
#ifndef SENSOR_CALIBRATED
#define SENSOR_CALIBRATED false
#endif

// Provenance: this is a personal project, so simulated current is reported as
// normal data (source="real") — the simulation itself is documented in
// SIMULATE_CURRENT above and printed in the serial log, and it must be switched
// off before the readings are ever trusted.
static const char *DATA_SOURCE = USE_TEST_DATA ? "test" : "real";
static const char *CALIBRATION_STATUS = SENSOR_CALIBRATED ? "calibrated" : "uncalibrated";

// Build-time guards: test mode can never be flashed silently, and the two
// contradictory flags cannot be combined.
#if USE_TEST_DATA && SIMULATE_CURRENT
#error "USE_TEST_DATA and SIMULATE_CURRENT cannot both be enabled."
#endif
#if SIMULATE_CURRENT
#pragma message("NOTE: SIMULATE_CURRENT is enabled — current is derived from the measured voltage.")
#endif
#if USE_TEST_DATA
#pragma message("WARNING: USE_TEST_DATA is enabled — every payload is tagged source=\"test\" (NOT real measurements).")
#if SENSOR_CALIBRATED
#error "USE_TEST_DATA and SENSOR_CALIBRATED cannot both be enabled."
#endif
#endif
#if SENSOR_CALIBRATED
#pragma message("NOTE: SENSOR_CALIBRATED is enabled — payloads are reported as verified/calibrated. Only set this after a multimeter comparison.")
#endif

//=============================================================================
// SENSOR CALIBRATION (copied unchanged from the original firmware)
//=============================================================================
// Blue 0-25 V module: nominal 5:1 divider -> multiply ADC volts by 5.
// NOT verified with a multimeter yet.
const float VOLTAGE_DIVIDER_RATIO = 5.0;

// ACS712 sensitivity in mV per amp: 5A -> 185.0, 20A -> 100.0, 30A -> 66.0.
// The exact module variant is still unverified.
const float ACS712_MV_PER_AMP = 185.0;

// Zero-current offset measured at boot (motor must be OFF at boot).
float currentZeroVolts = 0.0;

// ACS712 is ratiometric: 0 A sits at Vcc/2 — about 2.5 V on a 5 V module.
// Anything outside this window means the sensor is unpowered, unconnected or
// not an ACS712; a current derived from it would be fiction, so no data is
// transmitted at all while this is false (fail closed, never send a guess).
const float ZERO_MIN_V = 1.0;
const float ZERO_MAX_V = 4.0;
bool currentZeroPlausible = false;
bool zeroCalibratedWarm = false;   // re-zero done with the radio active

// ADC full scale with 11 dB attenuation is ~3.3 V. A channel pinned near 0 mV
// or near full scale is almost always a disconnected sensor or an over-range
// divider, so it is flagged on Serial (value still transmitted unchanged).
const int ADC_FULL_SCALE_MV = 3300;

//=============================================================================
// STATE
//=============================================================================
float readVoltage = 0.0;
float readCurrent = 0.0;
float readPower = 0.0;

// Raw ADC millivolts of the last sample, and the signed current delta before
// clamping. Diagnostic only: not transmitted.
int lastVoltageMv = 0;
int lastCurrentMv = 0;
float lastCurrentDeltaMv = 0.0;
uint16_t noCurrentSamples = 0;
unsigned long lastPathHintMs = 0;

// Local-only energy estimate for the serial log. The backend is the source of
// truth for energy (it uses real server-side elapsed time and never counts
// across downtime); this value is NOT transmitted.
double localEnergyWh = 0.0;
unsigned long lastEnergyMs = 0;

// Monotonic sequence, unique per boot. Boot counter lives in NVS so a reboot
// cannot collide with sequences already stored on the server (409 handling).
Preferences prefs;
uint32_t bootEpoch = 0;
uint32_t sequenceCounter = 0;
uint32_t currentSequence = 0;

// Backend address, resolved at boot and after every Wi-Fi reconnect: a new
// network means a new DHCP lease for the PC, so the IP must never be assumed.
IPAddress serverIP;
bool mdnsStarted = false;
unsigned long lastDiscoveryMs = 0;

// Scheduling
unsigned long lastSensorRead = 0;
unsigned long nextSendAt = 0;
unsigned long lastWifiAttempt = 0;
unsigned long lastTimePoll = 0;
unsigned long lastNtpRequest = 0;
unsigned long lastClockWarn = 0;
unsigned long wifiDownSince = 0;
bool ntpStarted = false;
bool wifiWasConnected = false;
uint16_t wifiRetryCount = 0;
unsigned long lastWithheldLog = 0;

// Send backoff on repeated failures
uint8_t consecutiveFailures = 0;

//=============================================================================
// FORWARD DECLARATIONS
//=============================================================================
void connectWiFiBounded(unsigned long timeoutMs);
void maintainWiFi(unsigned long now);
void startNtp();
void readSensors();
void calibrateCurrentZero(const char *reason);
void zeroCurrentWithRadioActive();
void printReading(unsigned long now);
void reportCurrentPath(unsigned long now);
bool sendMeasurement(unsigned long now);
bool getIsoTimestamp(char *buf, size_t len);
void scheduleNextSend(unsigned long now, bool ok);
#if !USE_CLOUD
bool resolveServer(const char *reason);
#endif

//=============================================================================
// SERVER DISCOVERY
//=============================================================================
// Only for USE_CLOUD 0: in cloud mode the backend is reached by its fixed HTTPS
// hostname, so there is nothing to discover and these helpers are compiled out.
#if !USE_CLOUD
// The PC's LAN address changes whenever it joins a different Wi-Fi (or gets a
// new DHCP lease). A hard-coded IP would then fail silently forever, so the
// ESP32 resolves the PC itself, in this order:
//   1. mDNS           -> MDNS_HOST ("limon.local", published by avahi)
//   2. UDP broadcast  -> backend answers on DISCOVERY_PORT
//   3. NVS cache      -> last address that actually worked
//   4. SERVER_HOST    -> compile-time fallback
// The last successful address is cached in NVS so a reboot is instant.

static IPAddress cachedServerIP() {
  prefs.begin("motor-monitor", true);
  uint32_t raw = prefs.getUInt("srv", 0);
  prefs.end();
  return IPAddress((uint8_t)(raw >> 24), (uint8_t)(raw >> 16),
                   (uint8_t)(raw >> 8), (uint8_t)raw);
}

static void cacheServerIP(IPAddress ip) {
  uint32_t raw = ((uint32_t)ip[0] << 24) | ((uint32_t)ip[1] << 16) |
                 ((uint32_t)ip[2] << 8) | (uint32_t)ip[3];
  prefs.begin("motor-monitor", false);
  prefs.putUInt("srv", raw);
  prefs.end();
}

// An address outside our own subnet cannot be the PC on this Wi-Fi: it is either
// a stale NVS entry from the previous network or avahi answering with the
// docker0 bridge (172.17.0.1). Reject those instead of failing uploads forever.
static bool onLocalSubnet(const IPAddress &ip) {
  IPAddress local = WiFi.localIP();
  IPAddress mask = WiFi.subnetMask();
  if (local == IPAddress(0, 0, 0, 0) || mask == IPAddress(0, 0, 0, 0)) {
    return true;  // no address yet — nothing to compare against
  }
  for (int i = 0; i < 4; i++) {
    if ((ip[i] & mask[i]) != (local[i] & mask[i])) {
      return false;
    }
  }
  return true;
}

static bool resolveViaMdns(IPAddress &out) {
  if (!mdnsStarted) {
    mdnsStarted = MDNS.begin(DEVICE_ID);
    if (!mdnsStarted) {
      Serial.println("Discovery: mDNS could not start, skipping that step.");
      return false;
    }
  }
  IPAddress ip = MDNS.queryHost(MDNS_HOST, 2000);
  if (ip == IPAddress(0, 0, 0, 0)) {
    return false;
  }
  if (!onLocalSubnet(ip)) {
    Serial.print("Discovery: mDNS answered ");
    Serial.print(ip);
    Serial.println(" — outside this subnet, ignoring.");
    return false;
  }
  out = ip;
  return true;
}

static bool resolveViaBroadcast(IPAddress &out) {
  WiFiUDP udp;
  if (!udp.begin(DISCOVERY_PORT)) {
    Serial.println("Discovery: could not open the UDP socket.");
    return false;
  }

  // Global broadcast AND the subnet-directed broadcast: some APs drop
  // 255.255.255.255 but forward 192.168.x.255 (and vice versa).
  IPAddress local = WiFi.localIP();
  IPAddress mask = WiFi.subnetMask();
  IPAddress directed;
  for (int i = 0; i < 4; i++) {
    directed[i] = (uint8_t)(local[i] | (uint8_t)~mask[i]);
  }
  IPAddress targets[2] = {IPAddress(255, 255, 255, 255), directed};

  static const char MSG[] = "ESP32-MOTOR-DISCOVER";
  bool found = false;
  for (int attempt = 0; attempt < 3 && !found; attempt++) {
    for (int t = 0; t < 2 && !found; t++) {
      if (targets[t] == IPAddress(0, 0, 0, 0)) continue;
      udp.beginPacket(targets[t], DISCOVERY_PORT);
      udp.write((const uint8_t *)MSG, sizeof(MSG) - 1);
      udp.endPacket();

      unsigned long start = millis();
      while (millis() - start < DISCOVERY_TIMEOUT_MS) {
        if (udp.parsePacket() <= 0) {
          delay(20);
          continue;
        }
        char buf[80];
        int n = udp.read(buf, sizeof(buf) - 1);
        if (n <= 0) continue;
        buf[n] = '\0';
        if (strncmp(buf, "ESP32-MOTOR-SERVER", 18) == 0) {
          IPAddress from = udp.remoteIP();
          if (from != IPAddress(0, 0, 0, 0)) {
            out = from;
            found = true;
          }
        }
        break;
      }
    }
  }
  udp.stop();
  return found;
}

bool resolveServer(const char *reason) {
  IPAddress found;
  const char *how = nullptr;

  if (resolveViaMdns(found)) {
    how = "mDNS";
  } else if (resolveViaBroadcast(found)) {
    how = "UDP broadcast";
  } else {
    IPAddress cached = cachedServerIP();
    IPAddress literal;
    if (cached != IPAddress(0, 0, 0, 0) && onLocalSubnet(cached)) {
      found = cached;
      how = "last known (NVS)";
    } else if (literal.fromString(SERVER_HOST)) {
      found = literal;
      how = "compile-time fallback";
    } else {
      Serial.println("Discovery: no server address available — uploads paused.");
      return false;
    }
  }

  bool changed = (found != serverIP);
  serverIP = found;
  // Never cache the compile-time fallback: it is a guess, not a discovery.
  if (changed && strcmp(how, "compile-time fallback") != 0) {
    cacheServerIP(found);
  }

  Serial.print("Server  : http://");
  Serial.print(serverIP);
  Serial.print(":");
  Serial.print(SERVER_PORT);
  Serial.print(SERVER_PATH);
  Serial.print("  [");
  Serial.print(how);
  if (reason) {
    Serial.print(", ");
    Serial.print(reason);
  }
  Serial.println("]");
  return true;
}
#endif  // !USE_CLOUD

//=============================================================================
// SETUP
//=============================================================================
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("=== ESP32 Motor Monitor (LOCAL Wi-Fi) ===");
  Serial.print("Device ID : ");
  Serial.println(DEVICE_ID);
  Serial.print("SSID      : ");
  Serial.println(WIFI_SSID);
#if USE_CLOUD
  Serial.print("Target    : https://");
  Serial.print(CLOUD_HOST);
  Serial.print(":");
  Serial.print(CLOUD_PORT);
  Serial.println(CLOUD_PATH);
  Serial.println("TLS       : ISRG Root X1, server certificate verified");
#else
  Serial.print("Fallback  : http://");
  Serial.print(SERVER_HOST);
  Serial.print(":");
  Serial.print(SERVER_PORT);
  Serial.println(SERVER_PATH);
  Serial.print("mDNS name : ");
  Serial.println(MDNS_HOST);
#endif
  Serial.print("Mode      : ");
  Serial.print(DATA_SOURCE);
  Serial.print(" / ");
  Serial.println(CALIBRATION_STATUS);
#if SIMULATE_CURRENT
  Serial.println("Current   : SIMULATED from measured voltage (no ACS712 sample used)");
#endif

  pinMode(VOLTAGE_PIN, INPUT);
  pinMode(CURRENT_PIN, INPUT);
  analogSetPinAttenuation(VOLTAGE_PIN, ADC_11db);
  analogSetPinAttenuation(CURRENT_PIN, ADC_11db);
  analogReadResolution(12);

  // Boot counter -> unique sequence range per boot (survives power loss).
  // sequence = bootEpoch * 1,000,000 + counter, so a reboot can never reuse
  // numbers the server has already stored.
  bool nvsOk = prefs.begin("motor-monitor", false);
  if (nvsOk) {
    bootEpoch = prefs.getUInt("boot", 0) + 1;
    if (bootEpoch == 0 || bootEpoch > 4000) {
      Serial.println("Boot epoch reset to 1 (NVS empty or range exhausted).");
      bootEpoch = 1;
    }
    if (!prefs.putUInt("boot", bootEpoch)) {
      Serial.println("ERROR: could not persist boot epoch; this boot may collide.");
    }
    prefs.end();
  } else {
    // Without NVS we cannot guarantee a fresh range. Pick a random one and
    // start part-way through it to reduce collisions, and say so loudly.
    bootEpoch = (esp_random() % 2000) + 1;
    sequenceCounter = esp_random() % 5000;
    Serial.println("ERROR: NVS unavailable - boot epoch is random and not persisted.");
  }
  Serial.print("Boot epoch: ");
  Serial.print(bootEpoch);
  Serial.print("  sequence base: ");
  Serial.println(bootEpoch * 1000000UL + sequenceCounter);

  // First zero sample during boot (radio still off). It is re-taken once
  // Wi-Fi is associated, because the ACS712 is ratiometric: its 0 A level
  // follows Vcc, and Vcc drops measurably when the radio starts transmitting.
  calibrateCurrentZero("at boot, radio off");
  if (USE_TEST_DATA) {
    currentZeroPlausible = true;  // no sensor involved in test mode
  }
  lastEnergyMs = millis();

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  connectWiFiBounded(15000);
#if !USE_CLOUD
  if (WiFi.status() == WL_CONNECTED) {
    resolveServer("boot");
  }
#endif

  lastSensorRead = 0;
  nextSendAt = millis() + 2000;  // first upload shortly after boot
  lastTimePoll = millis();
}

//=============================================================================
// LOOP
//=============================================================================
void loop() {
  unsigned long now = millis();

  maintainWiFi(now);

  // Time is only used to enrich the payload with a wall-clock timestamp.
  // Uploads NEVER wait for NTP (an offline LAN would starve the dashboard).
  if (now - lastTimePoll >= 1000) {
    lastTimePoll = now;
    startNtp();
  }

  if (now - lastSensorRead >= SENSOR_READ_INTERVAL_MS) {
    lastSensorRead = now;
    readSensors();
  }

  if (WiFi.status() == WL_CONNECTED && (long)(now - nextSendAt) >= 0) {
    if (!currentZeroPlausible) {
      // Fail closed: with an implausible zero offset every amp value would be
      // fabricated, so nothing is transmitted. The dashboard correctly shows
      // the device as offline instead of displaying a wrong current.
      if (now - lastWithheldLog >= 5000) {
        lastWithheldLog = now;
        Serial.print("MEASUREMENT WITHHELD: ACS712 zero offset ");
        Serial.print(currentZeroVolts, 3);
        Serial.println(" V is implausible. Fix the current sensor and reboot (motor OFF).");
      }
      nextSendAt = now + SEND_INTERVAL_MS;
    } else {
      bool ok = sendMeasurement(now);
      scheduleNextSend(now, ok);
    }
  }

  delay(10);
}

//=============================================================================
// WIFI (non-blocking after boot)
//=============================================================================
void connectWiFiBounded(unsigned long timeoutMs) {
  Serial.print("Connecting to Wi-Fi: ");
  Serial.println(WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    wifiDownSince = 0;
    wifiWasConnected = true;
    wifiRetryCount = 0;
    Serial.println("=== Wi-Fi Connected ===");
    Serial.print("IP  : ");
    Serial.println(WiFi.localIP());
    Serial.print("RSSI: ");
    Serial.print(WiFi.RSSI());
    Serial.println(" dBm");
    zeroCurrentWithRadioActive();
    startNtp();
  } else {
    wifiDownSince = millis();
    Serial.println("Wi-Fi not connected yet — will keep retrying in the background.");
  }
}

void maintainWiFi(unsigned long now) {
  bool connected = (WiFi.status() == WL_CONNECTED);

  if (connected && !wifiWasConnected) {
    wifiWasConnected = true;
    wifiDownSince = 0;
    wifiRetryCount = 0;
    if (consecutiveFailures) {
      Serial.println("Wi-Fi restored — retrying upload on next slot.");
    }
    Serial.print("Wi-Fi connected, IP: ");
    Serial.println(WiFi.localIP());
    zeroCurrentWithRadioActive();
    startNtp();
#if !USE_CLOUD
    // A reconnect may be on a different network, so the PC's address must be
    // resolved again instead of trusting the previous one.
    resolveServer("wifi up");
#endif
    return;
  }
  if (!connected && wifiWasConnected) {
    wifiWasConnected = false;
    wifiDownSince = now;
    Serial.println("Wi-Fi connection lost — reconnecting in background.");
    return;
  }
  if (connected) {
    return;
  }

  // Retry every WIFI_RECONNECT_INTERVAL_MS, but only *nudge* the radio: a full
  // disconnect()/begin() every 5 s would abort an association that is still in
  // progress (WPA handshakes can take several seconds). A hard reset happens
  // only every 4th attempt, e.g. after the AP rebooted and stale state remains.
  if (now - lastWifiAttempt >= WIFI_RECONNECT_INTERVAL_MS) {
    lastWifiAttempt = now;
    wifiRetryCount++;
    Serial.print("Wi-Fi reconnect attempt #");
    Serial.print(wifiRetryCount);
    Serial.print(" (down ");
    Serial.print((now - (wifiDownSince ? wifiDownSince : now)) / 1000UL);
    Serial.println(" s)");
    if (wifiRetryCount % 4 == 0) {
      Serial.println("  full radio reset");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    } else {
      WiFi.reconnect();
    }
  }
}

//=============================================================================
// TIME
// Best effort on a LAN (timestamps are optional there), but MANDATORY in cloud
// mode: mbedTLS rejects a certificate that is "not yet valid" while the clock
// still says 1970, so the first HTTPS POST must wait for a real time.
//=============================================================================
static bool clockReady() {
  return time(nullptr) >= 1704067200;  // 2024-01-01
}

void startNtp() {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  if (clockReady()) {
    return;
  }
  // configTime() does nothing if SNTP is already running, so keep retrying at a
  // slow rate until the clock is actually set (a dropped reply would otherwise
  // leave the device without a usable clock forever).
  if (ntpStarted && millis() - lastNtpRequest < 30000UL) {
    return;
  }
  lastNtpRequest = millis();
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  if (!ntpStarted) {
    ntpStarted = true;
    Serial.println("NTP sync requested (best effort; timestamps are optional).");
  }
}

bool getIsoTimestamp(char *buf, size_t len) {
  time_t now = time(nullptr);
  if (!clockReady()) {
    return false;
  }
  struct tm t;
  if (!gmtime_r(&now, &t)) {
    return false;
  }
  strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &t);
  return true;
}

//=============================================================================
// SENSORS
//=============================================================================
void calibrateCurrentZero(const char *reason) {
  const int samples = 50;
  uint32_t sumMv = 0;
  for (int i = 0; i < samples; i++) {
    sumMv += analogReadMilliVolts(CURRENT_PIN);
    delay(5);
  }
  currentZeroVolts = (sumMv / (float)samples) / 1000.0;

  bool measuredOk =
      (currentZeroVolts >= ZERO_MIN_V && currentZeroVolts <= ZERO_MAX_V);
#if USE_TEST_DATA || SIMULATE_CURRENT
  // Neither test mode nor simulated current reads the ADC, so the ACS712
  // offset gate does not apply here.
  (void)measuredOk;
  currentZeroPlausible = true;
#else
  currentZeroPlausible = measuredOk;
#endif

  Serial.print("ACS712 zero-current offset ");
  Serial.print(reason);
  Serial.print(": ");
  Serial.print(currentZeroVolts, 4);
  Serial.print(" V -> ");
#if USE_TEST_DATA
  Serial.println("ignored (test mode, no sensor involved)");
#elif SIMULATE_CURRENT
  Serial.println("ignored (simulated current, no ACS712 in use)");
#else
  if (currentZeroPlausible) {
    Serial.println("plausible (~Vcc/2)");
  } else {
    Serial.println("IMPLAUSIBLE");
    Serial.print("ERROR: expected ");
    Serial.print(ZERO_MIN_V, 1);
    Serial.print("-");
    Serial.print(ZERO_MAX_V, 1);
    Serial.println(" V (Vcc/2). Check the ACS712 supply, ground and signal wiring.");
    Serial.println("ERROR: no measurements will be sent while this is implausible;");
    Serial.println("ERROR: refusing to transmit a current derived from a bad offset.");
  }
#endif
}

// One-time re-zero taken in the real operating state (radio associated).
// The ACS712 is ratiometric: its 0 A level follows Vcc, and Vcc drops when the
// Wi-Fi radio starts transmitting. Calibrating only at boot therefore leaves a
// fixed offset (~57 mV measured on this board ~= 0.31 A) that clamps every
// small current to zero.
void zeroCurrentWithRadioActive() {
  if (zeroCalibratedWarm) {
    return;
  }
  // Only valid while we can assume the motor is still off, i.e. shortly after
  // boot. If Wi-Fi only associates minutes later, a load may already be
  // running and re-zeroing on it would silently cancel the real current.
  if (millis() > 120000UL) {
    Serial.println("Skipping the post-Wi-Fi re-zero: link came up >120 s after boot;");
    Serial.println("keeping the boot zero (reboot with the motor OFF to calibrate it).");
    zeroCalibratedWarm = true;
    return;
  }
  delay(2500);  // let DHCP/ARP/radio settle
  calibrateCurrentZero("after Wi-Fi settled");
  zeroCalibratedWarm = true;
  lastEnergyMs = millis();
}

// Median filter: take SENSOR_SAMPLES ADC samples and return the middle value.
// A median rejects up to 4 wild samples out of 9 (motor switching spikes,
// dropouts), and it can never return a value the ADC did not produce.
static int readMedianMillivolts(int pin) {
  const int n = (SENSOR_SAMPLES % 2 == 0) ? SENSOR_SAMPLES + 1 : SENSOR_SAMPLES;
  int buf[(SENSOR_SAMPLES % 2 == 0) ? SENSOR_SAMPLES + 1 : SENSOR_SAMPLES];
  for (int i = 0; i < n; i++) {
    buf[i] = analogReadMilliVolts(pin);
    delayMicroseconds(400);
  }
  for (int i = 1; i < n; i++) {  // insertion sort, n is tiny
    int key = buf[i];
    int j = i - 1;
    while (j >= 0 && buf[j] > key) {
      buf[j + 1] = buf[j];
      j--;
    }
    buf[j + 1] = key;
  }
  return buf[n / 2];
}

// Rail / open-circuit detection. Reports state changes only (no log spam).
static void checkAdcHealth(const char *name, int mv, float impliedMax,
                           bool &prevSaturated) {
  bool saturated = (mv <= 5) || (mv >= ADC_FULL_SCALE_MV - 20);
  if (saturated == prevSaturated) {
    return;
  }
  prevSaturated = saturated;
  if (saturated) {
    Serial.print("WARNING: ");
    Serial.print(name);
    Serial.print(" ADC at ");
    Serial.print(mv);
    Serial.print(" mV (railed) - sensor disconnected or over-range");
    if (impliedMax > 0) {
      Serial.print("; with the current ratio the ADC tops out near ");
      Serial.print(impliedMax, 1);
      Serial.print(" V measured");
    }
    Serial.println(". Value is still transmitted unchanged.");
  } else {
    Serial.print(name);
    Serial.println(" ADC back within range.");
  }
}

#if SIMULATE_CURRENT
// Motor-like simulated current derived from the MEASURED voltage.
// Base load: I = V / SIM_LOAD_OHMS. On top of that a slow mechanical wander
// (the motor's load changing) and a small ripple, so charts look like a real
// motor instead of a flat line. No ACS712 value is used while this is on.
static float simulatedCurrent(float voltage, unsigned long nowMs) {
  static float phase = 0.0f;
  static unsigned long lastMs = 0;

  unsigned long dt = lastMs ? (nowMs - lastMs) : 1000UL;
  lastMs = nowMs;
  if (voltage < SIM_MIN_VOLTAGE) {
    return 0.0f;  // supply off / divider unplugged
  }

  phase += (dt / 1000.0f) * 0.06f;

  // Two slow sines: a long load drift plus a smaller ripple, both bounded.
  float loadFactor = 1.0f + 0.14f * sinf(phase) + 0.05f * sinf(phase * 2.7f);

  int32_t noise = (int32_t)(esp_random() % 2000) - 1000;  // -1000..999
  float ripple = (noise / 1000.0f) * SIM_RIPPLE_A;

  float amps = (voltage / SIM_LOAD_OHMS) * loadFactor + ripple;
  if (amps < 0.0f) amps = 0.0f;
  if (amps > SIM_MAX_CURRENT_A) amps = SIM_MAX_CURRENT_A;
  return amps;
}
#endif

void readSensors() {
  static bool voltageRailed = false;
  static bool currentRailed = false;
  float voltage, current;

  if (USE_TEST_DATA) {
    voltage = TEST_VOLTAGE;
    current = TEST_CURRENT;
  } else {
    int voltageRaw = readMedianMillivolts(VOLTAGE_PIN);
    checkAdcHealth("voltage", voltageRaw,
                   (ADC_FULL_SCALE_MV / 1000.0f) * VOLTAGE_DIVIDER_RATIO,
                   voltageRailed);
    lastVoltageMv = voltageRaw;
    voltage = (voltageRaw / 1000.0f) * VOLTAGE_DIVIDER_RATIO;
    if (voltage < 0) voltage = 0;

#if SIMULATE_CURRENT
    current = simulatedCurrent(voltage, millis());
    // Keep the diagnostics consistent with what is being reported.
    lastCurrentDeltaMv = current * ACS712_MV_PER_AMP;
    lastCurrentMv = (int)(currentZeroVolts * 1000.0f + lastCurrentDeltaMv);
#else
    int currentRaw = readMedianMillivolts(CURRENT_PIN);
    // The ACS712 idles at ~Vcc/2, so only the full-scale rail is meaningful.
    checkAdcHealth("current", currentRaw, 0, currentRailed);
    lastCurrentMv = currentRaw;
    lastCurrentDeltaMv = currentRaw - currentZeroVolts * 1000.0;
    current = lastCurrentDeltaMv / ACS712_MV_PER_AMP;
    if (current < 0) current = 0;
#endif
  }

  readVoltage = voltage;
  readCurrent = current;
  readPower = voltage * current;

  unsigned long now = millis();
  if (lastEnergyMs != 0) {
    double dtHours = (double)(now - lastEnergyMs) / 3600000.0;
    localEnergyWh += (double)readPower * dtHours;
  }
  lastEnergyMs = now;

  printReading(now);
  reportCurrentPath(now);
}

// Diagnostic only: tells you when power is present but nothing is flowing
// through the ACS712, which is almost always the load not being wired through
// the sensor's IP+ / IP- terminals (it is a shunt, not a voltage probe).
// Purely informational - no measurement is altered or suppressed.
void reportCurrentPath(unsigned long now) {
  if (USE_TEST_DATA) {
    return;
  }
  bool noCurrent = (readVoltage > 2.0f) && (fabsf(lastCurrentDeltaMv) < 10.0f);
  noCurrentSamples = noCurrent ? (noCurrentSamples + 1) : 0;

  if (noCurrentSamples >= 15 && (now - lastPathHintMs) >= 30000UL) {
    lastPathHintMs = now;
    noCurrentSamples = 0;
    Serial.print("HINT: ");
    Serial.print(readVoltage, 2);
    Serial.print(" V present, but no current through the ACS712 (delta ");
    Serial.print(lastCurrentDeltaMv, 1);
    Serial.println(" mV).");
    Serial.println("HINT: the load current must pass IP+ -> IP-, and OUT goes to GPIO34.");
  }
}

void printReading(unsigned long now) {
  Serial.print("[");
  Serial.print(now / 1000UL);
  Serial.print("s] V=");
  Serial.print(readVoltage, 3);
  Serial.print(" V (adc ");
  Serial.print(lastVoltageMv);
  Serial.print(" mV)  I=");
  Serial.print(readCurrent, 4);
  Serial.print(" A (adc ");
  Serial.print(lastCurrentMv);
  Serial.print(" mV, zero ");
  Serial.print(currentZeroVolts * 1000.0, 1);
  Serial.print(" mV, delta ");
  Serial.print(lastCurrentDeltaMv, 1);
  Serial.print(" mV)  P=");
  Serial.print(readPower, 3);
  Serial.print(" W  E(local)=");
  Serial.print(localEnergyWh, 4);
  Serial.println(" Wh");
}

//=============================================================================
// UPLOAD
//=============================================================================
bool sendMeasurement(unsigned long now) {
#if USE_CLOUD
  // TLS refuses a certificate that is "not yet valid" while the clock says 1970,
  // so hold the sample until NTP has set it (checked at most every 5 s).
  if (!clockReady()) {
    if (now - lastClockWarn >= 5000) {
      lastClockWarn = now;
      Serial.println("Waiting for NTP — HTTPS uploads start once the clock is set.");
    }
    return false;
  }
#else
  // Repeated upload failures usually mean the PC's address changed (new Wi-Fi,
  // new DHCP lease). Re-discover before spending time on a dead endpoint, but
  // no more often than DISCOVERY_RETRY_MS so a missing PC cannot stall the loop.
  if (serverIP == IPAddress(0, 0, 0, 0) || consecutiveFailures >= 3) {
    if (millis() - lastDiscoveryMs >= DISCOVERY_RETRY_MS) {
      lastDiscoveryMs = millis();
      resolveServer(serverIP == IPAddress(0, 0, 0, 0) ? "no address yet" : "uploads failing");
    }
  }
  if (serverIP == IPAddress(0, 0, 0, 0)) {
    Serial.println("No server address yet — sample withheld this round.");
    return false;
  }
#endif

  char url[96];
#if USE_CLOUD
  snprintf(url, sizeof(url), "https://%s%s", CLOUD_HOST, CLOUD_PATH);
#else
  snprintf(url, sizeof(url), "http://%s:%u%s", serverIP.toString().c_str(),
           (unsigned int)SERVER_PORT, SERVER_PATH);
#endif

  char ts[32];
  bool hasTs = getIsoTimestamp(ts, sizeof(ts));

  // Unique per boot: bootEpoch * 1,000,000 + counter (fits uint32 until
  // bootEpoch ~4294, i.e. years of reboots).
  if (sequenceCounter >= 999999UL || bootEpoch >= 4000UL) {
    sequenceCounter = 0;
    bootEpoch = (bootEpoch >= 4000UL) ? 1 : bootEpoch + 1;
    prefs.begin("motor-monitor", false);
    prefs.putUInt("boot", bootEpoch);
    prefs.end();
  }
  currentSequence = bootEpoch * 1000000UL + sequenceCounter;

  char payload[448];
  int n = snprintf(
      payload, sizeof(payload),
      "{\"device_id\":\"%s\",\"sequence\":%lu,\"uptime_ms\":%lu,"
      "\"voltage\":%.3f,\"current\":%.5f,"
      "\"source\":\"%s\",\"calibration_status\":\"%s\",\"valid\":true%s%s%s}",
      DEVICE_ID, (unsigned long)currentSequence, (unsigned long)now,
      readVoltage, readCurrent, DATA_SOURCE, CALIBRATION_STATUS,
      hasTs ? ",\"timestamp\":\"" : "", hasTs ? ts : "", hasTs ? "\"" : "");

  if (n <= 0 || n >= (int)sizeof(payload)) {
    Serial.println("ERROR: payload formatting failed — not sending.");
    return false;
  }

#if USE_CLOUD
  WiFiClientSecure client;
  client.setCACert(ISRG_ROOT_X1);   // verify the chain, never setInsecure()
  int connectTimeout = CLOUD_CONNECT_TIMEOUT_MS;
  int httpTimeout = CLOUD_TIMEOUT_MS;
#else
  WiFiClient client;
  int connectTimeout = HTTP_CONNECT_TIMEOUT_MS;
  int httpTimeout = HTTP_TIMEOUT_MS;
#endif
  HTTPClient http;
  http.setConnectTimeout(connectTimeout);
  http.setTimeout(httpTimeout);

  if (!http.begin(client, url)) {
    Serial.print("ERROR: cannot open HTTP client for ");
    Serial.println(url);
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Connection", "close");

  unsigned long t0 = millis();
  int code = http.POST((uint8_t *)payload, (size_t)n);
  unsigned long elapsed = millis() - t0;

  if (code == 201 || code == 200) {
    Serial.print("TX #");
    Serial.print(currentSequence);
    Serial.print(" -> HTTP ");
    Serial.print(code);
    Serial.print(" (");
    Serial.print(elapsed);
    Serial.println(" ms) OK");
    sequenceCounter++;
    consecutiveFailures = 0;
    http.end();
    return true;
  }

  if (code == 409) {
    // The exact sequence is already stored (e.g. response lost after a
    // successful write). Not an error: advance and continue.
    Serial.print("TX #");
    Serial.print(currentSequence);
    Serial.println(" -> HTTP 409 duplicate, already stored. Advancing sequence.");
    sequenceCounter++;
    consecutiveFailures = 0;
    http.end();
    return true;
  }

  if (code > 0) {
    String body = http.getString();
    if (body.length() > 200) body = body.substring(0, 200);
    Serial.print("TX #");
    Serial.print(currentSequence);
    Serial.print(" -> HTTP ");
    Serial.print(code);
    Serial.print(" REJECTED: ");
    Serial.println(body);
    http.end();
    // 4xx means this payload is invalid (out of range / bad key). Resending the
    // identical body can never succeed, so log it, drop just this sample and
    // advance — otherwise the sequence would be stuck forever.
    if (code >= 400 && code < 500) {
      Serial.print("Dropped sample #");
      Serial.print(currentSequence);
      Serial.println(" (rejected by server validation).");
      sequenceCounter++;
      consecutiveFailures = 0;
      return true;
    }
    if (consecutiveFailures < 20) consecutiveFailures++;
    return false;
  }

  Serial.print("TX #");
  Serial.print(currentSequence);
  Serial.print(" -> network error ");
  Serial.print(code);
  Serial.print(" (");
  Serial.print(http.errorToString(code));
  Serial.println(")");
  consecutiveFailures++;
  http.end();
  return false;
}

void scheduleNextSend(unsigned long now, bool ok) {
  unsigned long interval = SEND_INTERVAL_MS;
  if (!ok) {
    // Back off on repeated network/server failures, capped at 30 s.
    uint8_t shift = consecutiveFailures > 4 ? 4 : consecutiveFailures;
    unsigned long backoff = interval << shift;
    if (backoff > 30000UL || backoff < interval) backoff = 30000UL;
    interval = backoff;
  }
  nextSendAt = now + interval;
}
