"""
Closed-Loop Virtual Chemical Reactor Simulator (Mock ESP32).

Mirrors esp32_firmware.cpp MQTT topics and simulates a first-order thermal
vessel with dead time calibrated to the real lab data (tau = 850 s).
Subscribes to esp32/cmd/servo and esp32/cmd/estop so you can demo and verify
the backend PID controller end-to-end without the physical reactor.

Usage:
    python scripts/mock_esp32.py              # 30x fast-forward demo (~75s settle)
    python scripts/mock_esp32.py --realtime   # 1x real-time physics
    python scripts/mock_esp32.py --glitch     # Inject a single-packet 184.5 C spike at tick 30
"""

import argparse
import json
import os
import random
import time
import uuid
from collections import deque
import paho.mqtt.client as mqtt

# Match your backend .env defaults (override with env vars if using a local broker)
MQTT_BROKER = os.getenv("MQTT_BROKER", "broker.hivemq.com")
MQTT_PORT = int(os.getenv("MQTT_PORT", "1883"))
TOPIC_TELEMETRY = os.getenv("TOPIC_TELEMETRY", "esp32/telemetry")
TOPIC_COMMAND = os.getenv("TOPIC_COMMAND", "esp32/cmd/servo")
TOPIC_ESTOP = os.getenv("TOPIC_ESTOP", "esp32/cmd/estop")

# Reactor physical parameters (anchored to Tues-930am.csv cooling fit)
T_AMBIENT = 25.0         # deg C
TAU_SEC = 850.0          # Thermal time constant (~14.2 min)
DEAD_TIME_SEC = 30.0     # Heat displacement lag (seconds)
K_PLANT = 135.0 / 180.0  # 180 deg valve -> +135 C above ambient (160 C steady state)
NOISE_STD = 0.15         # Realistic thermocouple jitter (deg C)


class VirtualReactor:
    def __init__(self, time_scale: float = 30.0, inject_glitch: bool = False):
        self.time_scale = time_scale
        self.inject_glitch = inject_glitch
        self.temp = T_AMBIENT
        self.pressure = 21.6
        self.sim_time = 0.0
        self.valve_angle = 0.0
        self.estop = False
        self.tick = 0

        # Circular buffer modeling dead-time transport lag
        delay_steps = max(1, int(round(DEAD_TIME_SEC / max(1.0, time_scale))))
        self.delay_queue = deque([0.0] * delay_steps, maxlen=delay_steps)

    def set_valve(self, angle: float):
        if self.estop:
            print("[MOCK] Ignored valve command because E-STOP is latched!")
            return
        self.valve_angle = max(0.0, min(180.0, angle))
        print(f"[MOCK] Valve updated -> {self.valve_angle:.0f}° ({self.valve_angle / 1.8:.1f}% open)")

    def set_estop(self, active: bool):
        self.estop = active
        if active:
            self.valve_angle = 0.0
            print("[MOCK] *** EMERGENCY STOP LATCHED — Valve forced to 0° ***")
        else:
            print("[MOCK] Emergency Stop released (valve remains at 0°)")

    def step(self) -> dict:
        self.tick += 1
        effective_cmd = 0.0 if self.estop else self.valve_angle
        delayed_valve = self.delay_queue[0]
        self.delay_queue.append(effective_cmd)

        # Integrate thermal ODE in 1-second sub-steps for numerical accuracy
        dt_total = self.time_scale
        sub_steps = max(1, int(round(dt_total)))
        sub_dt = dt_total / sub_steps
        for _ in range(sub_steps):
            dT_dt = (-(self.temp - T_AMBIENT) + K_PLANT * delayed_valve) / TAU_SEC
            self.temp += dT_dt * sub_dt

        self.sim_time += dt_total
        # Simple coupled pressure response (~21.6 psig at 25 C rising smoothly with temp)
        self.pressure = max(0.0, 21.6 + 0.12 * (self.temp - T_AMBIENT) + random.gauss(0, 0.08))

        measured_temp = self.temp + random.gauss(0, NOISE_STD)
        if self.inject_glitch and self.tick == 30:
            print("[MOCK] >>> INJECTING SINGLE-PACKET SENSOR GLITCH (184.50°C) <<<")
            measured_temp = 184.50

        return {
            "time": round(self.sim_time, 1),
            "temperature": round(measured_temp, 2),
            "pressure": round(self.pressure, 2),
            "feedback_pct": round(effective_cmd / 1.8, 1),
            "estop": self.estop,
        }


def main():
    parser = argparse.ArgumentParser(description="Closed-loop Virtual Chemical Reactor")
    parser.add_argument("--realtime", action="store_true", help="Run at 1x speed instead of 30x demo speed")
    parser.add_argument("--glitch", action="store_true", help="Inject a 184.5 C single-packet glitch at tick 30")
    args = parser.parse_args()

    time_scale = 1.0 if args.realtime else 30.0
    reactor = VirtualReactor(time_scale=time_scale, inject_glitch=args.glitch)

    client = mqtt.Client(
        callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
        client_id=f"mock-esp32-{uuid.uuid4().hex[:8]}",
    )

    def on_connect(c, userdata, flags, reason_code, properties):
        if reason_code == 0:
            print(f"[MOCK] Connected to {MQTT_BROKER}:{MQTT_PORT} (time_scale={time_scale}x)")
            c.subscribe(TOPIC_COMMAND)
            c.subscribe(TOPIC_ESTOP)
            print(f"[MOCK] Subscribed to {TOPIC_COMMAND} and {TOPIC_ESTOP}")
        else:
            print(f"[MOCK] Connect failed, rc={reason_code}")

    def on_message(c, userdata, msg):
        text = msg.payload.decode("utf-8").strip()
        if msg.topic == TOPIC_ESTOP:
            if text == "1":
                reactor.set_estop(True)
            elif text == "0":
                reactor.set_estop(False)
        elif msg.topic == TOPIC_COMMAND:
            try:
                reactor.set_valve(float(text))
            except ValueError:
                print(f"[MOCK] Ignored invalid angle payload: {text}")

    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(MQTT_BROKER, MQTT_PORT, keepalive=60)
    client.loop_start()

    print("[MOCK] Streaming closed-loop telemetry at 1 Hz. Press Ctrl+C to stop.")
    try:
        while True:
            payload = reactor.step()
            client.publish(TOPIC_TELEMETRY, json.dumps(payload), qos=0)
            print(
                f"[MOCK -> MQTT] t={payload['time']:6.1f}s | "
                f"T={payload['temperature']:6.2f}°C | "
                f"P={payload['pressure']:5.2f} psig | "
                f"Valve={reactor.valve_angle:5.1f}°"
            )
            time.sleep(1.0)
    except KeyboardInterrupt:
        print("\n[MOCK] Shutting down simulator.")
    finally:
        client.loop_stop()
        client.disconnect()


if __name__ == "__main__":
    main()