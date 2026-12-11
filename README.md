# UA-CHEG-Steam-Sensor — ESP32-S3 Firmware (`SIM` Branch)

Firmware for the Chemical Reactor Control System (CRCS) ESP32-S3 wireless bridge (`src/main.cpp`). It connects the reactor's STM32F446RE controller to an MQTT broker and dashboard over Wi-Fi, replacing the previous team's USB-to-MATLAB control script (`reactor_control.m`).

---

## Project History & Evolution

1. **Early Simulation Phase (`SIM` Branch Origin):**
   This branch originally started as a simulation environment for early demos and dashboard testing without physical reactor hardware. Earlier versions included CSV/LittleFS run replay, JSON demo data, and local hobby-servo PWM (`ledc`) output to mimic valve movement.
2. **Final Iteration (Firmware-Only):**
   In its final state, all CSV/LittleFS simulation replay and local servo-PWM demo code have been removed. The simulated Wokwi models are now redundant but reserved for original testing purposes. `src/main.cpp` is now **hardware-only firmware** written exclusively for live UART communication with the STM32F446RE (`USART6`).

---

## Testing & Current Status

* **Simulation Testing:** Little to no simulation testing was performed on this final firmware-only iteration, as the simulation hooks were stripped out to keep the code clean for hardware deployment.
* **Hardware Testing:** Full bench and physical reactor commissioning have not yet been completed due to parts delays, lack of physical reactor access
* **Code Verification:** UART framing (`115200`, `SERIAL_8E1`), packet checksums, sensor calibration formulas, and inverted DAC valve scaling have been verified directly against `reactor_control.m`.

---

## What the Firmware Does

* **Reads STM32 Sensors:** Parses 14-byte binary sensor packets (`0xAA 0x55 0x0A ...`) over UART, converts raw counts to engineering units (°C, psig, Liters, Volts/%), and publishes JSON telemetry to `esp32/telemetry` at 1 Hz.
* **Drives the Valve & E-Stop:** Subscribes to `esp32/cmd/servo` (`0`–`180`, mapped to `0`–`100%` open) and `esp32/cmd/estop` (`"1"` to latch closed, `"0"` to release), sending 6-byte DAC command packets (`0xAA 0x55 0x02 ...`) every `100 ms` to stay inside the STM32's `500 ms` failsafe timeout.
* **Web Setup Portal:** Starts a local Wi-Fi access point (`ESP32-Access-Point`) serving a setup page at `http://192.168.4.1` so MQTT broker credentials can be entered from a browser without reflashing.
* **Connection Status:** Publishes retained `"online"` / `"offline"` status on `esp32/status` using an auto-generated MAC-based client ID (`reactor-XXXXXXXXXXXX`).

---

## Quick Start

### 1. Wiring (3.3 V Logic, `115200` baud, `SERIAL_8E1`)
| ESP32-S3 (`BoardPins`) | STM32F446RE | Direction |
| :--- | :--- | :--- |
| `GPIO 18` (`STM32_UART_RX_PIN`) | `PC6` (`USART6_TX`) | STM32 → ESP32-S3 |
| `GPIO 17` (`STM32_UART_TX_PIN`) | `PC7` (`USART6_RX`) | ESP32-S3 → STM32 |
| `GND` | `GND` | Common Ground |

### 2. Build, Flash & Configure
1. Open `src/main.cpp` and replace `wifi_ssid` (`"PLACEHOLDER"`) and `wifi_password` with your network credentials. *(If deploying on a university network, register the ESP32-S3's MAC address with campus IT first.)*
2. Build and flash `src/main.cpp` (requires `WiFi`, `WebServer`, and `PubSubClient`).
3. Connect to the **`ESP32-Access-Point`** Wi-Fi network (default password: `123456789`), open **`http://192.168.4.1`**, and enter your MQTT broker host, port, username, and password.
4. Confirm `/status` reports `Connected to the broker` and check `esp32/telemetry` for incoming JSON.

---

## Handoff Notes & Next Steps

* **Bench & Reactor Testing:** Complete physical UART bench testing and E-Stop failsafe verification before running live reactor tests.
* **Pinout Adjustments:** UART pins are centralized in the `BoardPins` namespace at the top of `src/main.cpp` and can be reassigned to other free 3.3 V GPIOs if the wiring or PCB changes.
* **STM32 `USART6` Check:** Confirm the STM32 firmware (`Controller/Firmware/CRCS/Core/Src/main.c`) routes sensor TX and command RX through `huart6` rather than USB only.
* **Broker Persistence:** MQTT settings entered on `192.168.4.1` are currently held in RAM; add ESP32 `Preferences` (NVS) storage to persist them across reboots.
* **Future PID Control:** Only manual valve actuation is implemented; closed-loop PID control can be added once manual response is validated on the reactor.
