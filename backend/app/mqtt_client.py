"""
MQTT Ingestion, PID Control Loop, & Publishing Client.
Connects to the MQTT broker on a background thread, ingests live telemetry,
commits records to SQLite, runs the closed-loop PID controller when in AUTO
mode, and publishes actuator / E-Stop commands to the ESP32.
"""

import json
import uuid
import paho.mqtt.client as mqtt
from app.config import settings
from app.database import SessionLocal
from app.models import TelemetryRecord
from app.control.pid import pid_controller

# Generate unique client ID to prevent collisions on the public HiveMQ broker
CLIENT_ID = f"reactor-backend-{uuid.uuid4().hex[:8]}"

# Fallback guarantees compatibility even if TOPIC_ESTOP isn't in .env/config.py yet
TOPIC_ESTOP = getattr(settings, "TOPIC_ESTOP", "esp32/cmd/estop")

# Initialize Paho-MQTT using Callback API Version 2 (standard for paho-mqtt >= 2.0)
mqtt_client = mqtt.Client(
    callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
    client_id=CLIENT_ID,
)


def on_connect(client, userdata, flags, reason_code, properties):
    if reason_code == 0:
        print(f"[MQTT] Connected successfully to {settings.MQTT_BROKER}:{settings.MQTT_PORT}")
        client.subscribe(settings.TOPIC_TELEMETRY)
        print(f"[MQTT] Subscribed to topic: {settings.TOPIC_TELEMETRY}")
    else:
        print(f"[MQTT] Connection failed with reason code: {reason_code}")


def on_message(client, userdata, message):
    try:
        payload_str = message.payload.decode("utf-8")
        data = json.loads(payload_str)

        # Ignore heartbeat status payloads like {"status": "online"}
        if "temperature" in data and "pressure" in data and "time" in data:
            temp = float(data["temperature"])
            press = float(data["pressure"])
            dev_time = float(data["time"])

            # 1. Persist telemetry to SQLite
            db = SessionLocal()
            try:
                record = TelemetryRecord(
                    temperature=temp,
                    pressure=press,
                    time=dev_time,
                )
                db.add(record)
                db.commit()
                print(
                    f"[MQTT -> DB] Saved -> Temp: {temp:.2f}°C | "
                    f"Pressure: {press:.2f} psig | Time: {dev_time:.1f}s"
                )
            finally:
                db.close()

            # 2. Run closed-loop PID controller (no-op when in MANUAL or E-Stop)
            angle_cmd, safety_tripped = pid_controller.compute(
                temperature=temp,
                pressure=press,
                device_time=dev_time,
            )

            if safety_tripped:
                send_servo_command(0)
                send_estop_command(True)
                print("[MQTT -> ESP32] SAFETY TRIP: Published E-Stop (1) & Valve 0°")
            elif angle_cmd is not None:
                ok = send_servo_command(angle_cmd)
                status_tag = "OK" if ok else "FAILED"
                print(
                    f"[PID -> ESP32] AUTO Cmd: {angle_cmd}° ({angle_cmd / 1.8:.1f}% open) "
                    f"| Setpoint: {pid_controller.setpoint:.1f}°C [{status_tag}]"
                )

    except Exception as e:
        print(f"[MQTT Error] Failed to process incoming message: {e}")


mqtt_client.on_connect = on_connect
mqtt_client.on_message = on_message


def start_mqtt():
    """Connects and starts the background listener thread."""
    mqtt_client.connect(settings.MQTT_BROKER, settings.MQTT_PORT, keepalive=60)
    mqtt_client.loop_start()


def stop_mqtt():
    """Stops the listener thread and cleanly disconnects."""
    mqtt_client.loop_stop()
    mqtt_client.disconnect()
    print("[MQTT] Disconnected from broker.")


def send_servo_command(angle: int) -> bool:
    """Publishes a bounded valve angle (0-180) to esp32/cmd/servo."""
    if not (0 <= angle <= 180):
        return False
    result = mqtt_client.publish(settings.TOPIC_COMMAND, payload=str(int(angle)), qos=1)
    return result.rc == mqtt.MQTT_ERR_SUCCESS


def send_estop_command(active: bool) -> bool:
    """
    Publishes latching E-Stop signal to esp32/cmd/estop.
    Matches esp32_firmware.cpp: "1" = latch closed, "0" = release latch.
    """
    payload = "1" if active else "0"
    result = mqtt_client.publish(TOPIC_ESTOP, payload=payload, qos=1)
    return result.rc == mqtt.MQTT_ERR_SUCCESS