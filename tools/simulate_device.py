#!/usr/bin/env python3
"""Send clearly-labelled TEST measurements to the local backend.

Use this to prove the pipeline (HTTP -> SQLite -> WebSocket -> dashboard)
works before the ESP32 is flashed. Every row is stored with source="test" and
the dashboard shows a TEST DATA banner, so simulated values can never be
mistaken for real sensor readings.

Usage:
    python3 tools/simulate_device.py                 # 60 s, 2 s interval
    python3 tools/simulate_device.py --seconds 20 --interval 1
    python3 tools/simulate_device.py --url http://192.168.10.50:8000
"""
import argparse
import json
import math
import random
import time
import urllib.error
import urllib.request

def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:8000")
    ap.add_argument("--device-id", default="esp32-motor-01")
    ap.add_argument("--interval", type=float, default=2.0)
    ap.add_argument("--seconds", type=float, default=60.0)
    args = ap.parse_args()

    endpoint = args.url.rstrip("/") + "/api/measurements"
    base_seq = int(time.time()) % 1_000_000 * 1000
    sent = 0
    t0 = time.time()

    print(f"Simulating device '{args.device_id}' -> {endpoint}")
    print(f"Every {args.interval}s for {args.seconds}s, all rows tagged source=test")

    try:
        while time.time() - t0 < args.seconds:
            phase = (time.time() - t0) / 6.0
            voltage = 11.9 + 0.35 * math.sin(phase) + random.uniform(-0.05, 0.05)
            current = 0.55 + 0.25 * math.sin(phase * 1.7 + 1.0) + random.uniform(-0.02, 0.02)

            payload = {
                "device_id": args.device_id,
                "sequence": base_seq + sent,
                "voltage": round(max(voltage, 0.0), 3),
                "current": round(max(current, 0.0), 4),
                "source": "test",
                "calibration_status": "uncalibrated",
                "valid": True,
                "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            }
            body = json.dumps(payload).encode()
            req = urllib.request.Request(
                endpoint, data=body, method="POST",
                headers={"Content-Type": "application/json"},
            )
            try:
                with urllib.request.urlopen(req, timeout=5) as resp:
                    data = json.loads(resp.read().decode())
                    print(
                        f"  #{payload['sequence']} {payload['voltage']:.2f} V "
                        f"{payload['current']:.3f} A -> HTTP {resp.status} "
                        f"(power {data.get('power', 0):.2f} W, "
                        f"energy {data.get('energy_total_wh', 0):.3f} Wh)"
                    )
                    sent += 1
            except urllib.error.HTTPError as e:
                print(f"  #{payload['sequence']} rejected: HTTP {e.code} {e.read().decode()[:120]}")
            except Exception as e:  # noqa: BLE001
                print(f"  POST failed: {e}")

            time.sleep(args.interval)
    except KeyboardInterrupt:
        pass

    print(f"Done. Sent {sent} test measurements.")

if __name__ == "__main__":
    main()
