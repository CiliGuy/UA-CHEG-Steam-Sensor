#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <PubSubClient.h>
#include <math.h>
#include <time.h>

// Board Pinout
namespace BoardPins {
  // --- UART Link to STM32 USART6 (PC6 = STM32 TX, PC7 = STM32 RX) ---
  constexpr uint8_t STM32_UART_RX_PIN = 18;  // Connect to STM32 PC6 (USART6_TX)
  constexpr uint8_t STM32_UART_TX_PIN = 17;  // Connect to STM32 PC7 (USART6_RX)
}

// Calibration based on Matlab (reactor_control.m)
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

// Wifi/Access point credentials
const char* ap_ssid       = "ESP32-Access-Point";
const char* ap_password   = "123456789";

// Placeholder Login info (Potentially for UARK network)
const char* wifi_ssid     = "PLACEHOLDER";
const char* wifi_password = "123456789";

// MQTT Configuration & Topics
WebServer server(80);

char mqtt_host[64] = "";
char mqtt_user[64] = "";
char mqtt_pass[64] = "";
int  mqtt_port     = 1883;
bool brokerInfoReceived = false;

WiFiClient     netClient;
PubSubClient   mqtt(netClient);
HardwareSerial stm32Serial(1);

char clientId[32];

const char* statusTopic   = "esp32/status";
const char* dataTopic     = "esp32/telemetry";
const char* cmdPosTopic   = "esp32/cmd/servo";   // Dashboard valve angle: 0-180
const char* cmdEstopTopic = "esp32/cmd/estop";   // Latching stop: "1" = stop, "0" = release

// Timing & Valve Control State
constexpr float         MAX_ANGLE       = 180.0f;
constexpr unsigned long TELEMETRY_MS    = 1000;   // Publish telemetry at 1 Hz
constexpr unsigned long VALVE_SEND_MS   = 100;    // Keep well below STM32's 500 ms failsafe timeout
constexpr unsigned long CMD_STALE_MS    = 0;      // 0 = hold last target until replaced
constexpr unsigned long MQTT_RETRY_MS   = 5000;
constexpr unsigned long WIFI_RETRY_MS   = 15000;

float targetPct            = 0.0f;
bool  haveTarget           = false;
bool  estop                = false;

unsigned long lastCmdMs       = 0;
unsigned long lastValveSendMs = 0;
unsigned long lastMqttAttempt = 0;
unsigned long lastWifiAttempt = 0;

// Web Setup Portal HTML
const char setupPage[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html>
<head><meta name="viewport" content="width=device-width, initial-scale=1">
<link rel="icon" href="data:,">
<style>
  html { font-family: Helvetica; text-align: center; }
  form { display: inline-block; text-align: left; }
  label { display: block; margin-top: 12px; }
  input { width: 250px; padding: 6px; font-size: 16px; }
  .button { background-color: #4CAF50; border: none; color: white; padding: 12px 30px;
            font-size: 20px; margin-top: 20px; cursor: pointer; width: auto; }
</style></head>
<body>
  <h1>MQTT Broker Setup</h1>
  <form action="/save" method="POST">
    <label>Broker host</label>
    <input type="text" name="host" placeholder="e.g. broker.example.com" required>

    <label>Port</label>
    <input type="number" name="port" value="1883" min="1" max="65535" required>

    <label>Username</label>
    <input type="text" name="user">

    <label>Password</label>
    <input type="password" name="pass">

    <br><input type="submit" class="button" value="Connect">
  </form>
</body></html>
)rawliteral";

// Convert 0-100% valve target to inverted STM32 DAC step (1242 closed -> 783 open)
uint16_t pctToValveStep(float pct) {
  pct = constrain(pct, 0.0f, 100.0f);
  float volts = 2.0f + (pct / 100.0f) * (FB_MAX_VOLTS - 2.0f);
  int step = (int)lroundf(783.0f + (volts - 2.0f) * (459.0f / 8.0f));
  step = (1242 - step) + 783;
  return (uint16_t)constrain(step, DAC_STEP_OPEN, DAC_STEP_CLOSED);
}

// Send 6-byte valve packet: [0xAA, 0x55, 0x02, DAC_hi, DAC_lo, CK]
void sendValveStep(uint16_t step) {
  uint8_t hi = (uint8_t)(step >> 8);
  uint8_t lo = (uint8_t)(step & 0xFF);
  uint8_t packet[6] = { 0xAA, 0x55, 0x02, hi, lo, (uint8_t)(hi + lo) };
  stm32Serial.write(packet, sizeof(packet));
}

// Convert raw STM32 payload to engineering units and publish JSON telemetry
void publishSensorData(const uint8_t* p) {
  uint16_t rawInner      = ((uint16_t)p[0] << 8) | p[1];
  uint16_t rawOuter      = ((uint16_t)p[2] << 8) | p[3];
  uint16_t rawPressure   = ((uint16_t)p[4] << 8) | p[5];
  uint16_t rawCondensate = ((uint16_t)p[6] << 8) | p[7];
  uint16_t rawFeedback   = ((uint16_t)p[8] << 8) | p[9];

  float innerTemp  = (rawInner - ADC_ZERO_STEP) * (CAL_TEMP_MAX_C / (ADC_FULL_STEP - ADC_ZERO_STEP));
  float outerTemp  = (rawOuter - ADC_ZERO_STEP) * (CAL_TEMP_MAX_C / (ADC_FULL_STEP - ADC_ZERO_STEP));
  float pressure   = max(0.0f, (rawPressure - ADC_ZERO_STEP) * (CAL_PRESS_MAX_PSIG / (ADC_FULL_STEP - ADC_ZERO_STEP)));
  float condensate = max(0.0f, ((rawCondensate - COND_EMPTY_STEPS) / COND_STEPS_PER_GAL) * GAL_TO_LITERS);
  float feedback   = rawFeedback * (FB_MAX_VOLTS / FB_MAX_STEPS);

  float feedbackPct = constrain((feedback - 2.0f) * (100.0f / (FB_MAX_VOLTS - 2.0f)), 0.0f, 100.0f);

  if (!mqtt.connected()) return;

  static unsigned long lastPublishMs = 0;
  if (lastPublishMs != 0 && millis() - lastPublishMs < TELEMETRY_MS) return;
  lastPublishMs = millis();

  time_t nowSec = time(nullptr);
  unsigned long timeSec = (nowSec > 1700000000) ? (unsigned long)nowSec : millis() / 1000;

  char target[12];
  if (haveTarget) snprintf(target, sizeof(target), "%.1f", targetPct);
  else            strlcpy(target, "null", sizeof(target));

  char payload[320];
  snprintf(
    payload, sizeof(payload),
    "{\"time\":%lu,\"temperature\":%.2f,\"pressure\":%.2f,\"outer_temp\":%.2f,\"condensate\":%.3f,"
    "\"feedback\":%.2f,\"feedback_pct\":%.1f,\"target_pct\":%s,\"estop\":%s}",
    timeSec, innerTemp, pressure, outerTemp, condensate, feedback, feedbackPct, target,
    estop ? "true" : "false"
  );
  mqtt.publish(dataTopic, payload);
}

// Parse 14-byte STM32 sensor packets: [0xAA, 0x55, 0x0A, 10 data bytes, CK]
void readStm32() {
  static uint8_t state = 0;
  static uint8_t payload[10];
  static uint8_t index = 0;
  static uint8_t sum = 0;

  while (stm32Serial.available()) {
    uint8_t b = (uint8_t)stm32Serial.read();
    switch (state) {
      case 0:
        if (b == 0xAA) state = 1;
        break;
      case 1:
        state = (b == 0x55) ? 2 : 0;
        break;
      case 2:
        index = 0;
        sum = 0;
        state = (b == sizeof(payload)) ? 3 : 0;
        break;
      case 3:
        payload[index++] = b;
        sum += b;
        if (index >= sizeof(payload)) state = 4;
        break;
      case 4:
        if (b == sum) publishSensorData(payload);
        state = 0;
        break;
    }
  }
}

// MQTT & Valve Command Handling
const char* mqttStateText(int state) {
  switch (state) {
    case -4: return "Timed out waiting for the broker";
    case -3: return "Connection lost";
    case -2: return "Could not reach the broker (check host and port)";
    case -1: return "Disconnected";
    case  0: return "Connected";
    case  1: return "Broker doesn't support this MQTT version";
    case  2: return "Broker rejected the client ID";
    case  3: return "Broker unavailable";
    case  4: return "Wrong username or password";
    case  5: return "Not authorized";
    default: return "Unknown error";
  }
}

bool connectToBroker() {
  mqtt.setServer(mqtt_host, mqtt_port);

  const char* user = (strlen(mqtt_user) > 0) ? mqtt_user : nullptr;
  const char* pass = (strlen(mqtt_pass) > 0) ? mqtt_pass : nullptr;

  Serial.print("Connecting to MQTT broker at ");
  Serial.print(mqtt_host);
  Serial.print(":");
  Serial.println(mqtt_port);

  bool ok = mqtt.connect(clientId, user, pass, statusTopic, 1, true, "offline");
  if (ok) {
    Serial.println("MQTT connected!");
    mqtt.publish(statusTopic, "online", true);
    mqtt.subscribe(cmdPosTopic);
    mqtt.subscribe(cmdEstopTopic);
  } else {
    Serial.print("MQTT failed: ");
    Serial.println(mqttStateText(mqtt.state()));
  }
  return ok;
}

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  char msg[16];
  if (length == 0 || length >= sizeof(msg)) return;
  memcpy(msg, payload, length);
  msg[length] = '\0';

  if (strcmp(topic, cmdEstopTopic) == 0) {
    if (strcmp(msg, "1") == 0) {
      estop = true;
      haveTarget = false;
      Serial.println("EMERGENCY STOP engaged");
    } else if (strcmp(msg, "0") == 0) {
      estop = false;
      haveTarget = false;
      Serial.println("Emergency stop released");
    }
  } else if (strcmp(topic, cmdPosTopic) == 0) {
    if (estop) return;

    char* end;
    float value = strtof(msg, &end);
    while (*end == ' ') end++;
    if (end == msg || *end != '\0' || isnan(value) || value < 0.0f || value > MAX_ANGLE) {
      Serial.print("Ignored bad valve target: ");
      Serial.println(msg);
      return;
    }

    targetPct = (value * 100.0f) / MAX_ANGLE;
    Serial.printf("Valve command %s -> %.1f %%\n", msg, targetPct);
    haveTarget = true;
    lastCmdMs = millis();
  }
}

void updateValve() {
  if (millis() - lastValveSendMs < VALVE_SEND_MS) return;
  lastValveSendMs = millis();

  if (estop) {
    sendValveStep(pctToValveStep(0.0f));
    return;
  }

  if (haveTarget && (!mqtt.connected() || (CMD_STALE_MS > 0 && millis() - lastCmdMs >= CMD_STALE_MS))) {
    haveTarget = false;
    Serial.println("Valve target expired, STM32 will close the valve");
  }

  if (haveTarget) {
    sendValveStep(pctToValveStep(targetPct));
  }
}

// Web Server Handlers
void handleStatus() {
  const char* message;
  if (!brokerInfoReceived)     message = "No broker info entered yet";
  else if (mqtt.connected())   message = "Connected to the broker";
  else if (mqtt.state() == -1) message = "Connecting...";
  else                         message = mqttStateText(mqtt.state());

  char page[700];
  snprintf(
    page, sizeof(page),
    "<!DOCTYPE html><html><head><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<meta http-equiv=\"refresh\" content=\"3\"></head>"
    "<body style=\"font-family: Helvetica; text-align: center;\">"
    "<h1>Broker Status</h1><p>Broker: %s:%d</p><h2>%s</h2>"
    "<p><a href=\"/\">Change broker settings</a></p>"
    "</body></html>",
    mqtt_host, mqtt_port, message
  );

  server.send(200, "text/html", page);
}

void handleRoot() {
  server.send(200, "text/html", setupPage);
}

void handleSave() {
  if (!server.hasArg("host") || server.arg("host").length() == 0) {
    server.send(400, "text/html", "<h1>Broker host is required</h1><a href=\"/\">Back</a>");
    return;
  }

  int port = server.arg("port").toInt();
  if (port < 1 || port > 65535) {
    server.send(400, "text/html", "<h1>Invalid port</h1><a href=\"/\">Back</a>");
    return;
  }

  if (server.arg("host").length() >= sizeof(mqtt_host) ||
      server.arg("user").length() >= sizeof(mqtt_user) ||
      server.arg("pass").length() >= sizeof(mqtt_pass)) {
    server.send(400, "text/html", "<h1>A field is too long (max 63 characters)</h1><a href=\"/\">Back</a>");
    return;
  }

  strlcpy(mqtt_host, server.arg("host").c_str(), sizeof(mqtt_host));
  mqtt_port = port;
  strlcpy(mqtt_user, server.arg("user").c_str(), sizeof(mqtt_user));
  strlcpy(mqtt_pass, server.arg("pass").c_str(), sizeof(mqtt_pass));
  brokerInfoReceived = true;

  Serial.println("Broker info received:");
  Serial.print("  Host: "); Serial.println(mqtt_host);
  Serial.print("  Port: "); Serial.println(mqtt_port);
  Serial.print("  User: "); Serial.println(mqtt_user);

  if (mqtt.connected()) {
    mqtt.disconnect();
  }
  lastMqttAttempt = 0;

  server.sendHeader("Location", "/status");
  server.send(303);
}

void handleNotFound() {
  server.send(404, "text/plain", "Not found");
}

// Setup & Loop
void setup() {
  Serial.begin(115200);

  // 115200 baud, 8 data bits + Even parity matches STM32 USART6 (WORDLENGTH_9B + PARITY_EVEN)
  stm32Serial.setRxBufferSize(1024);
  stm32Serial.begin(115200, SERIAL_8E1, BoardPins::STM32_UART_RX_PIN, BoardPins::STM32_UART_TX_PIN);

  WiFi.mode(WIFI_AP_STA);

  Serial.print("Setting AP (Access Point)... ");
  WiFi.softAP(ap_ssid, ap_password);
  Serial.print("AP IP address: ");
  Serial.println(WiFi.softAPIP());

  WiFi.begin(wifi_ssid, wifi_password);
  Serial.println("Connecting to Wi-Fi (retrying in background)...");
  configTime(0, 0, "pool.ntp.org");
  lastWifiAttempt = millis();

  uint64_t mac = ESP.getEfuseMac();
  snprintf(clientId, sizeof(clientId), "reactor-%04X%08X", (uint16_t)(mac >> 32), (uint32_t)mac);
  Serial.print("MQTT client ID: ");
  Serial.println(clientId);

  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(512);

  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/status", HTTP_GET, handleStatus);
  server.onNotFound(handleNotFound);
  server.begin();
}

void loop() {
  server.handleClient();

  readStm32();
  updateValve();

  if (WiFi.status() != WL_CONNECTED && millis() - lastWifiAttempt >= WIFI_RETRY_MS) {
    lastWifiAttempt = millis();
    Serial.println("Wi-Fi not connected, retrying...");
    WiFi.begin(wifi_ssid, wifi_password);
  }

  if (brokerInfoReceived && WiFi.status() == WL_CONNECTED) {
    if (mqtt.connected()) {
      mqtt.loop();
    } else if (millis() - lastMqttAttempt >= MQTT_RETRY_MS || lastMqttAttempt == 0) {
      lastMqttAttempt = millis();
      connectToBroker();
    }
  }
}