# Firmware safety audit — pre-flash

Scope: `firmware/src/main.cpp` (641 lines) + `firmware/include/local_config.h`,
cross-checked against the backend contract. No hardware was touched, nothing was
flashed, no systemd unit or retention job was installed.

Legend: **PASS** = verified, no change needed · **FIXED** = defect found and
corrected in this pass · **RISK** = cannot be resolved in software, your action.

---

## 1. GPIO35 voltage / GPIO34 current — PASS (hardened)

| Check | Result |
|---|---|
| Voltage on GPIO35 (ADC1_CH7) | OK |
| Current on GPIO34 (ADC1_CH6) | OK |
| Both pins are ADC1 | OK — ADC1 stays usable while Wi-Fi is on (ADC2 does not) |
| Pins are input-only (34–39) | OK — they physically cannot drive a motor, relay or anything else |
| No `pinMode(..., OUTPUT)` anywhere | OK — only two `INPUT` calls (lines 186-187) |
| Attenuation / resolution | `ADC_11db` per pin, `analogReadResolution(12)` |

**Fixed:** the pins were only macros, so editing `secrets.h` could silently move
a reading to a different channel. Added compile-time guards:

```cpp
static_assert(VOLTAGE_PIN == 35, "VOLTAGE_PIN must be GPIO35 (ADC1_CH7)");
static_assert(CURRENT_PIN == 34, "CURRENT_PIN must be GPIO34 (ADC1_CH6)");
```

## 2. ADC sampling, filtering, invalid readings — FIXED

**Before:** a plain mean of 8 samples. No spike rejection, no open-circuit
detection, and the only "invalid handling" was clamping negatives to 0.

Problems:
- One 4095 mV switching spike pulled the mean up and was transmitted as a real voltage.
- A disconnected sensor reads ~0 mV → 0.00 V → looks like a legitimate "0 V".
- Nothing told you the ADC was railed.

**Corrections:**
- `readMedianMillivolts()`: median of 9 samples per channel. Rejects up to 4
  corrupt samples out of 9, and can only ever return a value that was actually
  sampled. Verified on the host: 4 high spikes → exact value recovered;
  4 dropouts → exact value recovered; 5000 random sets → output always within
  the observed min/max.
- `checkAdcHealth()`: warns on Serial when a channel rails (≤5 mV or
  ≥3280 mV), reporting the state change only (no log spam).
- Out-of-range values are still **transmitted unchanged** (never clamped into
  a plausible-looking number). The server rejects them with `422`, the firmware
  logs `REJECTED` and drops that sample explicitly.

**Residual (honest limits):** a median is not a validity proof. 5 simultaneous
bad samples out of 9 bias it. A disconnected voltage sensor that happens to sit
at mid-scale cannot be detected in firmware — only Stage D (multimeter) can.

## 3. ACS712 zero-current calibration — FIXED (fails closed)

**Before:** 50 samples averaged at boot (250 ms), no plausibility test.

**The defect:** an unpowered or unconnected ACS712 reads ~0 V. That becomes the
"zero offset", so `(2.5 − 0) / 0.185 ≈ 13.5 A` is computed from a sensor that is
not even connected — a plausible-looking current the server would accept.

**Correction:** the offset must sit in **1.0–4.0 V** (Vcc/2 on a 5 V module).
Outside that window the firmware:

- prints `ACS712 zero-current offset: … IMPLAUSIBLE` plus wiring instructions,
- sets `currentZeroPlausible = false`,
- **transmits nothing at all**, repeating `MEASUREMENT WITHHELD: …` every 5 s.

The dashboard then honestly shows the device as offline instead of displaying a
fabricated current. Test mode bypasses the gate (no sensor involved).

**Residual:** a floating pin that happens to sit inside 1.0–4.0 V will calibrate
to "0 A" and look healthy. Not detectable without current actually flowing —
Stage D (load on, compare with a clamp meter) is the only way to catch it.

## 3b. Zero-offset timing bug — FOUND AFTER FLASHING, FIXED

Observed on the real board: the boot zero was measured **before** the Wi-Fi
radio started, at `2.3613 V`. In normal operation the ACS712 idles at
`2.3048 V` — the ratiometric 0 A level follows Vcc, and Vcc drops when the
radio transmits. That 56 mV step equals **0.31 A at 185 mV/A**, so every
computed current was negative and clamped to `0.0000` — a permanent "no
current" reading.

Fix: the zero is re-measured once, after the first Wi-Fi association plus a
2.5 s settle, in the same electrical state used for measurements. Guarded so it
never runs if the link only comes up >120 s after boot (a load could already be
running, and re-zeroing on it would cancel the real current).

Verified: `delta` now oscillates around 0 mV instead of sitting at −55 mV.

## 4. NVS boot counter / sequence persistence — FIXED

**Before:** `prefs.begin()` result ignored, `putUInt()` result ignored, and
`bootEpoch * 1000000UL` could overflow 32 bits once the epoch passed ~4295.
If NVS failed, every boot would start at epoch 0 and collide with stored rows
(`409`) until the counter caught up.

**Corrections:**
- `begin()` checked; on failure the epoch comes from `esp_random()` and the
  counter starts at a random offset, with a loud `ERROR:` line.
- `putUInt()` failure is reported.
- Epoch is capped: `> 4000` resets to 1, and the counter-rollover path wraps the
  epoch instead of overflowing the multiply.

**Verified:** host test proves ranges never overlap for epochs 1…4000 and the
largest possible sequence (`4000999999`) fits `uint32`. Against the live API:
boot 1 `1000001` → `201`, boot 2 `2000000` → `201`, and a repeat of `1000001` →
`409` (handled as "already stored", sequence advanced, no data lost).

## 5. No dummy/test value can be reported as real — FIXED

Firmware:
- `USE_TEST_DATA` is the single switch; `source` is chosen at **compile time**
  (`"test"` / `"real"`), not at runtime, so it cannot drift mid-run.
- Test mode now emits a build warning:
  `WARNING: USE_TEST_DATA is enabled — every payload is tagged source="test"`.
- `USE_TEST_DATA` + `SENSOR_CALIBRATED` together is a hard `#error`.
- Test constants are only reachable inside `if (USE_TEST_DATA)`.

Backend (gap found):
- `source` was **optional with default `"real"`** — a client that forgot the
  field would be stored as genuine sensor data. Now **required**:
  a payload without it returns `422 missing: source` and is not stored.

Also already enforced: `valid:false` → `422` (refuses to store device-flagged
invalid data); `power`/`energy_wh` from the client are ignored and recomputed.

## 6. No motor control — PASS

Grep for `digitalWrite`, `ledc`, `dacWrite`, `analogWrite`, `tone`,
`gpio_set_level`, `pinMode(..., OUTPUT)`: **no matches**. The firmware only
reads two ADC inputs and uses Wi-Fi. There is no relay, contactor, MOSFET or
enable pin anywhere in the code, so it cannot start, stop or energise the motor.

Two notes, not defects:
- The boot-time zero calibration assumes the motor is **off**; the firmware
  cannot enforce that. Power the board with the motor de-energised.
- Nothing in this system is a safety interlock. Do not rely on it to protect
  hardware or people.

## 7. `uncalibrated` stays visible — PASS

Verified with a real (non-test) row: the dashboard shows the amber banner
*"Real sensor data, but calibration is unverified. Compare against a multimeter
before trusting values."* and System Information → Calibration =
*"Not calibrated (unverified)"*. Screenshot:
`docs/screenshots/04-real-uncalibrated.png`.

The value comes from the firmware (`calibration_status`) and is stored on every
row, so history keeps its provenance too.

**Residual:** `SENSOR_CALIBRATED` is a manual claim. The build now prints
`NOTE: SENSOR_CALIBRATED is enabled — only set this after a multimeter
comparison`, but nothing can verify it for you.

---

## Corrections applied in this pass

| # | File | Change |
|---|---|---|
| 1 | `firmware/src/main.cpp` | `static_assert` on GPIO35/GPIO34 |
| 2 | `firmware/src/main.cpp` | median-of-9 filter replaces plain mean |
| 3 | `firmware/src/main.cpp` | ADC rail / open-circuit warnings |
| 4 | `firmware/src/main.cpp` | ACS712 zero plausibility gate, fail closed |
| 5 | `firmware/src/main.cpp` | NVS `begin`/`put` checks, epoch cap, random fallback |
| 6 | `firmware/src/main.cpp` | Wi-Fi retry no longer aborts an association every 5 s |
| 7 | `firmware/src/main.cpp` | backoff counter clamped (no uint8 wrap) |
| 8 | `firmware/include/local_config.h` | `SENSOR_SAMPLES` 8 → 9 (median needs an odd count) |
| 9 | `backend/app/schemas.py` | `source` is now required (no default `"real"`) |

Rebuild after all changes: **SUCCESS**, RAM 15.8 %, Flash 77.8 %.
Backend suite: **17/17** (added: missing `source` → 422, `valid:false` → 422).

## RISK — hardware, needs your decision

**The 5:1 divider saturates the ADC at ~16.5 V, and above that the module can
push >3.3 V into GPIO35.** The blue module is sold as "0–25 V", but its 5 V
output assumes a 5 V MCU. On a 3.3 V ESP32:

- 0–16.5 V → representable (16.5 V = ADC full scale);
- 16.5–25 V → the ADC rails **and** the pin sees up to 5 V → possible damage.

Until the real divider ratio is measured, treat **16.5 V as the hard ceiling**
on the voltage input. Options: stay below it, add a series resistor / 3.3 V
clamp, or use a module with a proper 3.3 V-safe divider. The firmware now warns
on Serial when the channel rails, but it cannot protect the pin.

## Before/after flashing checklist

1. UFW rule **applied by the user (2026-12-06 14:21)**: `allow from 192.168.10.0/24 to any port 8000 proto tcp`. Verify from another device on the same Wi-Fi.
2. Power the ESP32 with the motor **off** (zero calibration).
3. Watch Serial: expect a plausible offset (~2.4–2.6 V), then `TX #… HTTP 201`.
4. Keep `SENSOR_CALIBRATED false` until the multimeter comparison is done.
5. Do not exceed 16.5 V on the voltage input before the divider is measured.
