"""FastAPI application entry point.

Serves the REST API (/api/*), the live WebSocket (/ws) and the static
dashboard (/) from a single origin so the ESP32 and browser share a host.
"""
import asyncio
import logging
from pathlib import Path

from fastapi import FastAPI, WebSocket, WebSocketDisconnect
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles

from . import config
from .api import router
from .database import SessionLocal, init_db
from .discovery import DiscoveryResponder
from .models import Measurement, utcnow
from .websocket_manager import manager

app = FastAPI(title="ESP32 Motor Monitor — Local", version="1.0.0")

logging.basicConfig(level=logging.INFO, format="%(levelname)s:     %(message)s")

_discovery: DiscoveryResponder | None = None

app.add_middleware(
    CORSMiddleware,
    allow_origins=["*"],  # LAN-only deployment
    allow_methods=["*"],
    allow_headers=["*"],
)

app.include_router(router)

FRONTEND = config.FRONTEND_DIR
if (FRONTEND / "css").is_dir():
    app.mount("/css", StaticFiles(directory=FRONTEND / "css"), name="css")
if (FRONTEND / "js").is_dir():
    app.mount("/js", StaticFiles(directory=FRONTEND / "js"), name="js")


@app.on_event("startup")
def _startup() -> None:
    init_db()
    # LAN mode only: lets the ESP32 find this PC after any Wi-Fi / DHCP change.
    # The hosted backend is reached by hostname, so this is off in the cloud.
    if not config.ENABLE_DISCOVERY:
        return
    global _discovery
    _discovery = DiscoveryResponder()
    _discovery.start()


@app.on_event("shutdown")
def _shutdown() -> None:
    global _discovery
    if _discovery is not None:
        _discovery.stop()
        _discovery = None


@app.get("/", include_in_schema=False)
def index():
    # No-store: the dashboard is edited often and a cached copy hides new fixes.
    return FileResponse(
        FRONTEND / "index.html", headers={"Cache-Control": "no-store"}
    )


@app.websocket("/ws")
async def websocket_endpoint(websocket: WebSocket):
    await manager.connect(websocket)
    try:
        # Send an immediate snapshot so a fresh tab knows the current status.
        db = SessionLocal()
        try:
            last = (
                db.query(Measurement)
                .filter(Measurement.valid.is_(True))
                .order_by(Measurement.received_at.desc(), Measurement.id.desc())
                .first()
            )
            age = None
            if last:
                age = max(0.0, (utcnow() - last.received_at).total_seconds())
            await websocket.send_json(
                {
                    "type": "hello",
                    "status": {
                        "device_online": bool(
                            age is not None and age <= config.STALE_AFTER_SECONDS
                        ),
                        "age_seconds": age,
                        "stale_after_seconds": config.STALE_AFTER_SECONDS,
                    },
                }
            )
        finally:
            db.close()

        # Keep the socket open; ignore any client messages.
        while True:
            await websocket.receive_text()
    except WebSocketDisconnect:
        await manager.disconnect(websocket)
    except Exception:
        await manager.disconnect(websocket)
