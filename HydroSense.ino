#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Preferences.h>
#include <Firebase_ESP_Client.h>
#include <addons/TokenHelper.h>
#include <addons/RTDBHelper.h>

#define WIFI_SSID      "YOUR_WIFI_NAME"
#define WIFI_PASSWORD  "YOUR_WIFI_PASSWORD"

#define API_KEY        "YOUR_FIREBASE_WEB_API_KEY"
#define DATABASE_URL   "https://YOUR-PROJECT-default-rtdb.REGION.firebasedatabase.app/"
#define USER_EMAIL     "YOUR_DEVICE_USER_EMAIL"
#define USER_PASSWORD  "YOUR_DEVICE_USER_PASSWORD"

#define BOT_TOKEN      "YOUR_TELEGRAM_BOT_TOKEN"
#define CHAT_ID        "YOUR_TELEGRAM_CHAT_ID"

#define TEMP_PIN  4
#define PH_PIN    35
#define LDR_PIN   34
#define LED_PIN   25

float PH7_MV = 2500.0;
float PH4_MV = 3000.0;
float CLEAR_RAW  = 200.0;
float CLOUDY_RAW = 2500.0;

const unsigned long READ_EVERY_MS   = 5000;
const unsigned long THRESH_EVERY_MS = 10000;
const unsigned long REMIND_EVERY_MS = 30UL * 60UL * 1000UL;

OneWire oneWire(TEMP_PIN);
DallasTemperature tempSensor(&oneWire);
Preferences prefs;

FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

struct Thresholds {
  float tempMin = 20.0, tempMax = 32.0;
  float phMin   = 6.5,  phMax   = 8.5;
  float turbMax = 60.0;
} th;

enum State { S_OK, S_LOW, S_HIGH };

struct Channel {
  const char* name;
  const char* unit;
  int decimals;
  float hyst;
  float value;
  bool valid;
  State state;
  unsigned long lastAlert;
};

Channel ch[3] = {
  {"Temperature", " C", 1, 0.3f, NAN, false, S_OK, 0},
  {"pH",          "",   2, 0.1f, NAN, false, S_OK, 0},
  {"Turbidity",   "",   0, 2.0f, NAN, false, S_OK, 0},
};

unsigned long lastRead = 0, lastThresh = 0, lastWifiTry = 0;

void sendTelegram(const String& msg) {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String("https://api.telegram.org/bot") + BOT_TOKEN + "/sendMessage";
  if (!http.begin(client, url)) return;
  http.addHeader("Content-Type", "application/json");
  String body = String("{\"chat_id\":\"") + CHAT_ID + "\",\"text\":\"" + msg + "\"}";
  int code = http.POST(body);
  Serial.printf("Telegram -> HTTP %d\n", code);
  http.end();
}

float readTemperature() {
  tempSensor.requestTemperatures();
  float t = tempSensor.getTempCByIndex(0);
  if (t == DEVICE_DISCONNECTED_C || t < -50) return NAN;
  return t;
}

float readPH() {
  float sum = 0;
  for (int i = 0; i < 40; i++) { sum += analogReadMilliVolts(PH_PIN); delay(5); }
  float mv = sum / 40.0f;
  Serial.printf("  [pH raw] %.0f mV\n", mv);
  float pHperMv = (7.0f - 4.0f) / (PH7_MV - PH4_MV);
  return 7.0f + (mv - PH7_MV) * pHperMv;
}

float readTurbidity() {
  long on = 0, off = 0;
  const int N = 20;
  for (int i = 0; i < N; i++) {
    if (LED_PIN >= 0) {
      digitalWrite(LED_PIN, LOW);  delay(3); off += analogRead(LDR_PIN);
      digitalWrite(LED_PIN, HIGH); delay(3);
    }
    on += analogRead(LDR_PIN);
  }
  float raw = (float)on / N - (LED_PIN >= 0 ? (float)off / N : 0.0f);
  Serial.printf("  [turbidity raw] %.0f\n", raw);
  float idx = (raw - CLEAR_RAW) * 100.0f / (CLOUDY_RAW - CLEAR_RAW);
  return constrain(idx, 0.0f, 100.0f);
}

void loadThresholdsFromFlash() {
  prefs.begin("hydro", true);
  th.tempMin = prefs.getFloat("tMin", th.tempMin);
  th.tempMax = prefs.getFloat("tMax", th.tempMax);
  th.phMin   = prefs.getFloat("pMin", th.phMin);
  th.phMax   = prefs.getFloat("pMax", th.phMax);
  th.turbMax = prefs.getFloat("uMax", th.turbMax);
  prefs.end();
}

void saveThresholdsToFlash() {
  prefs.begin("hydro", false);
  prefs.putFloat("tMin", th.tempMin);
  prefs.putFloat("tMax", th.tempMax);
  prefs.putFloat("pMin", th.phMin);
  prefs.putFloat("pMax", th.phMax);
  prefs.putFloat("uMax", th.turbMax);
  prefs.end();
}

bool getNum(FirebaseJson& json, const char* key, float& out) {
  FirebaseJsonData d;
  if (json.get(d, key) && d.success && (d.type == "float" || d.type == "double" || d.type == "int")) {
    out = d.to<float>();
    return true;
  }
  return false;
}

void fetchThresholds() {
  if (!Firebase.ready()) return;
  if (!Firebase.RTDB.getJSON(&fbdo, "/hydrosense/thresholds")) {
    Serial.println("Threshold fetch failed: " + fbdo.errorReason());
    return;
  }
  FirebaseJson& json = fbdo.jsonObject();
  Thresholds n = th;
  getNum(json, "temp_min", n.tempMin);
  getNum(json, "temp_max", n.tempMax);
  getNum(json, "ph_min",   n.phMin);
  getNum(json, "ph_max",   n.phMax);
  getNum(json, "turb_max", n.turbMax);

  if (n.tempMin >= n.tempMax || n.phMin >= n.phMax) {
    Serial.println("Ignoring invalid thresholds from Firebase");
    return;
  }
  if (n.tempMin != th.tempMin || n.tempMax != th.tempMax || n.phMin != th.phMin ||
      n.phMax != th.phMax || n.turbMax != th.turbMax) {
    th = n;
    saveThresholdsToFlash();
    Serial.printf("New thresholds: temp %.1f-%.1f | pH %.2f-%.2f | turb <= %.0f\n",
                  th.tempMin, th.tempMax, th.phMin, th.phMax, th.turbMax);
  }
}

void evaluate(Channel& c, float lo, float hi) {
  if (!c.valid) return;
  State n;
  if (c.value < lo) n = S_LOW;
  else if (c.value > hi) n = S_HIGH;
  else if (c.state == S_LOW  && c.value < lo + c.hyst) n = S_LOW;
  else if (c.state == S_HIGH && c.value > hi - c.hyst) n = S_HIGH;
  else n = S_OK;

  unsigned long now = millis();
  String val = String(c.value, c.decimals) + c.unit;

  if (n != c.state) {
    c.state = n;
    c.lastAlert = now;
    if (n == S_OK) {
      sendTelegram(String("✅ HydroSense: ") + c.name + " is back in range: " + val);
    } else {
      String lim = String(n == S_LOW ? lo : hi, c.decimals) + c.unit;
      sendTelegram(String("⚠️ HydroSense: ") + c.name + (n == S_LOW ? " is TOO LOW: " : " is TOO HIGH: ") +
                   val + " (limit " + lim + ")");
    }
  } else if (n != S_OK && now - c.lastAlert > REMIND_EVERY_MS) {
    c.lastAlert = now;
    sendTelegram(String("⏰ HydroSense: ") + c.name + " is still out of range: " + val);
  }
}

void uploadReadings() {
  if (!Firebase.ready()) return;
  FirebaseJson json;
  if (ch[0].valid) json.set("temp", ch[0].value);
  if (ch[1].valid) json.set("ph",   ch[1].value);
  if (ch[2].valid) json.set("turb", ch[2].value);
  json.set("ts", (int)time(nullptr));
  if (!Firebase.RTDB.updateNode(&fbdo, "/hydrosense/readings", &json)) {
    Serial.println("Upload failed: " + fbdo.errorReason());
  }
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) { delay(400); Serial.print("."); }
  Serial.println(WiFi.status() == WL_CONNECTED ? "\nWiFi connected" : "\nWiFi failed (will retry)");
}

void setup() {
  Serial.begin(115200);
  delay(500);

  if (LED_PIN >= 0) { pinMode(LED_PIN, OUTPUT); digitalWrite(LED_PIN, LOW); }
  analogReadResolution(12);
  analogSetPinAttenuation(PH_PIN,  ADC_11db);
  analogSetPinAttenuation(LDR_PIN, ADC_11db);
  tempSensor.begin();

  loadThresholdsFromFlash();
  connectWiFi();
  configTime(0, 0, "pool.ntp.org", "time.google.com");

  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  auth.user.email = USER_EMAIL;
  auth.user.password = USER_PASSWORD;
  config.token_status_callback = tokenStatusCallback;
  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);

  sendTelegram("🟢 HydroSense is online");
}

void loop() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED && now - lastWifiTry > 10000) {
    lastWifiTry = now;
    WiFi.reconnect();
  }

  if (now - lastThresh >= THRESH_EVERY_MS) {
    lastThresh = now;
    fetchThresholds();
  }

  if (now - lastRead >= READ_EVERY_MS) {
    lastRead = now;

    float t = readTemperature();
    float p = readPH();
    float u = readTurbidity();
    ch[0].value = t; ch[0].valid = !isnan(t);
    ch[1].value = p; ch[1].valid = !isnan(p);
    ch[2].value = u; ch[2].valid = !isnan(u);

    Serial.printf("Temp %.1f C | pH %.2f | Turbidity %.0f\n", t, p, u);

    evaluate(ch[0], th.tempMin, th.tempMax);
    evaluate(ch[1], th.phMin,   th.phMax);
    evaluate(ch[2], -1000.0f,   th.turbMax);

    uploadReadings();
  }
}
