#!/usr/bin/env bash
# One-command backend startup.
# Usage: ./run.sh            (foreground)
#        PORT=8000 ./run.sh  (override port)
set -euo pipefail
cd "$(dirname "$0")"

if [ ! -x venv/bin/uvicorn ]; then
  echo "Virtualenv missing. Creating it and installing requirements..."
  python3 -m venv venv
  ./venv/bin/pip install --upgrade pip
  ./venv/bin/pip install -r requirements.txt
fi

HOST="${HOST:-0.0.0.0}"
PORT="${PORT:-8000}"
exec ./venv/bin/uvicorn app.main:app --host "$HOST" --port "$PORT"
