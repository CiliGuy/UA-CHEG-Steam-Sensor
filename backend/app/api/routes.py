"""
REST API Route Handlers.
Exposes HTTP GET endpoints for React historical charting and POST endpoints
for manual actuator control, E-Stop latching/release, and PID configuration.
"""

from typing import List
from fastapi import APIRouter, Depends, HTTPException, status
from sqlalchemy.orm import Session
from sqlalchemy import desc

from app.database import get_db
from app.models import TelemetryRecord
from app.schemas import (
    PIDConfigRequest,
    PIDStatusResponse,
    ServoCommandRequest,
    TelemetryResponse,
)
from app.mqtt_client import send_estop_command, send_servo_command
from app.control.pid import pid_controller

router = APIRouter(prefix="/api", tags=["Reactor"])


@router.get("/telemetry/latest", response_model=TelemetryResponse)
def get_latest_telemetry(db: Session = Depends(get_db)):
    """Fetch the most recent reading received from the ESP32."""
    record = db.query(TelemetryRecord).order_by(desc(TelemetryRecord.id)).first()
    if not record:
        raise HTTPException(status_code=404, detail="No telemetry data recorded yet")
    return record


@router.get("/telemetry/history", response_model=List[TelemetryResponse])
def get_telemetry_history(limit: int = 50, db: Session = Depends(get_db)):
    """Fetch recent readings for charting in React."""
    records = db.query(TelemetryRecord).order_by(desc(TelemetryRecord.id)).limit(limit).all()
    return records[::-1]  # Return in chronological order for line charts


@router.post("/actuator/servo", status_code=status.HTTP_200_OK)
def override_servo_angle(command: ServoCommandRequest):
    """
    Manual valve override. Automatically switches PID to MANUAL mode so
    closed-loop control never fights an operator command.
    """
    if pid_controller.is_estop_active():
        raise HTTPException(
            status_code=status.HTTP_409_CONFLICT,
            detail="Emergency Stop is active. Call POST /api/actuator/emergency-stop/release first.",
        )

    pid_controller.set_manual_override()
    success = send_servo_command(command.angle)
    if not success:
        raise HTTPException(
            status_code=500,
            detail="Failed to publish command to MQTT broker",
        )
    return {
        "status": "success",
        "requested_angle": command.angle,
        "pid_mode": "MANUAL",
    }


@router.post("/actuator/emergency-stop")
def trigger_emergency_stop():
    """
    Disarms PID, seals steam valve to 0 deg (0% open, verified in esp32_firmware.cpp),
    and engages the ESP32's latching esp32/cmd/estop interlock.
    """
    SAFE_VALVE_ANGLE = 0  # Confirmed in esp32_firmware.cpp: 0 deg -> 0% open (2.0 V closed)
    pid_controller.trigger_estop("Manual Emergency Stop triggered via API")

    servo_ok = send_servo_command(SAFE_VALVE_ANGLE)
    estop_ok = send_estop_command(True)
    if not (servo_ok and estop_ok):
        raise HTTPException(status_code=500, detail="Failed to transmit E-Stop to MQTT broker")

    return {
        "status": "EMERGENCY_STOP_TRIGGERED",
        "actuator_forced_angle": SAFE_VALVE_ANGLE,
        "estop_latched": True,
        "pid_mode": "MANUAL",
    }


@router.post("/actuator/emergency-stop/release")
def release_emergency_stop():
    """
    Releases the latching E-Stop on both the backend and ESP32.
    Valve remains closed (0 deg) and PID remains in MANUAL until re-commanded.
    """
    pid_controller.release_estop()
    estop_ok = send_estop_command(False)
    if not estop_ok:
        raise HTTPException(status_code=500, detail="Failed to transmit E-Stop release to MQTT broker")

    return {
        "status": "EMERGENCY_STOP_RELEASED",
        "estop_latched": False,
        "pid_mode": "MANUAL",
    }


@router.get("/pid/status", response_model=PIDStatusResponse)
def get_pid_status():
    """Returns current PID mode, setpoint, gains, and live P/I/D diagnostics."""
    return pid_controller.get_status()


@router.post("/pid/config", response_model=PIDStatusResponse)
def update_pid_config(config: PIDConfigRequest):
    """
    Partially updates PID settings (toggle AUTO/MANUAL, change setpoint,
    tune Kp/Ki/Kd, adjust safety limits, or reset integral).
    """
    try:
        updated = pid_controller.update_config(
            enabled=config.enabled,
            setpoint=config.setpoint,
            kp=config.kp,
            ki=config.ki,
            kd=config.kd,
            max_safe_temp=config.max_safe_temp,
            max_safe_pressure=config.max_safe_pressure,
            reset_integral=config.reset_integral,
        )
        return updated
    except ValueError as exc:
        raise HTTPException(status_code=status.HTTP_409_CONFLICT, detail=str(exc))