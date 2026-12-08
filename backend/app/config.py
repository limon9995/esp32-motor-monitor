"""Central configuration loaded from environment / .env.

Nothing here exposes secrets in logs. The device API key is optional and only
used if the device is configured to send it.
"""
import os
from pathlib import Path

from dotenv import load_dotenv

BASE_DIR = Path(__file__).resolve().parent.parent  # backend/

# Loading order matters. `neon link` / `neon checkout` write the repo-root
# .env.local (DATABASE_URL, ...); backend/.env holds local overrides. python-
# dotenv never overwrites a variable that is already set, so .env.local wins for
# the keys it defines and everything else comes from backend/.env.
load_dotenv(BASE_DIR.parent / ".env.local")
load_dotenv(BASE_DIR / ".env")

# --- Storage -----------------------------------------------------------------
# Local runs use a SQLite file. Hosted runs (Render free tier) have an ephemeral
# disk, so they set DATABASE_URL to a PostgreSQL DSN (Neon/Supabase) instead.
DATABASE_URL = os.getenv("DATABASE_URL", "")

DB_PATH = os.getenv("DB_PATH", "data/measurements.db")
if not os.path.isabs(DB_PATH):
    DB_PATH = str(BASE_DIR / DB_PATH)

# --- Server ------------------------------------------------------------------
HOST = os.getenv("HOST", "0.0.0.0")
PORT = int(os.getenv("PORT", "8000"))

# --- LAN discovery -----------------------------------------------------------
# The UDP responder only makes sense on a LAN; the hosted deployment reaches the
# backend by hostname, so it is switched off with ENABLE_DISCOVERY=0.
ENABLE_DISCOVERY = os.getenv("ENABLE_DISCOVERY", "1").lower() not in ("0", "false", "no")

# --- Freshness / energy ------------------------------------------------------
# A device is considered offline if no valid measurement arrived in this window.
STALE_AFTER_SECONDS = float(os.getenv("STALE_AFTER_SECONDS", "60"))
# If the gap between two valid measurements is longer than this, we do NOT
# accumulate energy across the gap (avoids fabricating energy over downtime).
MAX_ENERGY_GAP_SECONDS = float(os.getenv("MAX_ENERGY_GAP_SECONDS", "120"))

# --- Validation ranges -------------------------------------------------------
# Wide-but-sane bounds used to reject garbage. A 12 V system with a 0-25 V
# divider and an ACS712 (5/20/30 A) lives comfortably inside these.
VOLTAGE_MIN = float(os.getenv("VOLTAGE_MIN", "0"))
VOLTAGE_MAX = float(os.getenv("VOLTAGE_MAX", "60"))
CURRENT_MIN = float(os.getenv("CURRENT_MIN", "0"))
CURRENT_MAX = float(os.getenv("CURRENT_MAX", "35"))

# Optional shared key the device must present in the JSON body. Empty = disabled.
DEVICE_API_KEY = os.getenv("DEVICE_API_KEY", "")

# --- Static frontend ---------------------------------------------------------
FRONTEND_DIR = BASE_DIR.parent / "frontend"
