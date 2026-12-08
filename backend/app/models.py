"""SQLAlchemy models."""
from datetime import datetime

from sqlalchemy import (
    Boolean,
    Column,
    DateTime,
    Float,
    Index,
    Integer,
    String,
    Text,
)

from .database import Base


def utcnow() -> datetime:
    """Naive UTC timestamp (stored consistently in SQLite)."""
    return datetime.utcnow()


class Measurement(Base):
    __tablename__ = "measurements"

    id = Column(Integer, primary_key=True, index=True)
    device_id = Column(String(64), nullable=False, index=True)
    sequence = Column(Integer, nullable=True)
    client_timestamp = Column(String(40), nullable=True)
    received_at = Column(DateTime, nullable=False, default=utcnow, index=True)

    voltage = Column(Float, nullable=False)
    current = Column(Float, nullable=False)
    power = Column(Float, nullable=False)  # recomputed server-side = V * I

    energy_increment_wh = Column(Float, nullable=False, default=0.0)
    energy_total_wh = Column(Float, nullable=False, default=0.0)
    # Energy of the current motor run: reset to 0 whenever the motor stops.
    energy_session_wh = Column(Float, nullable=False, default=0.0)

    valid = Column(Boolean, nullable=False, default=True)
    source = Column(String(16), nullable=False, default="real")  # test | real
    calibration_status = Column(String(24), nullable=False, default="uncalibrated")
    raw_json = Column(Text, nullable=True)

    __table_args__ = (
        Index("ix_device_sequence", "device_id", "sequence"),
        Index("ix_device_received", "device_id", "received_at"),
    )

    def to_dict(self) -> dict:
        return {
            "id": self.id,
            "device_id": self.device_id,
            "sequence": self.sequence,
            "client_timestamp": self.client_timestamp,
            "received_at": self.received_at.isoformat() + "Z" if self.received_at else None,
            "voltage": self.voltage,
            "current": self.current,
            "power": self.power,
            "energy_increment_wh": self.energy_increment_wh,
            "energy_total_wh": self.energy_total_wh,
            "energy_session_wh": self.energy_session_wh,
            "valid": self.valid,
            "source": self.source,
            "calibration_status": self.calibration_status,
        }
