/*
 * Smart Electricity Usage & Fault Monitor  (ESP32, Wokwi simulation)
 *
 * - Metering: V, I, P, kWh, slab-based bill, projected monthly bill, CO2
 * - Protection: debounced fault detection, latching trip relay,
 *               auto-reclose for voltage faults, manual reset for current faults
 * - Cloud: MQTT telemetry, retained status with Last-Will, event stream,
 *          remote commands + remote threshold configuration
 * - Local UI: 3-page OLED, 2 push buttons, LEDs, buzzer
 * - Persistence: energy + limits survive reboot (NVS)
 */
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Preferences.h>
#include <time.h>

// ---------- Network ----------
const char* WIFI_SSID = "Wokwi-GUEST";
const char* WIFI_PASS = "";
const char* MQTT_HOST = "broker.emqx.io";
const uint16_t MQTT_PORT = 1883;
const String BASE = "smart-electricity-monitor/suryansh-7f3a";
const String T_DATA = BASE + "/data";
const String T_EVENT = BASE + "/event";
const String T_STATUS = BASE + "/status";
const String T_CONFIG = BASE + "/config";
const String T_CMD = BASE + "/cmd";

// ---------- Pins ----------
#define PIN_V 34
#define PIN_I 35
#define PIN_GREEN 18
#define PIN_RED 19
#define PIN_BUZZER 23
#define PIN_RELAY 27
#define PIN_BTN_RESET 25   // short: reset fault | long: reset energy
#define PIN_BTN_PAGE 26    // short: next page   | long: mute alarm

// ---------- Constants ----------
const float POWER_FACTOR = 0.95;
const float CO2_KG_PER_KWH = 0.82;      // approximate grid factor, adjust as needed
const float SIM_SCALE = 60.0;           // 1 real second = 60 simulated seconds
const uint8_t CONFIRM_SAMPLES = 3;      // fault must persist 3 samples (1.5 s)
const uint32_t RECLOSE_DELAY_MS = 5000; // voltage must be healthy this long
const uint32_t SAMPLE_MS = 500, PUBLISH_MS = 1000, SAVE_MS = 60000;

// Illustrative slab tariff (Rs/kWh) - replace with your utility's slabs
struct Slab { float upTo; float rate; };
const Slab SLABS[] = {{100, 5.0}, {300, 7.0}, {1e9, 9.0}};
const float FIXED_CHARGE = 50.0;

struct Limits { float vMin = 207, vMax = 253, iMax = 10, pMax = 2200; } lim;

enum Fault { F_NONE, F_UNDERVOLTAGE, F_OVERVOLTAGE, F_OVERCURRENT, F_OVERPOWER };
const char* FAULT_NAME[] = {"NORMAL", "UNDERVOLTAGE", "OVERVOLTAGE", "OVERCURRENT", "OVERPOWER"};

// ---------- State ----------
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
WiFiClient net;
PubSubClient mqtt(net);
Preferences prefs;

float vF = -1, iF = -1;                 // filtered load-side readings
float voltage, current, power;          // as metered (0 A when relay open)
double energy = 0, sessionKwh = 0, sessionSimSec = 0;
float peakPower = 0, peakCurrent = 0;

bool relayClosed = true, tripped = false, manualOff = false, muted = false;
Fault active = F_NONE, cand = F_NONE;
uint8_t candCount = 0;
uint32_t clearSince = 0, tripCount = 0;

uint8_t page = 0;
uint32_t tSample = 0, tPublish = 0, tSave = 0, tMqtt = 0, tWifi = 0, tEnergy = 0;

struct Btn { uint8_t pin; bool wasDown = false; uint32_t downAt = 0; bool longDone = false; };
Btn bReset{PIN_BTN_RESET}, bPage{PIN_BTN_PAGE};

// ---------- Helpers ----------
double r2(double x) { return round(x * 100.0) / 100.0; }

float billFor(double kwh) {
  double bill = FIXED_CHARGE, prev = 0;
  for (auto& s : SLABS) {
    if (kwh <= prev) break;
    bill += (min(kwh, (double)s.upTo) - prev) * s.rate;
    prev = s.upTo;
  }
  return bill;
}

Fault evaluate(float v, float i, float p) {
  if (v < lim.vMin) return F_UNDERVOLTAGE;
  if (v > lim.vMax) return F_OVERVOLTAGE;
  if (i > lim.iMax) return F_OVERCURRENT;
  if (p > lim.pMax) return F_OVERPOWER;
  return F_NONE;
}

float readAvg(int pin) {
  uint32_t s = 0;
  for (int k = 0; k < 16; k++) s += analogRead(pin);
  return s / 16.0f;
}

void loadSettings() {
  prefs.begin("monitor", false);
  energy = prefs.getDouble("energy", 0);
  tripCount = prefs.getUInt("trips", 0);
  lim.vMin = prefs.getFloat("vMin", lim.vMin);
  lim.vMax = prefs.getFloat("vMax", lim.vMax);
  lim.iMax = prefs.getFloat("iMax", lim.iMax);
  lim.pMax = prefs.getFloat("pMax", lim.pMax);
}

void saveSettings() {
  prefs.putDouble("energy", energy);
  prefs.putUInt("trips", tripCount);
  prefs.putFloat("vMin", lim.vMin);
  prefs.putFloat("vMax", lim.vMax);
  prefs.putFloat("iMax", lim.iMax);
  prefs.putFloat("pMax", lim.pMax);
}

// ---------- MQTT out ----------
void publishEvent(const char* type, const char* detail) {
  if (!mqtt.connected()) return;
  JsonDocument d;
  d["ts"] = (uint32_t)time(nullptr);
  d["type"] = type;
  d["detail"] = detail;
  d["voltage"] = r2(vF);
  d["current"] = r2(iF);
  d["power"] = r2(vF * iF * POWER_FACTOR);
  char buf[256];
  serializeJson(d, buf);
  mqtt.publish(T_EVENT.c_str(), buf);
  Serial.printf("[EVENT] %s %s\n", type, detail);
}

void publishConfig() {
  if (!mqtt.connected()) return;
  JsonDocument d;
  d["vMin"] = lim.vMin; d["vMax"] = lim.vMax;
  d["iMax"] = lim.iMax; d["pMax"] = lim.pMax;
  char buf[160];
  serializeJson(d, buf);
  mqtt.publish(T_CONFIG.c_str(), buf, true);
}

void publishTelemetry() {
  if (!mqtt.connected()) return;
  double simH = sessionSimSec / 3600.0;
  double projKwh = simH > 0.05 ? sessionKwh / simH * 720.0 : 0;

  JsonDocument d;
  d["ts"] = (uint32_t)time(nullptr);
  d["voltage"] = r2(voltage);
  d["current"] = r2(current);
  d["power"] = r2(power);
  d["apparent"] = r2(voltage * current);
  d["pf"] = POWER_FACTOR;
  d["energy"] = round(energy * 10000.0) / 10000.0;
  d["bill"] = r2(billFor(energy));
  d["projKwh"] = r2(projKwh);
  d["projBill"] = r2(projKwh > 0 ? billFor(projKwh) : 0);
  d["co2"] = r2(energy * CO2_KG_PER_KWH);
  d["peakPower"] = r2(peakPower);
  d["peakCurrent"] = r2(peakCurrent);
  d["relay"] = relayClosed;
  d["fault"] = (active != F_NONE);
  d["status"] = manualOff ? "MANUAL_OFF" : FAULT_NAME[active];
  d["trips"] = tripCount;
  d["muted"] = muted;
  d["rssi"] = WiFi.RSSI();
  d["uptime"] = millis() / 1000;
  d["simScale"] = SIM_SCALE;
  char buf[640];
  size_t n = serializeJson(d, buf);
  mqtt.publish(T_DATA.c_str(), (const uint8_t*)buf, n, false);
}

// ---------- Protection logic ----------
void setRelay(bool closed) {
  relayClosed = closed;
  digitalWrite(PIN_RELAY, closed ? HIGH : LOW);
}

void tripRelay(Fault f) {
  active = f;
  tripped = true;
  tripCount++;
  setRelay(false);
  publishEvent("TRIP", FAULT_NAME[f]);
}

bool tryReset(const char* source) {
  if (manualOff) manualOff = false;
  if (!tripped) { if (!relayClosed) setRelay(true); return true; }
  if (evaluate(vF, iF, vF * iF * POWER_FACTOR) != F_NONE) {
    publishEvent("RESET_DENIED", "Fault condition still present");
    return false;
  }
  tripped = false; active = F_NONE; cand = F_NONE; candCount = 0; clearSince = 0;
  setRelay(true);
  publishEvent("RESET", source);
  return true;
}

void resetEnergy() {
  energy = 0; sessionKwh = 0; sessionSimSec = 0; peakPower = 0; peakCurrent = 0;
  saveSettings();
  publishEvent("ENERGY_RESET", "Counters cleared");
}

// ---------- Sampling ----------
void sampleStep() {
  float vRaw = 180.0f + readAvg(PIN_V) / 4095.0f * 90.0f;   // pot -> 180..270 V
  float iRaw = readAvg(PIN_I) / 4095.0f * 15.0f;            // pot -> 0..15 A
  vF = vF < 0 ? vRaw : 0.3f * vRaw + 0.7f * vF;             // EMA filter
  iF = iF < 0 ? iRaw : 0.3f * iRaw + 0.7f * iF;
  float pLoad = vF * iF * POWER_FACTOR;

  Fault f = evaluate(vF, iF, pLoad);
  if (f != F_NONE) {
    candCount = (f == cand) ? candCount + 1 : 1;
    cand = f;
    if (candCount >= CONFIRM_SAMPLES && !tripped && !manualOff) tripRelay(f);
  } else { cand = F_NONE; candCount = 0; }

  // Auto-reclose only for voltage faults; current/power faults stay latched
  if (tripped && (active == F_UNDERVOLTAGE || active == F_OVERVOLTAGE)) {
    if (f == F_NONE) {
      if (!clearSince) clearSince = millis();
      if (millis() - clearSince > RECLOSE_DELAY_MS) {
        tripped = false; active = F_NONE; clearSince = 0;
        setRelay(true);
        publishEvent("AUTO_RECLOSE", "Voltage back in range");
      }
    } else clearSince = 0;
  }

  voltage = vF;
  current = relayClosed ? iF : 0;
  power = relayClosed ? pLoad : 0;
  peakPower = max(peakPower, power);
  peakCurrent = max(peakCurrent, current);

  bool bad = (active != F_NONE) || manualOff;
  digitalWrite(PIN_GREEN, bad ? LOW : HIGH);
  digitalWrite(PIN_RED, bad ? HIGH : LOW);
}

void accumulateEnergy() {
  uint32_t now = millis();
  if (tEnergy) {
    double dt = (now - tEnergy) / 1000.0 * SIM_SCALE;       // simulated seconds
    double dk = power * dt / 3600000.0;                      // W*s -> kWh
    energy += dk; sessionKwh += dk; sessionSimSec += dt;
  }
  tEnergy = now;
}

// ---------- Local UI ----------
void drawOLED() {
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0, 0);
  const char* st = manualOff ? "MANUAL OFF" : FAULT_NAME[active];
  oled.printf("%s  %c%c\n", page == 0 ? "LIVE" : page == 1 ? "BILLING" : "SYSTEM",
              mqtt.connected() ? 'C' : 'x', relayClosed ? 'R' : '-');
  oled.drawFastHLine(0, 10, 128, SSD1306_WHITE);
  oled.setCursor(0, 14);
  if (page == 0) {
    oled.printf("Voltage %6.1f V\nCurrent %6.2f A\nPower   %6.0f W\nStatus  %s", voltage, current, power, st);
  } else if (page == 1) {
    oled.printf("Energy %.4f kWh\nBill   Rs %.2f\nPeak   %.0f W\nCO2    %.3f kg", energy, billFor(energy), peakPower, energy * CO2_KG_PER_KWH);
  } else {
    oled.printf("WiFi %s\nMQTT %s\nTrips %lu\nUp %lus", WiFi.status() == WL_CONNECTED ? "OK" : "down",
                mqtt.connected() ? "OK" : "down", (unsigned long)tripCount, (unsigned long)(millis() / 1000));
  }
  if (active != F_NONE && (millis() / 500) % 2) {            // blinking fault bar
    oled.fillRect(0, 54, 128, 10, SSD1306_WHITE);
    oled.setTextColor(SSD1306_BLACK);
    oled.setCursor(2, 55);
    oled.print(FAULT_NAME[active]);
  }
  oled.display();
}

void driveBuzzer() {
  bool alarm = (active != F_NONE) && !muted;
  if (alarm && (millis() % 1000) < 250) tone(PIN_BUZZER, 2400);
  else noTone(PIN_BUZZER);
}

int pollButton(Btn& b, uint32_t longMs) {   // 0 none, 1 short, 2 long
  bool down = digitalRead(b.pin) == LOW;
  int ev = 0;
  if (down && !b.wasDown) { b.downAt = millis(); b.longDone = false; }
  if (down && !b.longDone && millis() - b.downAt >= longMs) { b.longDone = true; ev = 2; }
  if (!down && b.wasDown && !b.longDone && millis() - b.downAt > 30) ev = 1;
  b.wasDown = down;
  return ev;
}

void handleButtons() {
  int e = pollButton(bReset, 3000);
  if (e == 1) tryReset("Button");
  if (e == 2) resetEnergy();
  e = pollButton(bPage, 1500);
  if (e == 1) page = (page + 1) % 3;
  if (e == 2) { muted = !muted; publishEvent("MUTE", muted ? "Alarm muted" : "Alarm unmuted"); }
}

// ---------- MQTT in ----------
void onMessage(char* topic, byte* payload, unsigned int len) {
  JsonDocument d;
  if (deserializeJson(d, payload, len)) return;
  String cmd = d["cmd"] | "";
  if (cmd == "relay") {
    String s = d["state"] | "";
    if (s == "off") { manualOff = true; setRelay(false); publishEvent("MANUAL_OFF", "Opened remotely"); }
    else if (s == "on") tryReset("Remote");
  } else if (cmd == "reset_fault") tryReset("Remote");
  else if (cmd == "reset_energy") resetEnergy();
  else if (cmd == "mute") { muted = d["value"] | !muted; }
  else if (cmd == "config") {
    lim.vMin = d["vMin"] | lim.vMin; lim.vMax = d["vMax"] | lim.vMax;
    lim.iMax = d["iMax"] | lim.iMax; lim.pMax = d["pMax"] | lim.pMax;
    saveSettings(); publishConfig(); publishEvent("CONFIG", "Limits updated");
  }
}

void maintainConnections() {
  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - tWifi > 10000) { tWifi = millis(); WiFi.begin(WIFI_SSID, WIFI_PASS, 6); }
    return;
  }
  if (mqtt.connected() || millis() - tMqtt < 5000) return;
  tMqtt = millis();
  char id[40];
  snprintf(id, sizeof(id), "EnergyMonitor-%08X", (uint32_t)ESP.getEfuseMac());
  if (mqtt.connect(id, nullptr, nullptr, T_STATUS.c_str(), 1, true, "offline")) {
    mqtt.publish(T_STATUS.c_str(), "online", true);
    mqtt.subscribe(T_CMD.c_str());
    publishConfig();
    publishEvent("BOOT", "Connected to broker");
  }
}

// ---------- Arduino ----------
void setup() {
  Serial.begin(115200);
  pinMode(PIN_GREEN, OUTPUT); pinMode(PIN_RED, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT); pinMode(PIN_RELAY, OUTPUT);
  pinMode(PIN_BTN_RESET, INPUT_PULLUP); pinMode(PIN_BTN_PAGE, INPUT_PULLUP);
  analogReadResolution(12);
  setRelay(true);
  loadSettings();

  Wire.begin(21, 22);
  if (!oled.begin(SSD1306_SWITCHCAPVCC, 0x3C)) Serial.println("OLED init failed");
  oled.clearDisplay(); oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(0, 24); oled.print("Starting monitor..."); oled.display();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS, 6);
  for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) delay(500);
  configTime(19800, 0, "pool.ntp.org");          // IST (UTC+5:30)

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(768);
  mqtt.setCallback(onMessage);
  Serial.println("Smart Electricity Monitor ready");
}

void loop() {
  maintainConnections();
  mqtt.loop();
  handleButtons();
  driveBuzzer();

  uint32_t now = millis();
  if (now - tSample >= SAMPLE_MS) {
    tSample = now;
    sampleStep(); accumulateEnergy(); drawOLED();
    Serial.printf("V=%.1f I=%.2f P=%.0f kWh=%.4f %s\n", voltage, current, power, energy,
                  manualOff ? "MANUAL_OFF" : FAULT_NAME[active]);
  }
  if (now - tPublish >= PUBLISH_MS) { tPublish = now; publishTelemetry(); }
  if (now - tSave >= SAVE_MS) { tSave = now; saveSettings(); }
}
