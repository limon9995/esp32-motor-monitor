"""Range validation and server-side power/energy calculations."""
from datetime import datetime
from typing import List, Optional

from . import config


def validate_ranges(voltage: float, current: float) -> List[str]:
    """Return a list of human-readable range errors (empty == valid)."""
    errors: List[str] = []
    if not (config.VOLTAGE_MIN <= voltage <= config.VOLTAGE_MAX):
        errors.append(
            f"voltage {voltage} V out of range "
            f"[{config.VOLTAGE_MIN}, {config.VOLTAGE_MAX}] V"
        )
    if not (config.CURRENT_MIN <= current <= config.CURRENT_MAX):
        errors.append(
            f"current {current} A out of range "
            f"[{config.CURRENT_MIN}, {config.CURRENT_MAX}] A"
        )
    return errors


def compute_power(voltage: float, current: float) -> float:
    """Power (W) = Voltage (V) x Current (A)."""
    return voltage * current


def compute_energy(
    prev_received_at: Optional[datetime],
    prev_total_wh: Optional[float],
    power: float,
    received_at: datetime,
    max_gap_seconds: float,
) -> tuple[float, float]:
    """Compute (increment_wh, total_wh) from the ACTUAL elapsed time.

    - First measurement: increment 0, total starts at 0 (no fabricated history).
    - Elapsed time uses the real timestamps, never a fixed 1-second assumption.
    - If the gap exceeds ``max_gap_seconds`` (device was offline), energy is not
      accumulated across the gap, so we never invent energy for downtime.
    """
    if prev_received_at is None:
        return 0.0, 0.0

    elapsed = (received_at - prev_received_at).total_seconds()
    if elapsed <= 0:
        elapsed = 0.0

    increment = 0.0
    if elapsed <= max_gap_seconds:
        increment = power * elapsed / 3600.0  # Wh

    total = (prev_total_wh or 0.0) + increment
    return increment, total


# Power (W) below this counts as "motor off" for the per-run energy counter.
POWER_ON_W = 0.05


def compute_session_energy(
    prev_power: Optional[float],
    prev_session_wh: Optional[float],
    power: float,
    increment_wh: float,
) -> float:
    """Energy of the CURRENT motor run (resets to 0 while the motor is off).

    - motor off (power <= POWER_ON_W) -> 0.0, so the dashboard card reads zero
    - motor just started (previous sample was off) -> this sample's increment
    - motor running -> previous run value + increment
    The lifetime counter (energy_total_wh) is untouched and keeps accumulating.
    """
    if power <= POWER_ON_W:
        return 0.0
    if prev_power is None or prev_power <= POWER_ON_W:
        return increment_wh
    return (prev_session_wh or 0.0) + increment_wh
