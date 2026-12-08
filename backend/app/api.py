"""HTTP API: ingest measurements, expose history/status/health."""
import json
import time
from datetime import datetime
from typing import List, Optional

from fastapi import APIRouter, Depends, HTTPException, Query
from sqlalchemy import func
from sqlalchemy.orm import Session

from . import calculations, config
from .database import get_db
from .models import Measurement, utcnow
from .schemas import HealthOut, MeasurementIn, MeasurementOut, StatusOut
from .websocket_manager import manager

router = APIRouter(prefix="/api", tags=["measurements"])

_START_TIME = time.time()


def _latest(db: Session, device_id: Optional[str] = None) -> Optional[Measurement]:
    q = db.query(Measurement).filter(Measurement.valid.is_(True))
    if device_id:
        q = q.filter(Measurement.device_id == device_id)
    return q.order_by(Measurement.received_at.desc(), Measurement.id.desc()).first()


def _age_seconds(measurement: Optional[Measurement]) -> Optional[float]:
    if not measurement or not measurement.received_at:
        return None
    return max(0.0, (utcnow() - measurement.received_at).total_seconds())


@router.post("/measurements", response_model=MeasurementOut, status_code=201)
async def create_measurement(payload: MeasurementIn, db: Session = Depends(get_db)):
    # 1) Optional shared key --------------------------------------------------
    if config.DEVICE_API_KEY and (payload.api_key or "") != config.DEVICE_API_KEY:
        raise HTTPException(status_code=401, detail="Invalid device API key")

    # 2) Never store something the device itself flagged invalid --------------
    if not payload.valid:
        raise HTTPException(
            status_code=422,
            detail="Measurement flagged invalid by device; refusing to store fabricated data",
        )

    # 3) Range validation ------------------------------------------------------
    errors = calculations.validate_ranges(payload.voltage, payload.current)
    if errors:
        raise HTTPException(status_code=422, detail={"errors": errors})

    # 4) Idempotency: reject a reused sequence number -------------------------
    if payload.sequence is not None:
        dup = (
            db.query(Measurement)
            .filter(
                Measurement.device_id == payload.device_id,
                Measurement.sequence == payload.sequence,
            )
            .first()
        )
        if dup:
            raise HTTPException(
                status_code=409,
                detail="Duplicate measurement (same device_id + sequence)",
            )

    received_at = utcnow()
    prev = _latest(db, payload.device_id)

    # 5) Dedupe identical rapid repeats when no sequence is provided ----------
    if payload.sequence is None and prev is not None:
        same_values = (
            abs(prev.voltage - payload.voltage) < 1e-9
            and abs(prev.current - payload.current) < 1e-9
        )
        if same_values and (received_at - prev.received_at).total_seconds() < 2.0:
            raise HTTPException(
                status_code=409,
                detail="Duplicate measurement (identical values within 2 s)",
            )

    # 6) Server-side power + energy (never trust client math) -----------------
    power = calculations.compute_power(payload.voltage, payload.current)
    increment, total = calculations.compute_energy(
        prev.received_at if prev else None,
        prev.energy_total_wh if prev else None,
        power,
        received_at,
        config.MAX_ENERGY_GAP_SECONDS,
    )
    session = calculations.compute_session_energy(
        prev.power if prev else None,
        prev.energy_session_wh if prev else None,
        power,
        increment,
    )

    measurement = Measurement(
        device_id=payload.device_id,
        sequence=payload.sequence,
        client_timestamp=payload.timestamp,
        received_at=received_at,
        voltage=payload.voltage,
        current=payload.current,
        power=power,
        energy_increment_wh=increment,
        energy_total_wh=total,
        energy_session_wh=session,
        valid=True,
        source=payload.source,
        calibration_status=payload.calibration_status,
        raw_json=json.dumps(payload.model_dump(exclude={"api_key"})),
    )
    db.add(measurement)
    db.commit()
    db.refresh(measurement)

    # 7) Broadcast to dashboards ----------------------------------------------
    await manager.broadcast(
        {
            "type": "measurement",
            "data": measurement.to_dict(),
            "status": {
                "device_online": True,
                "age_seconds": 0.0,
                "stale_after_seconds": config.STALE_AFTER_SECONDS,
            },
        }
    )

    return measurement.to_dict()


@router.get("/measurements", response_model=List[MeasurementOut])
def list_measurements(
    limit: int = Query(100, ge=1, le=1000),
    offset: int = Query(0, ge=0),
    device_id: Optional[str] = None,
    db: Session = Depends(get_db),
):
    q = db.query(Measurement).filter(Measurement.valid.is_(True))
    if device_id:
        q = q.filter(Measurement.device_id == device_id)
    rows = (
        q.order_by(Measurement.received_at.desc(), Measurement.id.desc())
        .offset(offset)
        .limit(limit)
        .all()
    )
    rows.reverse()  # oldest first (chart friendly)
    return [m.to_dict() for m in rows]


@router.get("/measurements/latest", response_model=MeasurementOut)
def latest_measurement(device_id: Optional[str] = None, db: Session = Depends(get_db)):
    m = _latest(db, device_id)
    if not m:
        raise HTTPException(status_code=404, detail="No measurements yet")
    return m.to_dict()


@router.get("/status", response_model=StatusOut)
def status(device_id: Optional[str] = None, db: Session = Depends(get_db)):
    m = _latest(db, device_id)
    age = _age_seconds(m)
    online = age is not None and age <= config.STALE_AFTER_SECONDS
    return StatusOut(
        device_online=online,
        last_measurement_at=(m.received_at.isoformat() + "Z") if m else None,
        age_seconds=age,
        source=m.source if m else None,
        calibration_status=m.calibration_status if m else None,
        stale_after_seconds=config.STALE_AFTER_SECONDS,
    )


@router.get("/health", response_model=HealthOut)
def health(db: Session = Depends(get_db)):
    m = _latest(db)
    age = _age_seconds(m)
    online = age is not None and age <= config.STALE_AFTER_SECONDS
    try:
        count = db.query(func.count(Measurement.id)).scalar() or 0
        db_status = "ok"
    except Exception:  # pragma: no cover - defensive
        count = 0
        db_status = "error"
    return HealthOut(
        status="ok" if db_status == "ok" else "degraded",
        uptime_seconds=round(time.time() - _START_TIME, 1),
        database=db_status,
        device_online=bool(online),
        last_measurement_at=(m.received_at.isoformat() + "Z") if m else None,
        measurement_count=int(count),
    )
