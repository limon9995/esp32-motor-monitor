# Deploying to Render (free tier)

Goal: the dashboard and the API run **without your laptop**, and the ESP32 POSTs
straight to the public HTTPS URL. Everything here is free; no card required.

```
ESP32 --Wi-Fi+HTTPS--> https://<your-service>.onrender.com  (Render, Python)
                              |
                              +--> PostgreSQL (Neon free)   <- history
                              +--> static dashboard + WebSocket
```

## Why PostgreSQL and not SQLite

Render's free web service has an **ephemeral disk**: every deploy, restart or
crash wipes `backend/data/measurements.db`. A monitor that forgets its history is
useless, so the history moves to a free Postgres (Neon). SQLite stays the default
for local/LAN runs — nothing changes there.

> Render's own *free* Postgres is deleted **30 days after creation**, so it is not
> an option here. Neon's free tier has no expiry.

## 1. Create the database (Neon, ~2 min)

1. Go to <https://neon.tech> → sign up with GitHub → **Create project**
   (region: `Singapore` to be near the Render service).
2. In **Connection Details** copy the connection string. It looks like:
   ```
   postgresql://USER:PASSWORD@ep-xxx.ap-southeast-1.aws.neon.tech/neondb?sslmode=require
   ```
3. Keep it for step 3. Nothing else to create — the app makes its own tables.

## 2. Connect this repo to Render (once)

Render deploys from GitHub. The repo is already prepared (`render.yaml`):

1. <https://dashboard.render.com/select-repo> → **New** → **Blueprint**.
2. Pick the `esp32-motor-monitor` repository (private is fine; Render asks for
   GitHub permission the first time).
3. Render shows the service from `render.yaml` → **Apply**.
   It builds `backend/` with `pip install -r requirements.txt` and starts
   `uvicorn app.main:app --host 0.0.0.0 --port $PORT`.

## 3. Set the two environment variables

In the service → **Environment**:

| Key | Value |
|-----|-------|
| `DATABASE_URL` | the Neon **pooled** connection string (`...-pooler...`) |
| `ENABLE_DISCOVERY` | `0` (already in `render.yaml`; UDP discovery is LAN-only) |

The Neon project is already linked locally via `neon link`, which writes
`DATABASE_URL`/`DATABASE_URL_UNPOOLED` into the repo-root **`.env.local`**. That
file is git-ignored, so Render cannot see it — copy the pooled value from
`neon env pull` output or the Neon console into the Render dashboard above.
Locally the backend reads `.env.local` automatically (`backend/app/config.py`).


`PYTHON_VERSION=3.12.7` is also set by the blueprint. Save → Render redeploys.

## 4. Check it is live

```bash
curl https://<your-service>.onrender.com/api/health
# {"status":"ok","database":"ok","device_online":false,...}
```

Open the same URL in a browser for the dashboard.

**Note the real hostname.** Render appends a suffix if the name is already taken,
so the final URL may be `esp32-motor-monitor-xxxx.onrender.com`, not exactly what
is in `render.yaml`.

## 5. Move the existing history over (optional)

```bash
cd ~/Documents/ESP32-Motor-Local-Monitor
backend/venv/bin/pip install psycopg2-binary
DATABASE_URL='postgresql://...' backend/venv/bin/python tools/migrate_sqlite_to_postgres.py
```

Ids and timestamps are preserved; running it twice is safe (existing rows are
skipped).

## 6. Point the ESP32 at Render

Edit `firmware/include/local_config.h`:

```c
#define USE_CLOUD 1
#define CLOUD_HOST "esp32-motor-monitor-xxxx.onrender.com"   // <- step 4
```

Then:

```bash
cd ~/Documents/ESP32-Motor-Local-Monitor/firmware
pio run -t upload
```

TLS is verified against **ISRG Root X1** (`firmware/include/root_ca.h`), the root
Render's Let's Encrypt certificates chain to. `setInsecure()` is never used.
Uploads only start once NTP has set the clock — mbedTLS rejects a valid
certificate while the device still thinks it is 1970.

Going back to LAN mode: `USE_CLOUD 0` and reflash. No other file changes.

## Free-tier limits worth knowing

| Limit | Effect here |
|-------|-------------|
| Spins down after 15 min with **no requests** | The ESP32 posts every 2 s, so the service never goes idle — it stays awake 24/7 |
| 750 instance-hours/month | One always-on service is ~720 h — fits, but it is the whole budget |
| Cold start ~50 s after a long outage | The firmware retries with backoff; a missed sample is logged, not lost silently |
| 512 MB RAM, shared CPU | Fine for this app |
| Ephemeral disk | Why the database is external |

## Optional hardening (not done yet)

- `DEVICE_API_KEY` is already supported in `app/api.py`: set it on Render and add
  the same string to the firmware payload. Without it, anyone who knows the URL
  can POST fake measurements.
- The dashboard itself is public and read-only. Add a reverse-proxy login
  (Cloudflare Access, free) if you do not want it listed publicly.
