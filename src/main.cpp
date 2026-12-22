/*
 * ============================================================================
 *  IoT Smart Doorbell - ESP32 firmware (Wokwi / PlatformIO / Arduino)
 * ============================================================================
 *
 *  Flow
 *  ----
 *   Visitor taps the doorbell  -> chime + OLED "Ringing..."
 *                              -> MQTT publish  ttpu/gofurov/doorbell/ring  {"event":"ring"}
 *   Owner replies (Telegram / web dashboard via the Flask bridge)
 *                              -> MQTT message  ttpu/gofurov/doorbell/reply
 *                              -> reply text shown on the OLED for the visitor
 *   Reset: hold the doorbell >= 1.5 s, send "RESET" / {"action":"reset"} on the
 *          reply topic, or wait for the auto-reset timeout.
 *
 *  Wiring (identical in Wokwi and on real hardware)
 *  ------------------------------------------------
 *   Doorbell trigger : GPIO 25 (D25)
 *       Wokwi  -> pushbutton between GPIO 25 and GND (INPUT_PULLUP, active LOW)
 *       Real   -> TTP223 touch: VCC->3V3, GND->GND, OUT->D25 (active HIGH)
 *                 Only change: set TRIGGER_USE_TTP223 to 1 below. No rewiring.
 *   SSD1306 OLED     : SDA->GPIO 21, SCL->GPIO 22, VCC->3V3, GND->GND (0x3C)
 *   Status LED       : GPIO 26 -> 220R -> LED -> GND
 *   Passive buzzer   : GPIO 27 (+), GND (-)
 * ============================================================================
 */

#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ============================================================================
//  CONFIGURATION - everything you might want to change lives here
// ============================================================================

// ---- Wi-Fi (Wokwi's simulated access point) ----
// Wokwi only provides the open network "Wokwi-GUEST". For the real outdoor
// build, put your home/university SSID and password here instead.
static const char *WIFI_SSID     = "Wokwi-GUEST";
static const char *WIFI_PASSWORD = "";
static const int   WIFI_CHANNEL  = 6;          // Wokwi-GUEST is on ch. 6 -> faster join

// ---- MQTT broker ----
static const char    *MQTT_HOST     = "turin.iotserver.uz";
static const uint16_t MQTT_PORT     = 2890;
static const bool     MQTT_USE_AUTH = true;    // set false for an anonymous broker
static const char    *MQTT_USER     = "userTTPU";
static const char    *MQTT_PASS     = "mqttpass";

// ---- Topics ----
static const char *TOPIC_RING  = "ttpu/gofurov/doorbell/ring";
static const char *TOPIC_REPLY = "ttpu/gofurov/doorbell/reply";

// ---- Pins ----
static const uint8_t PIN_TRIGGER = 25;   // doorbell button / TTP223 OUT
static const uint8_t PIN_SDA     = 21;
static const uint8_t PIN_SCL     = 22;
static const uint8_t PIN_LED     = 26;
static const uint8_t PIN_BUZZER  = 27;

// ---- Trigger type ----
// 0 = pushbutton to GND (Wokwi).  1 = TTP223 touch module (push-pull, HIGH when touched).
#define TRIGGER_USE_TTP223 0

#if TRIGGER_USE_TTP223
static const uint8_t TRIGGER_PIN_MODE     = INPUT_PULLDOWN; // keeps pin LOW if module unplugged
static const int     TRIGGER_ACTIVE_LEVEL = HIGH;
#else
static const uint8_t TRIGGER_PIN_MODE     = INPUT_PULLUP;
static const int     TRIGGER_ACTIVE_LEVEL = LOW;
#endif

// ---- Timing (milliseconds) ----
static const uint32_t DEBOUNCE_MS         = 50;     // one press == one ring
static const uint32_t LONG_PRESS_MS       = 1500;   // hold to clear the screen
static const uint32_t RING_COOLDOWN_MS    = 3000;   // ignore repeated rings within this window
static const uint32_t RING_TIMEOUT_MS     = 60000;  // no reply -> back to idle (0 = never)
static const uint32_t REPLY_AUTO_RESET_MS = 15000;  // reply shown this long  (0 = until reset)
static const uint32_t MQTT_RETRY_MS       = 5000;
static const uint32_t WIFI_RETRY_MS       = 15000;

// ---- OLED ----
static const uint8_t OLED_W    = 128;
static const uint8_t OLED_H    = 64;
static const uint8_t OLED_ADDR = 0x3C;

// ============================================================================
//  GLOBALS
// ============================================================================

Adafruit_SSD1306 display(OLED_W, OLED_H, &Wire, -1);
WiFiClient       wifiClient;
PubSubClient     mqtt(wifiClient);

enum class DoorState { IDLE, RINGING, REPLY };

DoorState state        = DoorState::IDLE;
uint32_t  stateSince   = 0;
uint32_t  lastRingAt   = 0;
bool      ringPending  = false;   // ring pressed while offline -> publish on reconnect
bool      needRedraw   = true;
String    replyText;              // sanitized reply currently on screen

// Connection bookkeeping
uint32_t lastMqttAttempt = 0;
uint32_t lastWifiAttempt = 0;
bool     shownWifiOk     = false;
bool     shownMqttOk     = false;

// ============================================================================
//  BUZZER - small non-blocking melody player
// ============================================================================

struct Note { uint16_t freq; uint16_t ms; };   // freq 0 = rest

static const Note CHIME_RING[]  = { {1319, 180}, {0, 40}, {988, 380} };  // "ding-dong"
static const Note CHIME_REPLY[] = { {1568, 90}, {0, 50}, {1568, 90} };   // short double beep

const Note *melody     = nullptr;
size_t      melodyLen  = 0;
size_t      melodyIdx  = 0;
uint32_t    noteStart  = 0;

void playCurrentNote() {
  if (melody[melodyIdx].freq) tone(PIN_BUZZER, melody[melodyIdx].freq);
  else                        noTone(PIN_BUZZER);
  noteStart = millis();
}

void startMelody(const Note *notes, size_t len) {
  melody = notes; melodyLen = len; melodyIdx = 0;
  playCurrentNote();
}

void updateMelody() {
  if (!melody) return;
  if (millis() - noteStart < melody[melodyIdx].ms) return;
  if (++melodyIdx >= melodyLen) {
    noTone(PIN_BUZZER);
    melody = nullptr;
    return;
  }
  playCurrentNote();
}

// ============================================================================
//  TEXT HELPERS
// ============================================================================

// The default Adafruit GFX font is 7-bit ASCII. Convert common UTF-8 punctuation
// (em dash, smart quotes, ellipsis) into ASCII and drop anything else unknown.
String sanitizeForOled(const String &in) {
  String out;
  out.reserve(in.length());
  const size_t n = in.length();
  for (size_t i = 0; i < n; ++i) {
    uint8_t c = (uint8_t)in[i];
    if (c < 0x80) {                         // plain ASCII
      if (c == '\n' || (c >= 0x20 && c < 0x7F)) out += (char)c;
      else if (c == '\t' || c == '\r') out += ' ';
      continue;
    }
    // 3-byte sequences starting with E2 80 xx (General Punctuation block)
    if (c == 0xE2 && i + 2 < n && (uint8_t)in[i + 1] == 0x80) {
      uint8_t d = (uint8_t)in[i + 2];
      if (d == 0x93 || d == 0x94)      out += '-';     // en / em dash
      else if (d == 0x98 || d == 0x99) out += '\'';    // single quotes
      else if (d == 0x9C || d == 0x9D) out += '"';     // double quotes
      else if (d == 0xA6)              out += "...";   // ellipsis
      else                             out += '?';
      i += 2;
      continue;
    }
    // Any other multi-byte char: skip its continuation bytes, show '?'
    int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : 0;
    i += extra;
    out += '?';
  }
  out.trim();
  return out;
}

// Greedy word-wrap into lines of at most `width` characters. Honors '\n'.
// Returns the number of lines written into `lines` (max `maxLines`).
int wordWrap(const String &text, int width, String *lines, int maxLines) {
  int count = 0;
  String current;
  String word;

  auto flushLine = [&]() {
    if (count < maxLines) lines[count] = current;
    count++;
    current = "";
  };
  auto pushWord = [&]() {
    while ((int)word.length() > width) {            // hard-split very long words
      if (current.length()) flushLine();
      current = word.substring(0, width);
      word = word.substring(width);
      flushLine();
    }
    if (!word.length()) return;
    if (current.length() == 0)                          current = word;
    else if ((int)(current.length() + 1 + word.length()) <= width) current += " " + word;
    else { flushLine(); current = word; }
    word = "";
  };

  for (size_t i = 0; i <= text.length(); ++i) {
    char ch = (i < text.length()) ? text[i] : '\0';
    if (ch == ' ' || ch == '\n' || ch == '\0') {
      pushWord();
      if (ch == '\n') flushLine();
    } else {
      word += ch;
    }
  }
  if (current.length()) flushLine();
  return count;
}

void printCentered(const String &s, int16_t y, uint8_t size) {
  int16_t x1, y1; uint16_t w, h;
  display.setTextSize(size);
  display.getTextBounds(s.c_str(), 0, 0, &x1, &y1, &w, &h);
  int16_t x = (OLED_W - (int16_t)w) / 2;
  display.setCursor(x < 0 ? 0 : x, y);
  display.print(s);
}

// ============================================================================
//  SCREENS
// ============================================================================

void drawStatusBar() {
  bool wifiOk = WiFi.status() == WL_CONNECTED;
  bool mqttOk = mqtt.connected();
  display.setTextSize(1);
  display.setCursor(0, 56);
  display.print(wifiOk ? "WiFi:OK " : "WiFi:-- ");
  display.print(mqttOk ? "MQTT:OK" : "MQTT:--");
  shownWifiOk = wifiOk;
  shownMqttOk = mqttOk;
}

void drawIdle() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  printCentered("SMART DOORBELL", 2, 1);
  display.drawFastHLine(0, 13, OLED_W, SSD1306_WHITE);

  // little bell icon
  display.fillCircle(64, 28, 7, SSD1306_WHITE);
  display.fillRect(57, 28, 15, 6, SSD1306_WHITE);
  display.fillRect(55, 33, 19, 2, SSD1306_WHITE);
  display.fillCircle(64, 37, 2, SSD1306_WHITE);

  printCentered("Ready - Tap to Ring", 44, 1);
  drawStatusBar();
  display.display();
}

void drawRinging() {
  static const char *DOTS[] = { "", ".", "..", "..." };
  uint8_t phase = ((millis() - stateSince) / 400) % 4;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(2);
  display.setCursor(4, 10);
  display.print("Ringing");
  display.print(DOTS[phase]);

  printCentered("Waiting for reply", 34, 1);
  if (ringPending) printCentered("(offline - queued)", 44, 1);
  drawStatusBar();
  display.display();
}

void drawReply() {
  display.clearDisplay();

  // Header bar
  display.fillRect(0, 0, OLED_W, 11, SSD1306_WHITE);
  display.setTextColor(SSD1306_BLACK);
  printCentered("MESSAGE FROM OWNER", 2, 1);
  display.setTextColor(SSD1306_WHITE);

  // Short messages get large text, long ones small text.
  String lines[8];
  int n = wordWrap(replyText, 10, lines, 3);            // size 2: 10 chars x 3 lines
  if (n <= 3) {
    for (int i = 0; i < n; ++i) printCentered(lines[i], 15 + i * 16, 2);
  } else {
    const int maxLines = 6;                             // size 1: 21 chars x 6 lines
    n = wordWrap(replyText, 21, lines, 8);
    int shown = n > maxLines ? maxLines : n;
    // Leave the bottom row for the hint if there is room
    int top = (shown <= 5) ? 14 : 13;
    for (int i = 0; i < shown; ++i) {
      String l = lines[i];
      if (i == shown - 1 && n > maxLines) l = l.substring(0, 18) + "...";
      printCentered(l, top + i * 9, 1);
    }
    if (shown <= 4) printCentered("hold button to clear", 56, 1);
  }
  display.display();
}

void redraw() {
  switch (state) {
    case DoorState::IDLE:    drawIdle();    break;
    case DoorState::RINGING: drawRinging(); break;
    case DoorState::REPLY:   drawReply();   break;
  }
  needRedraw = false;
}

// ============================================================================
//  STATE TRANSITIONS
// ============================================================================

void setState(DoorState s) {
  state = s;
  stateSince = millis();
  needRedraw = true;
}

void goIdle(const char *why) {
  Serial.printf("[STATE] -> IDLE (%s)\n", why);
  replyText = "";
  setState(DoorState::IDLE);
}

bool publishRing() {
  JsonDocument doc;
  doc["event"] = "ring";
  char buf[48];
  size_t len = serializeJson(doc, buf, sizeof(buf));
  bool ok = mqtt.publish(TOPIC_RING, (const uint8_t *)buf, len, false);
  Serial.printf("[MQTT] publish %s %s -> %s\n", TOPIC_RING, buf, ok ? "ok" : "FAILED");
  return ok;
}

void ringDoorbell() {
  uint32_t now = millis();
  if (lastRingAt != 0 && now - lastRingAt < RING_COOLDOWN_MS) {
    Serial.println("[RING] ignored (cool-down)");
    return;
  }
  lastRingAt = now;
  Serial.println("[RING] doorbell pressed");

  startMelody(CHIME_RING, sizeof(CHIME_RING) / sizeof(Note));
  replyText = "";
  setState(DoorState::RINGING);

  ringPending = !(mqtt.connected() && publishRing());
  if (ringPending) Serial.println("[RING] offline - will publish when MQTT reconnects");
}

void showReply(const String &text) {
  replyText = sanitizeForOled(text);
  if (replyText.length() == 0) return;
  Serial.printf("[STATE] -> REPLY \"%s\"\n", replyText.c_str());
  startMelody(CHIME_REPLY, sizeof(CHIME_REPLY) / sizeof(Note));
  setState(DoorState::REPLY);
}

// ============================================================================
//  TRIGGER INPUT (debounced, short press = ring, long press = clear)
// ============================================================================

struct {
  bool     rawLast    = false;
  bool     stable     = false;   // debounced "is pressed"
  uint32_t rawChanged = 0;
  uint32_t pressedAt  = 0;
  bool     longFired  = false;
} trig;

inline bool triggerRawPressed() { return digitalRead(PIN_TRIGGER) == TRIGGER_ACTIVE_LEVEL; }

void pollTrigger() {
  uint32_t now = millis();
  bool raw = triggerRawPressed();

  if (raw != trig.rawLast) { trig.rawLast = raw; trig.rawChanged = now; }

  if (now - trig.rawChanged >= DEBOUNCE_MS && raw != trig.stable) {
    trig.stable = raw;
    if (raw) {                       // press started
      trig.pressedAt = now;
      trig.longFired = false;
    } else if (!trig.longFired) {    // released before long-press -> one ring
      ringDoorbell();
    }
  }

  if (trig.stable && !trig.longFired && now - trig.pressedAt >= LONG_PRESS_MS) {
    trig.longFired = true;           // long press -> clear screen, no ring
    goIdle("long press");
  }
}

// ============================================================================
//  MQTT
// ============================================================================

void onMqttMessage(char *topic, byte *payload, unsigned int len) {
  String msg;
  msg.reserve(len);
  for (unsigned int i = 0; i < len; ++i) msg += (char)payload[i];
  msg.trim();
  Serial.printf("[MQTT] <- %s : %s\n", topic, msg.c_str());

  if (strcmp(topic, TOPIC_REPLY) != 0 || msg.length() == 0) return;

  // JSON form: {"message":"..."}  or  {"action":"reset"}
  if (msg.startsWith("{")) {
    JsonDocument doc;
    if (deserializeJson(doc, msg) == DeserializationError::Ok) {
      const char *action = doc["action"] | "";
      if (strcasecmp(action, "reset") == 0 || strcasecmp(action, "clear") == 0) {
        goIdle("remote reset");
        return;
      }
      const char *m = doc["message"] | "";
      if (m[0]) showReply(String(m));
      return;
    }
  }

  // Plain-text form
  if (msg.equalsIgnoreCase("RESET") || msg.equalsIgnoreCase("CLEAR")) {
    goIdle("remote reset");
    return;
  }
  showReply(msg);
}

void ensureMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;
  uint32_t now = millis();
  if (lastMqttAttempt != 0 && now - lastMqttAttempt < MQTT_RETRY_MS) return;
  lastMqttAttempt = now;

  String clientId = "doorbell-esp32-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  Serial.printf("[MQTT] connecting to %s:%u as %s ... ", MQTT_HOST, MQTT_PORT, clientId.c_str());

  bool ok = MQTT_USE_AUTH ? mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)
                          : mqtt.connect(clientId.c_str());
  if (!ok) {
    Serial.printf("failed, rc=%d\n", mqtt.state());
    return;
  }
  Serial.println("connected");
  mqtt.subscribe(TOPIC_REPLY, 1);
  Serial.printf("[MQTT] subscribed to %s\n", TOPIC_REPLY);

  if (ringPending && publishRing()) {
    ringPending = false;
    needRedraw = true;
  }
}

void ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return;
  uint32_t now = millis();
  if (now - lastWifiAttempt < WIFI_RETRY_MS) return;
  lastWifiAttempt = now;
  Serial.println("[WiFi] (re)connecting...");
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD, WIFI_CHANNEL);
}

// ============================================================================
//  SETUP / LOOP
// ============================================================================

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println("\n=== Smart Doorbell booting ===");

  pinMode(PIN_TRIGGER, TRIGGER_PIN_MODE);
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_LED, LOW);

  Wire.begin(PIN_SDA, PIN_SCL);
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("[OLED] SSD1306 not found - continuing without display");
  }
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  printCentered("Connecting WiFi...", 28, 1);
  display.display();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD, WIFI_CHANNEL);
  lastWifiAttempt = millis();
  Serial.printf("[WiFi] connecting to %s", WIFI_SSID);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) {
    delay(250);
    Serial.print('.');
  }
  Serial.println(WiFi.status() == WL_CONNECTED
                     ? String(" OK, IP ") + WiFi.localIP().toString()
                     : String(" not yet - will keep retrying"));

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(512);      // replies can be longer than the 256 B default
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(5);
  ensureMqtt();

  goIdle("boot");
}

void loop() {
  ensureWifi();
  ensureMqtt();
  mqtt.loop();

  pollTrigger();
  updateMelody();

  uint32_t now = millis();
  uint32_t inState = now - stateSince;

  // Auto-reset timers
  if (state == DoorState::RINGING && RING_TIMEOUT_MS && inState > RING_TIMEOUT_MS) {
    goIdle("no reply - timeout");
  } else if (state == DoorState::REPLY && REPLY_AUTO_RESET_MS && inState > REPLY_AUTO_RESET_MS) {
    goIdle("reply auto-reset");
  }

  // Status LED: off when idle, blinking while ringing, solid while showing a reply
  bool led = (state == DoorState::REPLY) ||
             (state == DoorState::RINGING && (inState / 250) % 2 == 0);
  digitalWrite(PIN_LED, led ? HIGH : LOW);

  // Redraw on change; animate ringing; refresh status bar on connection changes
  static uint32_t lastAnim = 0;
  if (state == DoorState::RINGING && now - lastAnim >= 400) { lastAnim = now; needRedraw = true; }
  if (state != DoorState::REPLY &&
      (shownWifiOk != (WiFi.status() == WL_CONNECTED) || shownMqttOk != mqtt.connected())) {
    needRedraw = true;
  }
  if (needRedraw) redraw();
}
