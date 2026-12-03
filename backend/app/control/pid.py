"""
Thread-Safe Discrete PID Controller for Chemical Reactor Steam Valve Regulation.

Baseline gains are calibrated against the reactor's ~14-15 minute natural thermal
time constant (tau ~ 850 s) extracted from historical lab runs, mapped to the
ESP32's direct-acting valve range (0 deg = 0% closed, 180 deg = 100% open).
"""

import threading
import time
from typing import Any, Dict, Optional, Tuple


class PIDController:
    def __init__(
        self,
        kp: float = 2.5,
        ki: float = 0.004,
        kd: float = 8.0,
        setpoint: float = 80.0,
        output_min: float = 0.0,
        output_max: float = 180.0,
        d_filter_alpha: float = 0.25,
        max_single_step_jump: float = 20.0,
        max_safe_temp: float = 135.0,
        max_safe_pressure: float = 150.0,
    ) -> None:
        self._lock = threading.Lock()

        # Tuning parameters
        self.kp = kp
        self.ki = ki
        self.kd = kd
        self.setpoint = setpoint
        self.output_min = output_min
        self.output_max = output_max
        self.d_filter_alpha = d_filter_alpha
        self.max_single_step_jump = max_single_step_jump

        # Safety thresholds (below ESP32 firmware 150 C / 200 psig sensor ceilings)
        self.max_safe_temp = max_safe_temp
        self.max_safe_pressure = max_safe_pressure

        # Always boot in MANUAL mode for physical safety
        self.enabled: bool = False
        self.estop_active: bool = False
        self.safety_trip_reason: Optional[str] = None

        # Internal loop state
        self._integral: float = 0.0
        self._prev_temp: Optional[float] = None
        self._prev_wall_time: Optional[float] = None
        self._prev_device_time: Optional[float] = None
        self._filtered_d: float = 0.0
        self._glitch_skipped_last: bool = False

        # Telemetry & diagnostics exposed via GET /api/pid/status
        self._last_temp: Optional[float] = None
        self._last_pressure: Optional[float] = None
        self._last_error: float = 0.0
        self._last_p: float = 0.0
        self._last_i: float = 0.0
        self._last_d: float = 0.0
        self._last_output: int = 0

    def _reset_loop_memory(self) -> None:
        """Clears integrator/derivative history (call inside lock)."""
        self._integral = 0.0
        self._filtered_d = 0.0
        self._prev_temp = None
        self._prev_wall_time = None
        self._prev_device_time = None
        self._glitch_skipped_last = False

    def _resolve_dt(self, device_time: Optional[float]) -> float:
        """
        Determines elapsed time dt in seconds.
        Prefers device_time delta when valid (0.05s..60s) so real hardware (1s)
        and time-accelerated simulations use consistent physics, while safely
        falling back to monotonic wall-clock time if the ESP32 syncs NTP.
        """
        now_wall = time.monotonic()
        dt_wall = (now_wall - self._prev_wall_time) if self._prev_wall_time is not None else 1.0
        self._prev_wall_time = now_wall

        dt_device = None
        if device_time is not None:
            if self._prev_device_time is not None:
                delta = device_time - self._prev_device_time
                if 0.05 <= delta <= 60.0:
                    dt_device = delta
            self._prev_device_time = device_time

        if dt_device is not None:
            return dt_device
        return max(0.05, min(dt_wall, 10.0))

    def compute(
        self,
        temperature: float,
        pressure: Optional[float] = None,
        device_time: Optional[float] = None,
    ) -> Tuple[Optional[int], bool]:
        """
        Processes one incoming telemetry sample.

        Returns:
            (angle_to_publish, safety_estop_triggered)
            - If in MANUAL or E-Stop: returns (None, False)
            - If safety ceiling breached: latches E-Stop and returns (0, True)
            - If in AUTO and safe: returns (clamped_int_angle, False)
        """
        with self._lock:
            self._last_temp = temperature
            self._last_pressure = pressure

            if self.estop_active or not self.enabled:
                # Keep tracking baseline temp/time while in MANUAL for smooth handoff
                self._prev_temp = temperature
                self._prev_wall_time = time.monotonic()
                if device_time is not None:
                    self._prev_device_time = device_time
                return None, False

            # 1. Single-sample sensor glitch guard (e.g., transient ADC/UART spike)
            # Only skips ONE isolated jump; if the next packet is still high, it is trusted.
            if (
                self._prev_temp is not None
                and abs(temperature - self._prev_temp) > self.max_single_step_jump
                and not self._glitch_skipped_last
            ):
                self._glitch_skipped_last = True
                print(
                    f"[PID Warning] Ignored isolated sensor spike: "
                    f"{self._prev_temp:.2f} -> {temperature:.2f} C"
                )
                return self._last_output, False
            self._glitch_skipped_last = False

            # 2. Hard software safety interlock (over-temperature / over-pressure)
            if temperature >= self.max_safe_temp:
                self.enabled = False
                self.estop_active = True
                self.safety_trip_reason = (
                    f"Over-temperature safety trip: {temperature:.2f} C >= {self.max_safe_temp:.2f} C"
                )
                self._last_output = 0
                self._reset_loop_memory()
                print(f"[PID SAFETY TRIP] {self.safety_trip_reason}")
                return 0, True

            if pressure is not None and pressure >= self.max_safe_pressure:
                self.enabled = False
                self.estop_active = True
                self.safety_trip_reason = (
                    f"Over-pressure safety trip: {pressure:.2f} psig >= {self.max_safe_pressure:.2f} psig"
                )
                self._last_output = 0
                self._reset_loop_memory()
                print(f"[PID SAFETY TRIP] {self.safety_trip_reason}")
                return 0, True

            # 3. Compute dt and PID terms
            dt = self._resolve_dt(device_time)
            error = self.setpoint - temperature

            # Proportional term
            p_term = self.kp * error

            # Derivative on measurement (-dT/dt) with exponential smoothing
            if self._prev_temp is None or dt <= 0:
                d_raw = 0.0
            else:
                d_raw = -(temperature - self._prev_temp) / dt
            self._filtered_d = (
                self.d_filter_alpha * d_raw
                + (1.0 - self.d_filter_alpha) * self._filtered_d
            )
            d_term = self.kd * self._filtered_d

            # Integral term with conditional clamping anti-windup
            candidate_integral = self._integral + error * dt
            candidate_output = p_term + (self.ki * candidate_integral) + d_term

            saturated_high = candidate_output > self.output_max and error > 0
            saturated_low = candidate_output < self.output_min and error < 0
            if not (saturated_high or saturated_low):
                self._integral = candidate_integral

            i_term = self.ki * self._integral
            raw_output = p_term + i_term + d_term
            clamped_output = max(self.output_min, min(self.output_max, raw_output))
            angle_int = int(round(clamped_output))

            # Persist diagnostics
            self._prev_temp = temperature
            self._last_error = error
            self._last_p = p_term
            self._last_i = i_term
            self._last_d = d_term
            self._last_output = angle_int

            return angle_int, False

    def update_config(
        self,
        enabled: Optional[bool] = None,
        setpoint: Optional[float] = None,
        kp: Optional[float] = None,
        ki: Optional[float] = None,
        kd: Optional[float] = None,
        max_safe_temp: Optional[float] = None,
        max_safe_pressure: Optional[float] = None,
        reset_integral: bool = False,
    ) -> Dict[str, Any]:
        """Thread-safe partial configuration update called by FastAPI routes."""
        with self._lock:
            if enabled is True and self.estop_active:
                raise ValueError("Cannot enable AUTO mode while Emergency Stop is active. Release E-Stop first.")

            if setpoint is not None:
                self.setpoint = setpoint
            if kp is not None:
                self.kp = kp
            if ki is not None:
                self.ki = ki
            if kd is not None:
                self.kd = kd
            if max_safe_temp is not None:
                self.max_safe_temp = max_safe_temp
            if max_safe_pressure is not None:
                self.max_safe_pressure = max_safe_pressure

            if reset_integral:
                self._integral = 0.0
                self._filtered_d = 0.0

            if enabled is not None and enabled != self.enabled:
                self.enabled = enabled
                if enabled:
                    # Clean start on MANUAL -> AUTO transition (no stale integral/time)
                    self._integral = 0.0
                    self._filtered_d = 0.0
                    self._prev_wall_time = None
                    self._prev_device_time = None
                    self.safety_trip_reason = None

            return self._snapshot_unlocked()

    def set_manual_override(self) -> None:
        """Called whenever an operator sends a manual servo angle."""
        with self._lock:
            self.enabled = False
            self._integral = 0.0
            self._filtered_d = 0.0

    def trigger_estop(self, reason: str = "Manual Emergency Stop triggered by operator") -> None:
        """Disarms PID and latches E-Stop state."""
        with self._lock:
            self.enabled = False
            self.estop_active = True
            self.safety_trip_reason = reason
            self._last_output = 0
            self._reset_loop_memory()

    def release_estop(self) -> None:
        """Releases E-Stop latch while keeping PID safely in MANUAL mode."""
        with self._lock:
            self.estop_active = False
            self.enabled = False
            self.safety_trip_reason = None
            self._reset_loop_memory()

    def is_estop_active(self) -> bool:
        with self._lock:
            return self.estop_active

    def get_status(self) -> Dict[str, Any]:
        with self._lock:
            return self._snapshot_unlocked()

    def _snapshot_unlocked(self) -> Dict[str, Any]:
        return {
            "mode": "AUTO" if self.enabled else "MANUAL",
            "enabled": self.enabled,
            "estop_active": self.estop_active,
            "safety_trip_reason": self.safety_trip_reason,
            "setpoint": round(self.setpoint, 3),
            "kp": self.kp,
            "ki": self.ki,
            "kd": self.kd,
            "max_safe_temp": self.max_safe_temp,
            "max_safe_pressure": self.max_safe_pressure,
            "last_temperature": round(self._last_temp, 3) if self._last_temp is not None else None,
            "last_pressure": round(self._last_pressure, 3) if self._last_pressure is not None else None,
            "last_error": round(self._last_error, 3),
            "p_term": round(self._last_p, 3),
            "i_term": round(self._last_i, 3),
            "d_term": round(self._last_d, 3),
            "last_output_angle": self._last_output,
        }


# Singleton controller shared between the MQTT thread and FastAPI routes
pid_controller = PIDController()