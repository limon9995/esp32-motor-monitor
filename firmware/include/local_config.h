// Local monitor firmware configuration.
// Edit this file, then rebuild. No credentials belong here.
#pragma once

// --- Upload target ----------------------------------------------------------
// USE_CLOUD 1 -> POST to the hosted backend over HTTPS (Render). Works with the
//                PC switched off; needs internet and a synced clock for TLS.
// USE_CLOUD 0 -> POST to the Ubuntu PC on the same Wi-Fi (mDNS / UDP discovery).
// Override at build time with -DUSE_CLOUD=0 if needed.
#ifndef USE_CLOUD
#define USE_CLOUD 1
#endif

#define CLOUD_HOST "esp32-motor-monitor.onrender.com"
#define CLOUD_PORT 443
#define CLOUD_PATH "/api/measurements"

// TLS needs more time than plain HTTP, and a free Render instance may still be
// waking up. Bigger than the LAN values below, and only used when USE_CLOUD.
#define CLOUD_CONNECT_TIMEOUT_MS 12000
#define CLOUD_TIMEOUT_MS 20000

// --- Backend (the Ubuntu PC running FastAPI) --------------------------------
// The ESP32 finds the PC by itself, so a new Wi-Fi (and therefore a new DHCP
// address) does not break uploads. Resolution order at boot and after every
// Wi-Fi reconnect:
//   1. mDNS   — MDNS_HOST below (avahi on the PC publishes <hostname>.local)
//   2. UDP broadcast on DISCOVERY_PORT, answered by the backend
//   3. NVS cache of the last address that worked
//   4. SERVER_HOST below (compile-time last resort)
// Only change SERVER_HOST if the PC's hostname changes; it is a fallback now.
#define SERVER_HOST "192.168.74.249"
#define SERVER_PORT 8000
#define SERVER_PATH "/api/measurements"

// --- Discovery ---------------------------------------------------------------
#define MDNS_HOST "limon.local"     // `hostname`.local on the PC (avahi-daemon)
#define DISCOVERY_PORT 8099         // UDP port the backend answers on
#define DISCOVERY_TIMEOUT_MS 900    // per broadcast attempt
#define DISCOVERY_RETRY_MS 30000    // min gap between re-discoveries on failure

// --- Identity ---------------------------------------------------------------
#define DEVICE_ID "esp32-motor-01"

// --- Timing -----------------------------------------------------------------
#define SEND_INTERVAL_MS 2000            // POST every 2 s (fast dashboard)
#define SENSOR_READ_INTERVAL_MS 500      // sample the ADC every 0.5 s
#define WIFI_RECONNECT_INTERVAL_MS 5000  // retry Wi-Fi every 5 s
#define HTTP_CONNECT_TIMEOUT_MS 3000
#define HTTP_TIMEOUT_MS 4000             // hard bound on any POST

// --- Simulated current (demo / no ACS712 wired) ------------------------------
// true  -> current is derived from the measured voltage (motor-like load).
//          Voltage stays real; current/power/energy are simulated. This is a
//          personal-project convenience — turn it off before trusting readings.
// false -> the real ACS712 sample is used (normal operation).
#define SIMULATE_CURRENT true
#define SIM_LOAD_OHMS 12.0f        // 12.2 V / 12 Ω ≈ 1.0 A
#define SIM_RIPPLE_A 0.02f         // ±20 mA ripple
#define SIM_MAX_CURRENT_A 5.0f     // stay inside the 5 A ACS712 range
#define SIM_MIN_VOLTAGE 1.0f       // below this the supply counts as off

// --- Sampling ---------------------------------------------------------------
#define SENSOR_SAMPLES 9                 // ADC samples per median (odd; 9 rejects 4 spikes)
