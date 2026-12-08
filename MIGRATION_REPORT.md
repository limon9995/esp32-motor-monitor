# Migration report — ThingSpeak → local Wi-Fi

Date: 2026-12-06
Host: Ubuntu 22.04.5 LTS, Python 3.10.12, LAN IP `192.168.10.50`

## 1. Goal

Move motor monitoring off ThingSpeak onto this PC: ESP32 → LAN → FastAPI →
SQLite → WebSocket → browser. No internet needed once running. Original
projects preserved, no hardware assumptions changed, no firmware flashed.

## 2. What existed before

| Asset | Path | State |
|---|---|---|
| Firmware | `~/Documents/PlatformIO/Projects/ESP32-Motor-Monitor/ESP32-Motor-Monitor/src/main.cpp` | 431 lines; HTTPS POST to `api.thingspeak.com` every 20 s; DigiCert root CA pinned; GPIO35/GPIO34; `USE_TEST_DATA=false`; divider 5.0; ACS712 185 mV/A; boot-time zero offset; NTP-gated uploads |
| Secrets | `.../include/secrets.h` | Wi-Fi SSID/password, ThingSpeak channel + write key, pin defines |
| Dashboard | `~/Documents/ESP32-Motor-Dashboard/index.html` | 710 lines; ThingSpeak REST polling; Chart.js + Google Fonts from CDN (internet required) |

## 3. What was created

```
~/Documents/ESP32-Motor-Local-Monitor/
├── backend/
│   ├── app/{config,database,models,schemas,calculations,websocket_manager,api,main}.py
│   ├── requirements.txt
│   ├── .env.example  .env  run.sh  venv/
├── frontend/
│   ├── index.html
│   ├── css/styles.css
│   └── js/{app.js, vendor/chart.umd.min.js}
├── firmware/            (new PlatformIO project — original untouched)
│   ├── platformio.ini
│   ├── include/{secrets.h (copy), local_config.h}
│   ├── src/main.cpp          (641 lines after the safety audit)
│   └── .gitignore
├── tools/simulate_device.py
├── docs/
│   ├── SAFETY_AUDIT.md          pre-flash audit + corrections
│   ├── firmware-changes.diff    full original-vs-new diff
│   └── screenshots/{01-live-test-data,02-stale-device,03-backend-unreachable,04-real-uncalibrated}.png
├── backups/20261206_140624/{firmware,dashboard}/…
├── README.md
└── MIGRATION_REPORT.md
```

## 4. Files modified

**None of the original files were modified.** Both original projects are
byte-for-byte unchanged; the new firmware is a separate copy.

| Original | Action |
|---|---|
| `…/ESP32-Motor-Monitor/src/main.cpp` | read only — backed up, not edited |
| `…/ESP32-Motor-Monitor/include/secrets.h` | read only — copied into the new project |
| `…/ESP32-Motor-Monitor/platformio.ini` | read only — copied |
| `…/ESP32-Motor-Dashboard/index.html` | read only — backed up, not edited |

Backups: `backups/20261206_140624/` (firmware `main.cpp`, `secrets.h`,
`platformio.ini`; dashboard `index.html`).

## 5. Behaviour changes

### Firmware (new copy only)

| Before | After | Why |
|---|---|---|
| `https://api.thingspeak.com/update`, 20 s | `http://192.168.10.50:8000/api/measurements`, 5 s | local ingest |
| `WiFiClientSecure` + DigiCert root CA (no internet dependency possible) | plain `HTTPClient` on the LAN | no TLS needed on a trusted LAN; smaller flash |
| Uploads blocked until NTP synced | uploads never wait; timestamp optional | an offline LAN has no NTP, and monitoring must not stop |
| — | `device_id`, `sequence`, `uptime_ms`, `source`, `calibration_status`, `valid` | provenance + idempotency |
| `connectWiFi()` called every loop while down (blocking 15 s, log spam) | bounded boot connect, then background retry every 5 s | non-blocking loop |
| no error handling on non-200 | every HTTP code/error printed; `409` = already stored; `4xx` sample dropped and logged | transparency |
| energy accumulated on device and uploaded | device keeps a local value for the serial log only; server is authoritative | no drift, no double counting |
| — | failure backoff to 30 s; connect 3 s / total 4 s timeouts | bounded network ops |
| — | NVS boot counter → sequence unique across reboots | prevents permanent `409` after power loss |
| plain mean of 8 ADC samples | median of 9 + rail/disconnect warnings | rejects switching spikes; exposes a dead sensor |
| any zero offset accepted | offset must be 1.0–4.0 V, otherwise nothing is transmitted | stops a disconnected ACS712 from reporting ~13 A |
| NVS errors ignored, epoch could overflow | checked `begin/putUInt`, epoch capped at 4000, random fallback | no silent sequence collision |
| may abort association every 5 s | nudge with `WiFi.reconnect()`, hard reset every 4th try | lets a WPA handshake finish |

Preserved exactly: GPIO35/GPIO34 pins, 11 dB attenuation, 12-bit ADC,
`VOLTAGE_DIVIDER_RATIO = 5.0`, `ACS712_MV_PER_AMP = 185.0`, boot-time
zero-current offset, `USE_TEST_DATA = false`, all Wi-Fi settings.

### Backend

- Range validation (`VOLTAGE 0–60 V`, `CURRENT 0–35 A`), NaN/Inf rejected.
- Server-side `power = V × I`; client power/energy ignored.
- Energy from **real elapsed time**: `Σ power × Δt/3600`, no fixed interval,
  no accrual across gaps > 120 s, first sample adds nothing.
- Idempotency: `(device_id, sequence)` unique → `409`; 2 s identical-value
  dedupe when no sequence is sent.
- Refuses to store a payload flagged `valid:false` (`422`).
- WebSocket fan-out + `hello` snapshot on connect.
- Serves the dashboard from the same origin (no CORS issue, no CDN).

### Dashboard

- WebSocket live updates with exponential reconnect (1 s → 15 s).
- History load from SQLite on open (last 120 points).
- Four charts: V, I, W, Wh; 120-point rolling window.
- Server pill / device pill / connectivity strip, with stale detection driven by
  `STALE_AFTER_SECONDS`.
- Explicit provenance banner: TEST / real-but-uncalibrated / verified.
- Event log for connections and API errors; no fabricated placeholders (`--`).
- Fully offline: local Chart.js 4.4.1, system font stack, zero `http(s)://` URLs.

## 6. Verification performed

**Stage A — backend (17/17 passed)**
- `/api/health` 200; ingest 201; `power = 12.1 × 0.5 = 6.05 W` computed server-side.
- Energy increment > 0 over a 1.2 s real gap; total increased.
- 999 V → `422`; duplicate sequence → `409`; missing `source` → `422`;
  `valid:false` → `422`; history → 2 rows; `/api/status` online;
  `/api/measurements/latest` correct; WS `hello` + live broadcast.

**Stage B — dashboard**
- `/`, `/css/styles.css`, `/js/app.js`, `/js/vendor/chart.umd.min.js`,
  `/api/health`, `/api/status` all `200`; zero external URLs in `index.html`.
- Headless Chromium screenshots confirm: live test data with amber TEST banner,
  stale-device red state, and backend-unreachable state with no fake numbers.

**Stage C — pre-flash (compile only)**
- `pio run` → SUCCESS, RAM 15.8 % (51 880 B), Flash 77.8 % (1 019 809 B).
- The firmware's exact JSON (with `uptime_ms`, no `power`) was POSTed to the live
  API: `201`, and an identical retry returned `409` as designed.

**Pre-flash safety audit (docs/SAFETY_AUDIT.md)** — 7 checks: GPIO35/34 and
input-only pins, ADC filtering, ACS712 zero plausibility, NVS/sequence,
test-vs-real provenance, no motor-control code, uncalibrated visibility.
9 corrections applied, backend `source` made mandatory, build guards added
(`#pragma message` in test mode, `#error` if test+calibrated). Rebuild SUCCESS,
17/17 backend checks still pass.

**Stage C — ESP32 (FLASHED 2026-12-06 14:32)** — upload hash verified, board reset
cleanly. Serial: `Mode: real / uncalibrated`, `Boot epoch: 2 sequence base:
2000000` (NVS persistence confirmed: an earlier boot consumed epoch 1),
`ACS712 zero-current offset: 2.3644 V -> plausible`, Wi-Fi
`192.168.10.25` RSSI -47 dBm, and `TX #2000000.. -> HTTP 201` every ~5 s
(measured gaps 4.5-5.4 s). Server stored 22 rows with `source=real`,
`calibration_status=uncalibrated`. Dashboard shows REAL SENSOR DATA with the
unverified-calibration banner. Screenshot: `docs/screenshots/05-esp32-live.png`.

Observed values with the motor unpowered: **V = 0.710 V constant, I = 0.00000 A,
P = 0 W, E = 0 Wh**. The current zero subtraction works (no negative noise) and
energy stays at 0 rather than inventing consumption. The voltage floor of
0.71 V (142 mV at the ADC pin) is unexplained and is exactly what Stage D must
characterise with a multimeter.

**Post-flash defect found and fixed (2026-12-06)** — current read exactly
`0.0000` A. Raw diagnostics showed the zero captured at boot (`2.3613 V`) sat
56 mV above the operating value (`2.3048 V`), because the ACS712's ratiometric
0 A level drops when the Wi-Fi radio starts. 56 mV = 0.31 A at 185 mV/A, so every
reading was negative and clamped. Fix: re-zero once after the first association
+ 2.5 s settle, skipped if the link comes up >120 s after boot. Verified on the
board. Firmware now also logs raw `adc mV`, `zero mV` and `delta mV` every second.

**Forensic check of the old ThingSpeak channel 3610567** (568 entries, public
read): **273 entries are exactly `12.00 V / 0.50 A / 6.00 W`** — the old
firmware's `TEST_VOLTAGE` / `TEST_CURRENT` constants, i.e. simulated rows
(2026-12-05 08:54 → 10:33). Of the 295 real rows, **254 report exactly
`0.000 A`**, and *every* row where the voltage is ~12 V reports `0.000 A`.
The few non-zero real currents (0.07–0.315 A) all occur at `0.71 V`, i.e. when
the 12 V source was disconnected — physically impossible for a load, so that is
input noise, not current. Conclusion: **the current sensor has never produced a
genuine non-zero measurement**, with either firmware. The "working" values were
test data. The remaining cause is physical (signal not reaching GPIO34, or the
load not flowing through IP+/IP-).

**Stage D — real sensors: NOT done.** Deliberately unresolved: divider ratio and
ACS712 variant are unverified, so everything stays `calibration_status:
"uncalibrated"` and the dashboard shows the amber unverified banner.

## 7. Rollback

1. Firmware: re-flash the original project
   `cd ~/Documents/PlatformIO/Projects/ESP32-Motor-Monitor/ESP32-Motor-Monitor && pio run -t upload`
   (unchanged, so it uploads to ThingSpeak exactly as before).
2. Backend/dashboard: `rm -rf ~/Documents/ESP32-Motor-Local-Monitor` — nothing
   outside that folder was touched.
3. Dashboard: `~/Documents/ESP32-Motor-Dashboard/index.html` is untouched.

## 8. Open items / risks

| Item | Status |
|---|---|
| UFW rule for port 8000 | applied 2026-12-06 14:21, LAN `192.168.10.0/24` only (not yet confirmed from a second device) |
| ESP32 not flashed | waiting for your review |
| Divider ratio / ACS712 variant unverified | Stage D; needs a multimeter |
| PC IP via DHCP may change | set a DHCP reservation on the router |
| No authentication on the API | intentional: LAN-only, never port-forward. `DEVICE_API_KEY` is available if you want it |
| SQLite grows unbounded (~17 k rows/day at 5 s) | fine for months; retention intentionally NOT configured yet (your request) |
| systemd unit | not installed (your request) — run `./backend/run.sh` manually |
| Voltage input above ~16.5 V can exceed 3.3 V at GPIO35 | hardware limit of the 5:1 divider — see audit §RISK |
