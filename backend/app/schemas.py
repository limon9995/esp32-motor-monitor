"""Pydantic request/response schemas."""
from typing import Literal, Optional

from pydantic import BaseModel, ConfigDict, Field


class MeasurementIn(BaseModel):
    """Payload posted by the ESP32 (or a labelled test client)."""

    device_id: str = Field(..., min_length=1, max_length=64)

    voltage: float = Field(..., allow_inf_nan=False)
    current: float = Field(..., allow_inf_nan=False)

    # Optional: the device may send its own power/energy, but the server always
    # recomputes power and accumulates energy itself. Values here are ignored.
    power: Optional[float] = Field(default=None, allow_inf_nan=False)
    energy_wh: Optional[float] = Field(default=None, allow_inf_nan=False)

    sequence: Optional[int] = Field(default=None, ge=0)
    timestamp: Optional[str] = Field(default=None, max_length=40)

    # Data provenance. `source` is REQUIRED on purpose: a client that forgets
    # it must be rejected, never silently stored as real sensor data.
    valid: bool = True
    source: Literal["test", "real"]
    calibration_status: Literal["uncalibrated", "calibrated", "unknown"] = "uncalibrated"

    api_key: Optional[str] = None


class MeasurementOut(BaseModel):
    model_config = ConfigDict(from_attributes=True)

    id: int
    device_id: str
    sequence: Optional[int] = None
    client_timestamp: Optional[str] = None
    received_at: str
    voltage: float
    current: float
    power: float
    energy_increment_wh: float
    energy_total_wh: float
    energy_session_wh: float = 0.0
    valid: bool
    source: str
    calibration_status: str


class StatusOut(BaseModel):
    device_online: bool
    last_measurement_at: Optional[str] = None
    age_seconds: Optional[float] = None
    source: Optional[str] = None
    calibration_status: Optional[str] = None
    stale_after_seconds: float


class HealthOut(BaseModel):
    status: str
    uptime_seconds: float
    database: str
    device_online: bool
    last_measurement_at: Optional[str] = None
    measurement_count: int
