#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <math.h>

// Storage & Demo Replay Configuration
// ==========================================
// 1 = Read .csv files from ESP32-S3 LittleFS (upload via `pio run -t uploadfs`)
// 0 = Read embedded CSV data from include/csv_runs.h (best for Wokwi simulation)
#define USE_LITTLEFS 0

#if USE_LITTLEFS
  #include <LittleFS.h>
#else
  #include "csv_runs.h"
#endif

// Default run to replay at startup (0..3)
constexpr int DEFAULT_RUN_INDEX = 0;

// 1 = Advance through CSV using the file's Time (min) column * REPLAY_SPEED_MULTIPLIER
// 0 = Publish strictly one CSV row per TELEMETRY_PUBLISH_INTERVAL_MS
#define REPLAY_USE_CSV_TIMESTAMPS 1

// 60.0f = 1 simulated minute per 1 real second (~80s for an 80-min reactor run)
// 1.0f  = true real-time playback
constexpr float REPLAY_SPEED_MULTIPLIER = 60.0f;

// Publish cadence to HiveMQ (keep >= 250 ms for public broker stability)
constexpr unsigned long TELEMETRY_PUBLISH_INTERVAL_MS = 1000;

// STM32 requires a command packet at least every 500 ms or it triggers failsafe close (2.0V)
constexpr unsigned long STM32_TX_INTERVAL_MS = 50;

// End-of-run behavior (set both false to stop after one complete individual run)
constexpr bool LOOP_CURRENT_RUN   = false;
constexpr bool AUTO_ADVANCE_RUNS  = false;

// Simulation engineering ranges mapped to 12-bit ADC (0-4095)
constexpr float TEMP_MIN_C     = 0.0f;
constexpr float TEMP_MAX_C     = 200.0f;
constexpr float PRESS_MIN_PSIG = 0.0f;
constexpr float PRESS_MAX_PSIG = 350.0f;

// Board Mode & Pinout 
// 0 = Wokwi / CSV Simulation Mode (emulates telemetry from CSV rows)
// 1 = Physical ESP32-S3 Hardware Mode (communicates with STM32F446RE over UART6)
#define HARDWARE_MODE 0

namespace BoardPins {
  // --- UART Link to STM32 USART6 (PC6 = STM32 TX, PC7 = STM32 RX) ---
  constexpr uint8_t STM32_UART_RX_PIN = 18;  // Connect to STM32 PC6 (USART6_TX)
  constexpr uint8_t STM32_UART_TX_PIN = 17;  // Connect to STM32 PC7 (USART6_RX)

  // --- Optional Local Servo Output (Simulation / Bench Test) ---
  constexpr uint8_t SERVO_PIN         = 15;
  constexpr int     SERVO_CHANNEL     = 0;
}


// MATLAB Calibration & Actuator Constants 
constexpr float ADC_ZERO_STEP        = 496.0f;   // Step at 0 C / 0 psig
constexpr float ADC_FULL_STEP        = 2482.0f;  // Step at 150 C / 200 psig
constexpr float CAL_TEMP_MAX_C       = 150.0f;
constexpr float CAL_PRESS_MAX_PSIG   = 200.0f;

constexpr float COND_EMPTY_STEPS     = 950.0f;   // Load cell step at 0 gal
constexpr float COND_STEPS_PER_GAL   = 1100.0f;  // (2050 - 950)
constexpr float GAL_TO_LITERS        = 3.78541f;

constexpr float FB_MAX_VOLTS         = 8.8f;     // Max open actuator feedback voltage
constexpr float FB_MAX_STEPS         = 3317.0f;  // Raw step at 8.8V

// STM32 DAC valve limits (inverted: 1242 = 2.0V closed, 783 = 10.0V full open)
constexpr int   DAC_STEP_CLOSED      = 1242;
constexpr int   DAC_STEP_OPEN        = 783;

// Wi-Fi & HiveMQ Broker Configuration
const char* WIFI_SSID       = "Wokwi-GUEST";
const char* WIFI_PASS       = "";
const char* MQTT_SERVER     = "broker.hivemq.com";
const int   MQTT_PORT       = 1883;

const char* TOPIC_TELEMETRY = "esp32/telemetry";
const char* TOPIC_COMMAND   = "esp32/cmd/servo";     // Manual valve % (0-100), AUTO, or ESTOP
const char* TOPIC_RUN_CMD   = "esp32/cmd/run";       // Sim: 0-3, NEXT, RESTART, PAUSE, RESUME
const char* TOPIC_SETPOINT  = "esp32/cmd/setpoint";  // Target inner reactor temp (C)

WiFiClient     espClient;
PubSubClient   mqttClient(espClient);
HardwareSerial stm32Serial(1);

// Controller State (Manual + Cascaded PID from reactor_control.m)
int   currentServoAngle = 0;      // 0-180 deg (or 0-100% mapped valve opening)
float manualValvePct    = 0.0f;   // 0.0 - 100.0%
bool  manualOverride    = true;   // Start in safe manual mode (0% = 2.0V closed)
bool  emergencyStop     = false;

// Cascaded PID parameters (Outer loop: Temp -> Target Pos; Inner loop: Pos -> Voltage)
float tempSetpointC     = 25.0f;
float Kp1 = 1.0f, Ki1 = 0.1f, Kd1 = 0.01f;  // Inner position loop
float Kp2 = 1.0f, Ki2 = 0.1f, Kd2 = 0.01f;  // Outer temperature loop
float errorSumTemp = 0.0f, lastErrorTemp = 0.0f;
float errorSumPos  = 0.0f, lastErrorPos  = 0.0f;

// Latest live hardware measurements from STM32
struct Stm32Telemetry {
  uint16_t rawInnerTemp = 496;
  uint16_t rawOuterTemp = 496;
  uint16_t rawPressure  = 496;
  uint16_t rawCond      = 950;
  uint16_t rawFeedback  = 0;

  float innerTempC   = 0.0f;
  float outerTempC   = 0.0f;
  float pressurePsig = 0.0f;
  float condensateL  = 0.0f;
  float feedbackV    = 2.0f;
  float feedbackPct  = 0.0f;
  unsigned long lastRxMillis = 0;
} hwData;

// CSV (Simulation Mode)
struct RunInfo {
  const char* name;
  const char* path;
};

constexpr int NUM_RUNS = 4;
const RunInfo RUNS[NUM_RUNS] = {
  { "Tues-2pm.csv",     "/Tues-2pm.csv"     },
  { "Tues-930am.csv",   "/Tues-930am.csv"   },
  { "Tues-10_28.csv",   "/Tues-10_28.csv"   },
  { "11.4Gr1Tues.csv",  "/11.4Gr1Tues.csv"  }
};

struct CsvRow {
  float time_min;
  float treal;
  float press;
  float tref;
  float power;
  float tc2;
  int   stage;
};

struct CsvLineReader {
#if USE_LITTLEFS
  File file;
  bool open(int runIndex) {
    close();
    file = LittleFS.open(RUNS[runIndex].path, "r");
    return (bool)file;
  }
  void close() {
    if (file) file.close();
  }
  bool readLine(String& out) {
    if (!file || !file.available()) return false;
    out = file.readStringUntil('\n');
    out.trim();
    return true;
  }
#else
  const char* cursor = nullptr;
  bool open(int runIndex) {
    if (runIndex < 0 || runIndex >= NUM_RUNS) return false;
    cursor = EMBEDDED_CSV_DATA[runIndex];
    return cursor != nullptr;
  }
  void close() { cursor = nullptr; }
  bool readLine(String& out) {
    if (!cursor || *cursor == '\0') return false;
    out = "";
    while (*cursor != '\0' && *cursor != '\n') {
      if (*cursor != '\r') out += *cursor;
      cursor++;
    }
    if (*cursor == '\n') cursor++;
    out.trim();
    return true;
  }
#endif
};

CsvLineReader csvReader;

int           activeRunIndex  = DEFAULT_RUN_INDEX;
String        activeRunId     = "UNKNOWN";
CsvRow        currentRow      = {};
CsvRow        nextRow         = {};
bool          hasCurrentRow   = false;
bool          hasNextRow      = false;
bool          runStarted      = false;
bool          runPaused       = false;
bool          runFinished     = false;
float         runFirstCsvMin  = 0.0f;
unsigned long runStartMillis  = 0;
unsigned long pausedAtMillis  = 0;

// ==========================================
// Helper & Calibration Functions
// ==========================================
int mapFloatToAdc12(float value, float minVal, float maxVal) {
  float clamped = constrain(value, minVal, maxVal);
  float normalized = (clamped - minVal) / (maxVal - minVal);
  return (int)roundf(normalized * 4095.0f);
}

void moveServo(int angle) {
  currentServoAngle = constrain(angle, 0, 180);
  int duty = map(currentServoAngle, 0, 180, 1638, 7864);
  ledcWrite(BoardPins::SERVO_CHANNEL, duty);
}

// Convert voltage (2.0V - 10.0V) to inverted STM32 DAC code (1242 - 783)
uint16_t voltageToStm32DacStep(float volts) {
  float v = constrain(volts, 2.0f, 10.0f);
  int rawStep = (int)roundf(783.0f + (v - 2.0f) * (459.0f / 8.0f));
  int inverted = (1242 - rawStep) + 783;
  return (uint16_t)constrain(inverted, DAC_STEP_OPEN, DAC_STEP_CLOSED);
}

// Send 6-byte valve packet: [0xAA, 0x55, 0x02, DAC_hi, DAC_lo, CK]
void sendValveCommandToStm32(float targetVolts) {
  uint16_t targetStep = voltageToStm32DacStep(targetVolts);
  uint8_t hi = (uint8_t)(targetStep >> 8);
  uint8_t lo = (uint8_t)(targetStep & 0xFF);
  uint8_t ck = (uint8_t)((hi + lo) & 0xFF);

  uint8_t packet[6] = { 0xAA, 0x55, 0x02, hi, lo, ck };
  stm32Serial.write(packet, sizeof(packet));
}

// Parse 14-byte STM32 sensor packets: [0xAA, 0x55, 0x0A, 10 payload bytes, CK]
void pollStm32Uart() {
  enum RxState { WAIT_H1, WAIT_H2, WAIT_LEN, READ_PAYLOAD, READ_CK };
  static RxState state = WAIT_H1;
  static uint8_t payload[10];
  static uint8_t idx = 0;

  while (stm32Serial.available() > 0) {
    uint8_t b = (uint8_t)stm32Serial.read();

    switch (state) {
      case WAIT_H1:
        if (b == 0xAA) state = WAIT_H2;
        break;
      case WAIT_H2:
        state = (b == 0x55) ? WAIT_LEN : WAIT_H1;
        break;
      case WAIT_LEN:
        if (b == 0x0A) {
          idx = 0;
          state = READ_PAYLOAD;
        } else {
          state = WAIT_H1;
        }
        break;
      case READ_PAYLOAD:
        payload[idx++] = b;
        if (idx >= 10) state = READ_CK;
        break;
      case READ_CK: {
        uint8_t calcCk = 0;
        for (int i = 0; i < 10; i++) calcCk += payload[i];

        if (calcCk == b) {
          hwData.rawInnerTemp = ((uint16_t)payload[0] << 8) | payload[1];
          hwData.rawOuterTemp = ((uint16_t)payload[2] << 8) | payload[3];
          hwData.rawPressure  = ((uint16_t)payload[4] << 8) | payload[5];
          hwData.rawCond      = ((uint16_t)payload[6] << 8) | payload[7];
          hwData.rawFeedback  = ((uint16_t)payload[8] << 8) | payload[9];

          hwData.innerTempC   = (hwData.rawInnerTemp - ADC_ZERO_STEP) * (CAL_TEMP_MAX_C / (ADC_FULL_STEP - ADC_ZERO_STEP));
          hwData.outerTempC   = (hwData.rawOuterTemp - ADC_ZERO_STEP) * (CAL_TEMP_MAX_C / (ADC_FULL_STEP - ADC_ZERO_STEP));
          hwData.pressurePsig = max(0.0f, (hwData.rawPressure - ADC_ZERO_STEP) * (CAL_PRESS_MAX_PSIG / (ADC_FULL_STEP - ADC_ZERO_STEP)));

          float volGal        = (hwData.rawCond - COND_EMPTY_STEPS) / COND_STEPS_PER_GAL;
          hwData.condensateL  = max(0.0f, volGal * GAL_TO_LITERS);

          hwData.feedbackV    = hwData.rawFeedback * (FB_MAX_VOLTS / FB_MAX_STEPS);
          hwData.feedbackPct  = constrain((hwData.feedbackV - 2.0f) * (100.0f / (FB_MAX_VOLTS - 2.0f)), 0.0f, 100.0f);
          hwData.lastRxMillis = millis();
        }
        state = WAIT_H1;
        break;
      }
    }
  }
}

// Compute actuator command voltage using E-Stop, Manual, or Cascaded PID
float computeControlVoltage(float innerTempC, float feedbackSteps, float dtSec) {
  if (emergencyStop) {
    errorSumTemp = 0.0f;
    errorSumPos  = 0.0f;
    return 2.0f;  // Closed failsafe
  }

  if (manualOverride) {
    // Map 0-100% slider to 2.0V - 8.8V (matching reactor_control.m manual mode)
    return 2.0f + (constrain(manualValvePct, 0.0f, 100.0f) / 100.0f) * (FB_MAX_VOLTS - 2.0f);
  }

  // Outer PID loop: Inner Reactor Temp -> Target Actuator Position (steps 819..3064)
  float errTemp = tempSetpointC - innerTempC;
  errorSumTemp += errTemp * dtSec;
  float dTemp = (errTemp - lastErrorTemp) / dtSec;
  lastErrorTemp = errTemp;
  float targetPos = constrain((Kp2 * errTemp) + (Ki2 * errorSumTemp) + (Kd2 * dTemp), 819.0f, 3064.0f);

  // Inner PID loop: Target Position -> Voltage Adjustment
  float errPos = targetPos - feedbackSteps;
  errorSumPos += errPos * dtSec;
  float dPos = (errPos - lastErrorPos) / dtSec;
  lastErrorPos = errPos;
  float voltAdj = (Kp1 * errPos) + (Ki1 * errorSumPos) + (Kd1 * dPos);

  float volts = 2.0f + voltAdj;
  if (isnan(volts) || isinf(volts)) return 2.0f;
  return constrain(volts, 2.0f, 10.0f);
}

void printHeader(int runIndex, const char* fileName, const char* runId) {
  const char* displayId = (runId && strlen(runId) > 0) ? runId : "(none)";
  Serial.printf("[RUN %d] File: %s | ID: %s\r\n", runIndex, fileName, displayId);
  Serial.println("===========================================================");
  Serial.println("Time  \t\t| Sgt \t| Srv \t|  T_real    T_ref    TC2    \t| PRES \t\t| FLOW \t| POW ");
  Serial.println("===========================================================");
}

void printTelemetryRow(unsigned long timeSec, float csvMin, int stage, int servoDeg,
                       float tReal, float tRef, float tc2,
                       float pressPsig, float flowLpm, float powerW) {
  unsigned long mins = timeSec / 60;
  unsigned long secs = timeSec % 60;

  Serial.printf("%02lu:%02lu (%5.2fm)\t| %3d\t| %3d°\t| %6.2fC %6.2fC %6.2fC\t| %6.1f psig\t| %5.2f | %6.2f W\r\n",
                mins, secs, csvMin, stage, servoDeg, tReal, tRef, tc2, pressPsig, flowLpm, powerW);
}

bool readNextDataRow(CsvRow& row) {
  String line;
  while (csvReader.readLine(line)) {
    if (line.length() == 0) continue;
    int parsed = sscanf(
      line.c_str(), "%f,%f,%f,%f,%f,%f,%d",
      &row.time_min, &row.treal, &row.press,
      &row.tref, &row.power, &row.tc2, &row.stage
    );
    if (parsed == 7) {
      return true;
    }
  }
  return false;
}

void publishRunEvent(const char* eventName) {
  if (!mqttClient.connected()) return;
  char msg[192];
  snprintf(
    msg, sizeof(msg),
    "{\"event\":\"%s\",\"run_index\":%d,\"run_id\":\"%s\",\"file\":\"%s\"}",
    eventName, activeRunIndex, activeRunId.c_str(), RUNS[activeRunIndex].name
  );
  mqttClient.publish(TOPIC_TELEMETRY, msg);
  Serial.printf("\r\n[EVENT] %s | Run %d (%s)\r\n", eventName, activeRunIndex, RUNS[activeRunIndex].name);
}

bool startRun(int runIndex) {
  if (runIndex < 0 || runIndex >= NUM_RUNS) {
    Serial.println("Invalid run index.");
    return false;
  }

  activeRunIndex = runIndex;
  runFinished    = false;
  runPaused      = false;
  runStarted     = false;
  hasCurrentRow  = false;
  hasNextRow     = false;

  if (!csvReader.open(activeRunIndex)) {
    Serial.print("ERROR: Could not open ");
    Serial.println(RUNS[activeRunIndex].path);
    runFinished = true;
    return false;
  }

  String line;
  if (csvReader.readLine(line)) activeRunId = line;
  csvReader.readLine(line);
  csvReader.readLine(line);

  hasCurrentRow = readNextDataRow(currentRow);
  hasNextRow    = hasCurrentRow ? readNextDataRow(nextRow) : false;

  if (!hasCurrentRow) {
    Serial.println("ERROR: No valid CSV rows found.");
    runFinished = true;
    return false;
  }

  runFirstCsvMin = currentRow.time_min;
  runStartMillis = millis();
  runStarted     = true;

  publishRunEvent("run_started");
  printHeader(activeRunIndex, RUNS[activeRunIndex].name, activeRunId.c_str());
  return true;
}

void handleRunCommand(String cmd) {
  cmd.trim();
  cmd.toUpperCase();
  if (cmd.length() == 0) return;

  if (cmd == "ESTOP") {
    emergencyStop = true;
    manualOverride = true;
    manualValvePct = 0.0f;
    Serial.println("!!! EMERGENCY STOP TRIGGERED !!!");
    return;
  } else if (cmd == "CLEAR_ESTOP") {
    emergencyStop = false;
    Serial.println("Emergency stop cleared.");
    return;
  }

#if !HARDWARE_MODE
  if (cmd == "PAUSE") {
    if (!runPaused) {
      runPaused = true;
      pausedAtMillis = millis();
      publishRunEvent("run_paused");
    }
  } else if (cmd == "RESUME") {
    if (runPaused) {
      runStartMillis += (millis() - pausedAtMillis);
      runPaused = false;
      publishRunEvent("run_resumed");
    }
  } else if (cmd == "RESTART") {
    startRun(activeRunIndex);
  } else if (cmd == "NEXT") {
    startRun((activeRunIndex + 1) % NUM_RUNS);
  } else if (cmd.length() == 1 && isDigit(cmd[0])) {
    int idx = cmd.toInt();
    if (idx >= 0 && idx < NUM_RUNS) {
      startRun(idx);
    }
  }
#endif
}

// ==========================================
// Wi-Fi & MQTT
// ==========================================
void setupWiFi() {
  Serial.print("Connecting to Wi-Fi...");
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\r\nConnected to Wi-Fi! IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\r\nWi-Fi connection failed, continuing anyway...");
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String message;
  message.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    message += (char)payload[i];
  }
  message.trim();

  Serial.print("MQTT [");
  Serial.print(topic);
  Serial.print("]: ");
  Serial.println(message);

  if (strcmp(topic, TOPIC_RUN_CMD) == 0) {
    handleRunCommand(message);
    return;
  }

  if (strcmp(topic, TOPIC_SETPOINT) == 0) {
    tempSetpointC = message.toFloat();
    errorSumTemp = 0.0f;
    errorSumPos  = 0.0f;
    Serial.printf("Updated Target Temp Setpoint: %.2f C\r\n", tempSetpointC);
    return;
  }

  if (strcmp(topic, TOPIC_COMMAND) == 0) {
    if (message.equalsIgnoreCase("ESTOP")) {
      handleRunCommand("ESTOP");
      return;
    }
    if (message.equalsIgnoreCase("AUTO")) {
      if (!emergencyStop) {
        manualOverride = false;
        errorSumTemp = 0.0f;
        errorSumPos  = 0.0f;
        Serial.println("Valve switched to automatic PID control.");
      }
      return;
    }
    int requestedAngle = message.toInt();
    if (requestedAngle >= 0 && requestedAngle <= 180) {
      manualOverride = true;
      manualValvePct = constrain((requestedAngle / 180.0f) * 100.0f, 0.0f, 100.0f);
      moveServo(requestedAngle);
    }
  }
}

void reconnectMQTT() {
  static unsigned long lastAttempt = 0;
  if (!mqttClient.connected() && millis() - lastAttempt > 3000) {
    lastAttempt = millis();
    Serial.print("Connecting to HiveMQ Broker... ");

    String clientId = "ESP32S3-Reactor-";
    clientId += String(random(0xffff), HEX);

    if (mqttClient.connect(clientId.c_str())) {
      Serial.println("CONNECTED!");
      mqttClient.subscribe(TOPIC_COMMAND);
      mqttClient.subscribe(TOPIC_RUN_CMD);
      mqttClient.subscribe(TOPIC_SETPOINT);
      mqttClient.publish(TOPIC_TELEMETRY, "{\"status\":\"online\"}");

      if (!runStarted) {
#if HARDWARE_MODE
        runStarted = true;
        runStartMillis = millis();
        activeRunId = "STM32_LIVE";
        printHeader(0, "UART6_LIVE", activeRunId.c_str());
#else
        startRun(activeRunIndex);
#endif
      }
    } else {
      Serial.print("Failed, rc=");
      Serial.println(mqttClient.state());
    }
  }
}

// ==========================================
// Main & Loop
// ==========================================
void setup() {
  Serial.begin(115200);
  Serial.setTimeout(5);

  // STM32 USART6 uses 115200 baud, 8 data bits + Even parity (STM32 WORDLENGTH_9B + PARITY_EVEN)
  stm32Serial.begin(115200, SERIAL_8E1, BoardPins::STM32_UART_RX_PIN, BoardPins::STM32_UART_TX_PIN);

  ledcSetup(BoardPins::SERVO_CHANNEL, 50, 16);
  ledcAttachPin(BoardPins::SERVO_PIN, BoardPins::SERVO_CHANNEL);
  moveServo(0);

#if USE_LITTLEFS && !HARDWARE_MODE
  if (!LittleFS.begin(true)) {
    Serial.println("FATAL: LittleFS mount failed!");
  } else {
    Serial.println("LittleFS mounted.");
  }
#endif

  setupWiFi();
  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setBufferSize(512);
  mqttClient.setCallback(mqttCallback);

#if HARDWARE_MODE
  runStarted = true;
  runStartMillis = millis();
  activeRunId = "STM32_LIVE";
  printHeader(0, "UART6_LIVE", activeRunId.c_str());
#else
  Serial.println("CSV demo replay ready. Commands via Serial or esp32/cmd/run: 0-3, NEXT, RESTART, PAUSE, RESUME, ESTOP");
#endif
}

void loop() {
  if (!mqttClient.connected()) {
    reconnectMQTT();
  }
  mqttClient.loop();

  if (Serial.available() > 0) {
    String serialCmd = Serial.readStringUntil('\n');
    handleRunCommand(serialCmd);
  }

#if HARDWARE_MODE
  // 1. Always read incoming sensor frames from STM32
  pollStm32Uart();

  // 2. Send valve command every 50 ms so STM32 does not trigger its 500 ms failsafe
  static unsigned long lastStm32Tx = 0;
  unsigned long now = millis();
  if (now - lastStm32Tx >= STM32_TX_INTERVAL_MS) {
    float dtSec = (now - lastStm32Tx) / 1000.0f;
    lastStm32Tx = now;

    float cmdVolts = computeControlVoltage(hwData.innerTempC, (float)hwData.rawFeedback, dtSec);
    sendValveCommandToStm32(cmdVolts);

    int equivDeg = (int)roundf(((cmdVolts - 2.0f) / 8.0f) * 180.0f);
    moveServo(equivDeg);
  }

  // 3. Publish telemetry to MQTT & Serial Monitor at TELEMETRY_PUBLISH_INTERVAL_MS
  static unsigned long lastPub = 0;
  if (now - lastPub >= TELEMETRY_PUBLISH_INTERVAL_MS) {
    lastPub = now;
    unsigned long elapsedSec = (now - runStartMillis) / 1000UL;
    float elapsedMin = (now - runStartMillis) / 60000.0f;

    char payload[384];
    snprintf(
      payload, sizeof(payload),
      "{\"run_id\":\"%s\",\"file\":\"%s\",\"time_sec\":%lu,\"csv_time_min\":%.3f,"
      "\"j1_temp\":%u,\"j2_temp\":%u,\"j3_temp\":%u,\"j4_temp\":%u,\"j5_press\":%u,"
      "\"j6_flow_lpm\":%.2f,\"treal_c\":%.3f,\"tref_c\":%.3f,\"tc2_c\":%.3f,"
      "\"press_psig\":%.3f,\"power_w\":%.3f,\"stage\":%d,\"servo_deg\":%d}",
      activeRunId.c_str(), "STM32_UART6", elapsedSec, elapsedMin,
      hwData.rawInnerTemp, hwData.rawOuterTemp, hwData.rawOuterTemp, hwData.rawOuterTemp, hwData.rawPressure,
      hwData.condensateL, hwData.innerTempC, hwData.outerTempC, hwData.outerTempC,
      hwData.pressurePsig, 0.0f, manualOverride ? 0 : 1, currentServoAngle
    );

    if (mqttClient.connected()) {
      mqttClient.publish(TOPIC_TELEMETRY, payload);
    }

    printTelemetryRow(
      elapsedSec, elapsedMin, manualOverride ? 0 : 1, currentServoAngle,
      hwData.innerTempC, hwData.outerTempC, hwData.outerTempC,
      hwData.pressurePsig, hwData.condensateL, 0.0f
    );
  }

#else
  if (!runStarted || runPaused || runFinished || !hasCurrentRow) {
    delay(20);
    return;
  }

  static unsigned long lastPub = 0;
  unsigned long now = millis();

  if (now - lastPub >= TELEMETRY_PUBLISH_INTERVAL_MS) {
    lastPub = now;

#if REPLAY_USE_CSV_TIMESTAMPS
    float realElapsedMin = (now - runStartMillis) / 60000.0f;
    float simTargetMin   = runFirstCsvMin + (realElapsedMin * REPLAY_SPEED_MULTIPLIER);

    while (hasNextRow && nextRow.time_min <= simTargetMin) {
      currentRow = nextRow;
      hasNextRow = readNextDataRow(nextRow);
    }
    unsigned long simTimeSec = (unsigned long)roundf(simTargetMin * 60.0f);
#else
    unsigned long simTimeSec = (unsigned long)roundf(currentRow.time_min * 60.0f);
#endif

    int   j1_raw      = mapFloatToAdc12(currentRow.treal, TEMP_MIN_C, TEMP_MAX_C);
    int   j2_raw      = mapFloatToAdc12(currentRow.tc2,   TEMP_MIN_C, TEMP_MAX_C);
    int   j3_raw      = mapFloatToAdc12(currentRow.tref,  TEMP_MIN_C, TEMP_MAX_C);
    int   j4_raw      = j2_raw;
    int   j5_raw      = mapFloatToAdc12(currentRow.press, PRESS_MIN_PSIG, PRESS_MAX_PSIG);
    float flowRateLPM = max(0.0f, currentRow.power);

    if (!manualOverride) {
      moveServo(map(j1_raw, 0, 4095, 0, 180));
    }

    char payload[384];
    snprintf(
      payload, sizeof(payload),
      "{\"run_id\":\"%s\",\"file\":\"%s\",\"time_sec\":%lu,\"csv_time_min\":%.3f,"
      "\"j1_temp\":%d,\"j2_temp\":%d,\"j3_temp\":%d,\"j4_temp\":%d,\"j5_press\":%d,"
      "\"j6_flow_lpm\":%.2f,\"treal_c\":%.3f,\"tref_c\":%.3f,\"tc2_c\":%.3f,"
      "\"press_psig\":%.3f,\"power_w\":%.3f,\"stage\":%d,\"servo_deg\":%d}",
      activeRunId.c_str(), RUNS[activeRunIndex].name, simTimeSec, currentRow.time_min,
      j1_raw, j2_raw, j3_raw, j4_raw, j5_raw, flowRateLPM,
      currentRow.treal, currentRow.tref, currentRow.tc2,
      currentRow.press, currentRow.power, currentRow.stage, currentServoAngle
    );

    if (mqttClient.connected()) {
      mqttClient.publish(TOPIC_TELEMETRY, payload);
    }

    printTelemetryRow(
      simTimeSec, currentRow.time_min, currentRow.stage, currentServoAngle,
      currentRow.treal, currentRow.tref, currentRow.tc2,
      currentRow.press, flowRateLPM, currentRow.power
    );

#if !REPLAY_USE_CSV_TIMESTAMPS
    if (hasNextRow) {
      currentRow = nextRow;
      hasNextRow = readNextDataRow(nextRow);
    } else {
      hasCurrentRow = false;
    }
    bool reachedEnd = !hasCurrentRow;
#else
    bool reachedEnd = !hasNextRow;
#endif

    if (reachedEnd) {
      csvReader.close();
      publishRunEvent("run_completed");
      if (LOOP_CURRENT_RUN) {
        startRun(activeRunIndex);
      } else if (AUTO_ADVANCE_RUNS) {
        startRun((activeRunIndex + 1) % NUM_RUNS);
      } else {
        runFinished = true;
      }
    }
  }
#endif

  delay(10);
}