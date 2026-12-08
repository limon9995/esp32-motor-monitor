# ESP32 Motor Monitor — Local Wi-Fi (no cloud)

Live electrical monitoring for a motor, running entirely on your own Ubuntu PC.
No ThingSpeak, no internet, no third-party service.

> **Running 24/7 with the PC off?** See [`deploy/RENDER.md`](deploy/RENDER.md):
> the same backend deploys to Render's free tier in ~15 minutes, with PostgreSQL
> for history and the firmware switched to HTTPS (`USE_CLOUD 1`).

```
ESP32 (GPIO35 voltage, GPIO34 current)
   │  HTTP POST  every 5 s  (JSON, LAN only)
   ▼
FastAPI + Uvicorn  ──►  SQLite  (history)
   │
   └── WebSocket /ws ──►  Browser dashboard  http://<PC-IP>:8000/
```

---

## 1. What you get

| Piece | Path | Purpose |
|---|---|---|
| Backend | `backend/app/` | REST ingest, validation, power/energy math, SQLite, WebSocket |
| Dashboard | `frontend/` | Live + history charts, connection & calibration status |
| Firmware | `firmware/` | ESP32 project that posts to the PC instead of ThingSpeak |
| Simulator | `tools/simulate_device.py` | Prove the pipeline without hardware (labelled `test`) |
| Backup of originals | `backups/<timestamp>/` | Untouched copies of the previous firmware + dashboard |
| Screenshots | `docs/screenshots/` | Verified states of the running dashboard |

**Nothing was deleted or overwritten** in `~/Documents/PlatformIO/Projects/ESP32-Motor-Monitor/`
or `~/Documents/ESP32-Motor-Dashboard/`. ThingSpeak credentials still live in
your original `secrets.h` and are simply no longer used.

---

## 2. Start the backend

```bash
cd ~/Documents/ESP32-Motor-Local-Monitor
./backend/run.sh
```

Open **http://192.168.74.249:8000/** — from this PC or any device on the same Wi-Fi.

`run.sh` creates the virtualenv and installs `requirements.txt` on first run,
then starts Uvicorn on `0.0.0.0:8000`.

### Background / auto-start (optional)

```bash
# run in the background
cd ~/Documents/ESP32-Motor-Local-Monitor
nohup ./backend/run.sh > /tmp/esp32-monitor.log 2>&1 &

# or as a systemd service (starts on boot)
sudo tee /etc/systemd/system/esp32-monitor.service >/dev/null <<'EOF'
[Unit]
Description=ESP32 Motor Monitor (local)
After=network-online.target

[Service]
User=limon
WorkingDirectory=/home/limon/Documents/ESP32-Motor-Local-Monitor
ExecStart=/home/limon/Documents/ESP32-Motor-Local-Monitor/backend/run.sh
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl daemon-reload
sudo systemctl enable --now esp32-monitor
```

---

## 3. Firewall (required for the ESP32 to reach the PC)

UFW is **active** on this machine. The LAN-only rule for port 8000 is already
applied (2026-12-06); it is reproduced below for reference — never expose this
to the internet:

```bash
# 8000/tcp = API + dashboard, 8099/udp = server discovery (LAN only)
sudo ufw allow from 192.168.64.0/19 to any port 8000 proto tcp comment 'ESP32 monitor (LAN)'
sudo ufw allow from 192.168.64.0/19 to any port 8099 proto udp comment 'ESP32 monitor discovery (LAN)'
sudo ufw status verbose
```

Re-run these with the new subnet whenever the router hands out a different one
(current Wi-Fi `UAP`: PC `192.168.74.249/19` → LAN `192.168.64.0/19`).

Test from another device on the same Wi-Fi:

```bash
curl http://192.168.74.249:8000/api/health
```

If that hangs from another device but works locally, the firewall or
router client-isolation is the cause.

---

## 4. Prove the pipeline without sensors (Stage B)

```bash
cd ~/Documents/ESP32-Motor-Local-Monitor
./backend/venv/bin/python tools/simulate_device.py --seconds 60 --interval 2
```

Watch the dashboard update live. Every row is stored with `source="test"` and the
page shows an amber **TEST DATA** banner — simulated numbers can never pass as
real measurements. Clear them afterwards:

```bash
rm -f backend/data/measurements.db   # then restart the backend
```

---

## 5. Flash the ESP32 (Stage C — after you approve the diff)

The firmware lives in a **separate** project so your original stays intact:

```bash
cd ~/Documents/ESP32-Motor-Local-Monitor/firmware

# 1) optional: change the device id / fallback address
nano include/local_config.h

# 2) compile only — proves it builds
pio run

# 3) flash + watch serial
pio run -t upload -t monitor
```

The PC's address is **discovered automatically**, so nothing needs editing when
you switch Wi-Fi (see *Server auto-discovery* below).

Expected serial output:

```
=== ESP32 Motor Monitor (LOCAL Wi-Fi) ===
Device ID : esp32-motor-01
SSID      : ...
Fallback  : http://192.168.74.249:8000/api/measurements
mDNS name : limon.local
Mode      : real / uncalibrated
ACS712 zero-current offset at boot, radio off: 2.3xxx V
=== Wi-Fi Connected ===
IP  : 192.168.74.xx
Server  : http://192.168.74.249:8000/api/measurements  [UDP broadcast, boot]
[1s] V=0.412 V  I=0.0012 A  P=0.000 W  E(local)=0.0000 Wh
TX #1000001 -> HTTP 201 (23 ms) OK
```

`include/secrets.h` is a copy of your existing Wi-Fi credentials, so nothing
needs retyping. Do not commit it (`.gitignore` is already in place).

### Server auto-discovery (survives a Wi-Fi / IP change)

A hard-coded LAN address breaks the moment the PC joins another network and gets
a new DHCP lease. The firmware therefore finds the PC itself:

1. **mDNS** — resolves `MDNS_HOST` (`limon.local`), published by `avahi-daemon`.
2. **UDP broadcast** — sends `ESP32-MOTOR-DISCOVER` to port **8099**; the backend
   (`backend/app/discovery.py`) replies, and the reply's source address is used.
   This is the path that works on hotspots which filter multicast.
3. **NVS cache** — the last address that actually worked (instant after reboot).
4. **`SERVER_HOST`** — compile-time fallback, only if everything else fails.

Re-discovery runs at boot, after every Wi-Fi reconnect, and whenever 3 uploads in
a row fail (rate-limited to once per 30 s). So changing networks needs **no
reflash**: power-cycling the ESP32 or waiting ~30 s is enough.

Ports to keep open on the PC: `8000/tcp` (API + dashboard) and `8099/udp`
(discovery, LAN only).

> **mDNS gotcha (Docker):** avahi publishes `<hostname>.local` on *every*
> interface, so it can answer with the `docker0` address (`172.17.0.1`) instead
> of the Wi-Fi one, which the ESP32 cannot reach. Pin it to the Wi-Fi interface:
>
> ```bash
> sudo sed -i 's/^#*allow-interfaces=.*/allow-interfaces=wlp1s0,lo/' /etc/avahi/avahi-daemon.conf
> sudo systemctl restart avahi-daemon
> avahi-resolve -n -4 limon.local   # must print 192.168.74.249
> ```
>
> UDP broadcast discovery keeps working either way.

### Firmware behaviour

- POSTs to the discovered `http://<pc-ip>:8000/api/measurements` every 5 s.
- Sequence numbers are unique per boot (`bootEpoch × 1,000,000 + counter`, boot
  counter kept in NVS), so a power cycle can never collide with stored rows.
  A `409 duplicate` is treated as "already stored", not as an error.
- Network calls are bounded: 3 s connect, 4 s total per POST.
- Each channel is a **median of 9 ADC samples** (rejects switching spikes) and
  the Serial log warns when a channel rails (disconnected sensor / over-range).
- If the ACS712 zero offset is implausible (outside 1.0-4.0 V) **nothing is
  transmitted** — no guessed current. Fix the wiring and reboot with the motor off.
- Repeated failures back off up to 30 s; Wi-Fi reconnects in the background
  every 5 s without blocking the sensor loop.
- HTTP status and error text are printed on Serial; nothing is retried blindly.
- If the server rejects a payload (`4xx`), that single sample is dropped and
  logged explicitly — it is never stored as `0`.
- `USE_TEST_DATA=false` → only real ADC values are sent. Set it to `true` only
  for bench tests; the payload is then tagged `source="test"`.

---

## 6. Calibration (Stage D — not done yet, deliberately)

Current status is **`uncalibrated`** and the dashboard says so. Unknowns:

| Item | Current code | Must verify |
|---|---|---|
| Voltage divider | `5.0` (nominal 5:1) | Measure Vin and ADC pin with a multimeter, compute the real ratio |
| ACS712 variant | `185 mV/A` (5 A version) | Read the chip marking (ACS712-05B/20A/30A), set the real sensitivity |
| Current zero | measured at boot (`~2.3 V`) | Motor must be **OFF** at boot; confirm idle reading ≈ 0 A |

Procedure:

0. **Voltage ceiling:** the 5:1 divider saturates the ADC at ~16.5 V and above
   that can push >3.3 V into GPIO35. Stay below 16.5 V until the ratio is
   measured; do not use the module's advertised "25 V" range on a 3.3 V ESP32.
1. Motor off, flash, note `I` (should be ~0 A). Note `V` vs a multimeter.
2. Adjust `VOLTAGE_DIVIDER_RATIO` in `firmware/src/main.cpp` until `V` matches.
3. Put a known load (e.g. a resistive lamp) and compare `I` with a clamp meter.
4. Adjust `ACS712_MV_PER_AMP`, re-flash, re-check.
5. Only then set `SENSOR_CALIBRATED true` (or `-DSENSOR_CALIBRATED=true`) so the
   dashboard switches to the green *verified* banner.

**Do not energise the motor based on this software alone. Verify wiring first.**

---

## 7. API

| Method | Path | Notes |
|---|---|---|
| POST | `/api/measurements` | Ingest. `201` ok, `409` duplicate sequence, `422` invalid range |
| GET | `/api/measurements?limit=&offset=&device_id=` | History, oldest→newest |
| GET | `/api/measurements/latest` | Most recent valid row |
| GET | `/api/status` | Device online/stale + age |
| GET | `/api/health` | Uptime, DB state, row count |
| WS | `/ws` | `hello` on connect, then `{"type":"measurement",...}` |

Payload the ESP32 sends:

```json
{
  "device_id": "esp32-motor-01",
  "sequence": 1000001,
  "uptime_ms": 7000,
  "voltage": 0.412,
  "current": 0.00123,
  "source": "real",
  "calibration_status": "uncalibrated",
  "valid": true,
  "timestamp": "2026-12-06T08:30:00Z"
}
```

The server **recomputes** `power = V × I` and accumulates
`energy += power × elapsed_seconds / 3600` using real arrival timestamps.
Gaps longer than `MAX_ENERGY_GAP_SECONDS` (120 s) are not counted, so downtime
never invents energy. `timestamp` is optional — it is sent only when NTP has set
a clock, and uploads never wait for it (an offline LAN still works).

---

## 8. Configuration

`backend/.env` (copy of `.env.example`):

```ini
DB_PATH=data/measurements.db
HOST=0.0.0.0
PORT=8000
STALE_AFTER_SECONDS=60      # device shown offline after this
MAX_ENERGY_GAP_SECONDS=120  # don't accrue energy across longer gaps
VOLTAGE_MIN=0
VOLTAGE_MAX=60
CURRENT_MIN=0
CURRENT_MAX=35
DEVICE_API_KEY=             # optional shared secret
```

`firmware/include/local_config.h`: server host/port/path, `DEVICE_ID`,
`SEND_INTERVAL_MS`, timeouts, `SENSOR_SAMPLES`.

Database: `backend/data/measurements.db` (SQLite, one table `measurements`).
Delete the file and restart for a clean start.

---

## 9. Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Dashboard loads, "Server: disconnected" | Backend not running, or wrong port. `./backend/run.sh` |
| Cards show `--`, red "Backend unreachable" | API error — check `/api/health` in the browser |
| Device never goes online | No POST arriving. Check Serial for `TX #… HTTP …`; check `SERVER_HOST` in `local_config.h` |
| Serial: `network error -1` | ESP32 can't reach the PC: firewall rule, different subnet, or PC IP changed |
| Current always exactly `0.0000` | Older builds: zero captured before Wi-Fi started. Fixed — zero is retaken after association. Current now shows a ±0.05 A noise floor |
| Serial: `HTTP 422` | Values outside `VOLTAGE_MIN/MAX` or `CURRENT_MIN/MAX` (e.g. sensor disconnected → high voltage) |
| Serial: `HTTP 409` | Duplicate sequence — harmless, firmware advances and continues |
| Serial: `HTTP 401` | `DEVICE_API_KEY` set in `.env` but not sent by the firmware (leave both empty) |
| Values look wrong but plausible | Calibration is unverified. Do Stage D. Never trust `uncalibrated` numbers |
| Charts empty but cards update | Only one sample so far — a line needs two points |
| PC IP changed | Update `SERVER_HOST` in `local_config.h` and re-flash; or set a DHCP reservation |

Check the server log while the ESP32 is running:

```bash
journalctl -u esp32-monitor -f        # systemd
tail -f /tmp/esp32-monitor.log        # nohup
```

---

## 10. Verified test results

| Stage | Result |
|---|---|
| A — backend | 17/17 checks: health, 201 ingest, server-side power, real-elapsed energy, 422 range reject, 409 duplicate, 422 missing `source`, 422 `valid:false`, history, status, latest, WebSocket broadcast |
| B — dashboard | Assets 200, zero external URLs; live chart updates; stale + backend-down states render correctly |
| Firmware | `pio run` SUCCESS — RAM 15.8 %, Flash 77.8 %; safety audit in `docs/SAFETY_AUDIT.md` |
| C — ESP32 (flashed) | Upload hash verified; NVS epoch 2, `TX #2000000… -> HTTP 201` every ~5 s, gaps 4.5–5.4 s; zero offset 2.3644 V plausible; 22 rows stored with `source=real` |
| Real sensors | **not done** — requires multimeter comparison (Stage D) |

Screenshots: `docs/screenshots/` (05 = real ESP32 data).

> Diagnostic note: `pyserial` was installed into `backend/venv` only to capture
> the serial log. The backend does not use it; `requirements.txt` is unchanged.
