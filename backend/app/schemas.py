"""
Data Validation & Serialization Schemas (Pydantic).
Enforces hardware safety boundaries on incoming web commands and
serializes database records and PID state into clean JSON responses.
"""

from datetime import datetime
from typing import Optional
from pydantic import BaseModel, Field


class ServoCommandRequest(BaseModel):
    angle: int = Field(..., ge=0, le=180, description="Angle from 0 to 180 degrees")


class TelemetryResponse(BaseModel):
    id: int
    timestamp: datetime
    temperature: float
    pressure: float
    time: float

    class Config:
        from_attributes = True


class PIDConfigRequest(BaseModel):
    enabled: Optional[bool] = Field(
        None, description="True for AUTO closed-loop PID control, False for MANUAL"
    )
    setpoint: Optional[float] = Field(
        None, ge=0.0, le=140.0, description="Target inner reactor temperature in °C"
    )
    kp: Optional[float] = Field(None, ge=0.0, le=100.0, description="Proportional gain")
    ki: Optional[float] = Field(None, ge=0.0, le=10.0, description="Integral gain")
    kd: Optional[float] = Field(None, ge=0.0, le=200.0, description="Derivative gain")
    max_safe_temp: Optional[float] = Field(
        None, ge=20.0, le=150.0, description="Software over-temp cutoff (°C)"
    )
    max_safe_pressure: Optional[float] = Field(
        None, ge=10.0, le=200.0, description="Software over-pressure cutoff (psig)"
    )
    reset_integral: bool = Field(
        False, description="If True, zeroes accumulated integral error"
    )


class PIDStatusResponse(BaseModel):
    mode: str
    enabled: bool
    estop_active: bool
    safety_trip_reason: Optional[str] = None
    setpoint: float
    kp: float
    ki: float
    kd: float
    max_safe_temp: float
    max_safe_pressure: float
    last_temperature: Optional[float] = None
    last_pressure: Optional[float] = None
    last_error: float
    p_term: float
    i_term: float
    d_term: float
    last_output_angle: int