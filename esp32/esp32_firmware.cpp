// Load Wi-Fi library
#include <WiFi.h>
#include <WebServer.h>
#include <PubSubClient.h>

// Uncomment to test on an ESP32-S3 dev kit with no STM32 attached (see sim_stm32.h).
// Leave commented out for the real board.
// #define SIM_STM32
#ifdef SIM_STM32
#include "sim_stm32.h"
#endif

// info for access point (replace with actual credentials)
const char* ap_ssid     = "ESP32-Access-Point";
const char* ap_password = "123456789";

// info for wifi connection (uark?) (replace with actual credentials)
const char* wifi_ssid     = "PLACEHOLDER";
const char* wifi_password = "123456789";


// Set web server port number to 80
WebServer server(80);

// variables for mqtt broker info
char mqtt_host[64] = "";
char mqtt_user[64] = "";
char mqtt_pass[64] = "";
int mqtt_port = 1883; // should be the standard mqtt port, change later if not
bool brokerInfoReceived = false;

// mqtt client
WiFiClient netClient;
PubSubClient mqtt(netClient);

char clientId[32];      // board mac address id
// Topics are fixed (one reactor) and must match backend/.env in UA-CHEG-Steam-Sensor-frontend
const char* statusTopic = "esp32/status";   // retained online/offline, backend doesn't read it yet

unsigned long lastMqttAttempt = 0;           // last attempted connection in milliseconds
const unsigned long MQTT_RETRY_MS = 5000;    // how long to wait between connection attempts

unsigned long lastWifiAttempt = 0;           // last time we (re)started the Wi-Fi connection
const unsigned long WIFI_RETRY_MS = 15000;   // how long to wait before retrying Wi-Fi

// UART link to/from the STM32
HardwareSerial stmSerial(1);
#ifndef SIM_STM32               // the simulation header sets different pins
const int STM_RX_PIN = 44;      // RXD0 on the ESP32, receives sensor data (STM32 PC6)
const int STM_TX_PIN = 43;      // TXD0 on the ESP32, sends valve commands (STM32 PC7), change if wired elsewhere
#endif

const char* dataTopic = "esp32/telemetry";       // backend subscribes here (needs time, temperature, pressure)
const char* cmdPosTopic = "esp32/cmd/servo";     // backend publishes the valve angle here, integer 0-180
const char* cmdEstopTopic = "esp32/cmd/estop";   // optional latching stop ("1" = stop, "0" = release), backend doesn't use it yet

const float MAX_ANGLE = 180.0f;                  // dashboard command range, mapped to 0-100 % valve position
const unsigned long TELEMETRY_MS = 1000;         // publish rate to the backend (it stores every message)

// valve control (replaces the MATLAB control loop)
float targetPct = 0;                         // last valve position target from the dashboard, 0-100 %
bool haveTarget = false;                     // true while there is a fresh target to hold
bool estop = false;                          // emergency stop, latched until released from the dashboard
unsigned long lastCmdMs = 0;                 // when the last valid target arrived
unsigned long lastValveSendMs = 0;           // when we last sent a valve packet to the STM32
const unsigned long VALVE_SEND_MS = 100;     // resend interval, must stay well under the STM32's 500 ms timeout
const unsigned long CMD_STALE_MS = 0;        // 0 = hold the last target until replaced. The backend only sends one message per click,
                                             // so an expiry here would close the valve seconds after every command.
                                             // Once the backend repeats commands, set this to e.g. 5000 so a dead backend fails safe.

// setup form page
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

// turns PubSubClient's state number into text for status page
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

// tries to connect to broker, returns true if it succeeds
bool connectToBroker() {
  mqtt.setServer(mqtt_host, mqtt_port);

  // Brokers without a login expect no username at all, not an empty one
  const char* user = (strlen(mqtt_user) > 0) ? mqtt_user : nullptr;
  const char* pass = (strlen(mqtt_pass) > 0) ? mqtt_pass : nullptr;

  Serial.print("Connecting to MQTT broker at ");
  Serial.print(mqtt_host);
  Serial.print(":");
  Serial.println(mqtt_port);

  // if board drops off, broker publishes "offline" on statusTopic
  bool ok = mqtt.connect(clientId, user, pass, statusTopic, 1, true, "offline");

  if (ok) {
    Serial.println("MQTT connected!");
    mqtt.publish(statusTopic, "online", true);
    mqtt.subscribe(cmdPosTopic);
    mqtt.subscribe(cmdEstopTopic);
  }
  else {
    Serial.print("MQTT failed: ");
    Serial.println(mqttStateText(mqtt.state()));
  }
  return ok;
}

// converts raw packet to the actual sensor reading and publishes it
void publishSensorData(const uint8_t* p) {
  uint16_t rawInner      = (p[0] << 8) | p[1];
  uint16_t rawOuter      = (p[2] << 8) | p[3];
  uint16_t rawPressure   = (p[4] << 8) | p[5];
  uint16_t rawCondensate = (p[6] << 8) | p[7];
  uint16_t rawFeedback   = (p[8] << 8) | p[9];

  float innerTemp  = (rawInner - 496) * (150.0f / (2482 - 496));       // deg C
  float outerTemp  = (rawOuter - 496) * (150.0f / (2482 - 496));       // deg C
  float pressure   = (rawPressure - 496) * (200.0f / (2482 - 496));    // psig
  float condensate = (rawCondensate - 950) / 1100.0f * 3.78541f;       // liters
  float feedback   = rawFeedback * (8.8f / 3317);                      // actuator volts
  if (pressure < 0) pressure = 0;
  if (condensate < 0) condensate = 0;

  // actuator position in % (2 V = closed, 8.8 V = fully open, same as reactor_control.m)
  float feedbackPct = (feedback - 2.0f) * (100.0f / (8.8f - 2.0f));
  if (feedbackPct < 0) feedbackPct = 0;
  if (feedbackPct > 100) feedbackPct = 100;

  if (!mqtt.connected()) return;   // nothing to send to yet, drop this reading

  // the STM32 sends twice a second, the backend only needs one reading per second
  static unsigned long lastPublishMs = 0;
  if (lastPublishMs != 0 && millis() - lastPublishMs < TELEMETRY_MS) return;
  lastPublishMs = millis();

  // seconds since 1970 once the clock has synced over the internet, otherwise seconds since boot
  time_t nowSec = time(nullptr);
  unsigned long timeSec = (nowSec > 1700000000) ? (unsigned long)nowSec : millis() / 1000;

  char target[12];                 // target is null when no valve command is active
  if (haveTarget) snprintf(target, sizeof(target), "%.1f", targetPct);
  else            strlcpy(target, "null", sizeof(target));

  // time, temperature (inner) and pressure are what the backend requires, the rest is extra
  char payload[300];
  snprintf(payload, sizeof(payload),
    "{\"time\":%lu,\"temperature\":%.2f,\"pressure\":%.2f,\"outer_temp\":%.2f,\"condensate\":%.3f,"
    "\"feedback\":%.2f,\"feedback_pct\":%.1f,\"target_pct\":%s,\"estop\":%s}",
    timeSec, innerTemp, pressure, outerTemp, condensate, feedback, feedbackPct, target,
    estop ? "true" : "false");
  mqtt.publish(dataTopic, payload);
}

// reads packets from the STM32: 0xAA 0x55 0x0A <10 data bytes> <checksum>
void readStm32() {
  static uint8_t state = 0;        // 0 = header 1, 1 = header 2, 2 = length, 3 = data, 4 = checksum
  static uint8_t payload[10];
  static uint8_t index = 0;
  static uint8_t sum = 0;

  while (stmSerial.available()) {
    uint8_t b = stmSerial.read();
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

// converts a position target (0-100 %) to the STM32's valve step, same math as reactor_control.m
uint16_t pctToValveStep(float pct) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;

  float volts = 2.0f + (pct / 100.0f) * (8.8f - 2.0f);                 // 2 V closed ... 8.8 V open
  int step = (int)lroundf(783 + (volts - 2.0f) * (459.0f / 8.0f));
  step = (1242 - step) + 783;                                          // output is inverted
  if (step < 783) step = 783;
  if (step > 1242) step = 1242;
  return (uint16_t)step;
}

// sends one valve command packet to the STM32: 0xAA 0x55 0x02 <hi> <lo> <checksum>
void sendValveStep(uint16_t step) {
#ifdef SIM_STM32
  simOnValveStep(step);
#endif
  uint8_t hi = step >> 8;
  uint8_t lo = step & 0xFF;
  uint8_t packet[6] = {0xAA, 0x55, 0x02, hi, lo, (uint8_t)(hi + lo)};
  stmSerial.write(packet, sizeof(packet));
}

// runs when a message arrives on one of the command topics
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
      haveTarget = false;          // valve stays closed until a new target is sent
      Serial.println("Emergency stop released");
    }
  }
  else if (strcmp(topic, cmdPosTopic) == 0) {
    if (estop) return;             // ignore targets while stopped

    char* end;
    float value = strtof(msg, &end);
    while (*end == ' ') end++;
    if (end == msg || *end != '\0' || isnan(value) || value < 0 || value > MAX_ANGLE) {
      Serial.print("Ignored bad valve target: ");
      Serial.println(msg);
      return;
    }

    targetPct = value * 100.0f / MAX_ANGLE;      // 0-180 from the dashboard -> 0-100 % open
    Serial.printf("Valve command %s -> %.1f %%\n", msg, targetPct);
    haveTarget = true;
    lastCmdMs = millis();
  }
}

// keeps the STM32's valve command fresh. If we stop sending, the STM32 closes the valve after 500 ms
void updateValve() {
  if (millis() - lastValveSendMs < VALVE_SEND_MS) return;
  lastValveSendMs = millis();

  if (estop) {
    sendValveStep(pctToValveStep(0));            // closed, kept up until released
    return;
  }

  if (haveTarget && (!mqtt.connected() || (CMD_STALE_MS > 0 && millis() - lastCmdMs >= CMD_STALE_MS))) {
    haveTarget = false;                          // lost the dashboard, let the STM32 fail safe
    Serial.println("Valve target expired, STM32 will close the valve");
  }

  if (haveTarget) sendValveStep(pctToValveStep(targetPct));
}

// status page
void handleStatus() {
  const char* message;
  if (!brokerInfoReceived)      message = "No broker info entered yet";
  else if (mqtt.connected())    message = "Connected to the broker";
  else if (mqtt.state() == -1)  message = "Connecting...";
  else                          message = mqttStateText(mqtt.state());

  char page[700];
  snprintf(page, sizeof(page),
    "<!DOCTYPE html><html><head><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<meta http-equiv=\"refresh\" content=\"3\"></head>"
    "<body style=\"font-family: Helvetica; text-align: center;\">"
    "<h1>Broker Status</h1><p>Broker: %s:%d</p><h2>%s</h2>"
    "<p><a href=\"/\">Change broker settings</a></p>"
    "</body></html>",
    mqtt_host, mqtt_port, message);

  server.send(200, "text/html", page);
}

void handleRoot() {
  server.send(200, "text/html", setupPage);
}

// runs when mqtt broker info is filled out
void handleSave() {
  // form marks host and port as required, but check anyway
  if (!server.hasArg("host") || server.arg("host").length() == 0) {
    server.send(400, "text/html", "<h1>Broker host is required</h1><a href=\"/\">Back</a>");
    return;
  }

  int port = server.arg("port").toInt();     // toInt() returns 0 if not a number
  if (port < 1 || port > 65535) {
    server.send(400, "text/html", "<h1>Invalid port</h1><a href=\"/\">Back</a>");
    return;
  }

  // reject values too long for the buffers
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

  // handle old connection
  if (mqtt.connected()) {
    mqtt.disconnect();
  }
  lastMqttAttempt = 0;

  // send browser straight to the status page
  server.sendHeader("Location", "/status");
  server.send(303);
}

void handleNotFound() {
  server.send(404, "text/plain", "Not found");
}

void setup() {
  Serial.begin(115200);

  // 8 data bits + even parity matches the STM32's USART6 settings
  // note: UART1 takes over pins 43/44, so Serial debug prints no longer come out of them
  stmSerial.setRxBufferSize(1024);
  stmSerial.begin(115200, SERIAL_8E1, STM_RX_PIN, STM_TX_PIN);
#ifdef SIM_STM32
  simSetup();
#endif

  // dual mode for access point + wifi
  WiFi.mode(WIFI_AP_STA);

  // Connect to Wi-Fi network with SSID and password
  Serial.print("Setting AP (Access Point)…");
  // Remove the password parameter, if you want the AP (Access Point) to be open
  WiFi.softAP(ap_ssid, ap_password);

  IPAddress IP = WiFi.softAPIP();
  Serial.print("AP IP address: ");
  Serial.println(IP);

  // Connect to the Wi-Fi Router
  WiFi.begin(wifi_ssid, wifi_password);
  Serial.print("Connecting to WiFi");
  
  Serial.println(" (not waiting, loop() keeps retrying)");
  configTime(0, 0, "pool.ntp.org");   // sets the clock once Wi-Fi is up, used for the telemetry time field
  lastWifiAttempt = millis();
  
  // register which function handles which URL, then start the server
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound(handleNotFound);

  // use mac address to build client id
  uint64_t mac = ESP.getEfuseMac();
  snprintf(clientId, sizeof(clientId), "reactor-%04X%08X", (uint16_t)(mac >> 32), (uint32_t)mac);
  Serial.print("MQTT client ID: "); Serial.println(clientId);

  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(512);         // default 256 is tight for the data message

  server.on("/status", HTTP_GET, handleStatus);

  server.begin();
}

void loop() {
  // checks for new request and calls matching handler
  server.handleClient();

#ifdef SIM_STM32
  simStm32Loop();                  // fake STM32 sensor packets for dev kit testing
#endif

  // pick up any sensor data from the STM32 and publish it
  readStm32();

  // send the current valve command to the STM32
  updateValve();

  // retry Wi-Fi in the background if it dropped or never connected
  if (WiFi.status() != WL_CONNECTED && millis() - lastWifiAttempt >= WIFI_RETRY_MS) {
    lastWifiAttempt = millis();
    Serial.println("Wi-Fi not connected, retrying");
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