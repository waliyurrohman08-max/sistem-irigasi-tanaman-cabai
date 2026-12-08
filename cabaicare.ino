#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

// Forward declarations: fungsi dipakai sebelum definisinya.
bool beginHTTPS(HTTPClient &http, WiFiClientSecure &client, String url);
bool ensureAuthentication();
bool uploadPumpEvent(const String &eventId, bool state,
                     const String &reason, float moisture,
                     unsigned long durationSeconds);
void flushPumpEvent();
void pumpOn();
void pumpOff();
void controlPump();


// =================================================
// 1. WIFI
// =================================================

const char* WIFI_SSID = "Sambihmelleh";
const char* WIFI_PASSWORD = "5menit50k";

// =================================================
// 2. FIREBASE CLOUD
// =================================================

const char* API_KEY = "AIzaSyAcIiSXpGuhy-s7HZPd5eG5kOv7Ek54Jfc";
const char* PROJECT_ID = "cabaicare-smart-irrigation";

const char* DEVICE_EMAIL = "esp32-cabaicare-01@cabaicare.local";
const char* DEVICE_PASSWORD = "CabaicareWali122";

const char* DEVICE_ID = "cabaicare-01";

// =================================================
// 3. HARDWARE
// =================================================

#define SOIL_PIN 35
#define RELAY_PIN 26

#define RELAY_ON LOW
#define RELAY_OFF HIGH

const int ADC_DRY = 3250;
const int ADC_WET = 1138;

// =================================================
// 4. INTERVAL
// =================================================

const unsigned long SENSOR_INTERVAL = 1000;
const unsigned long SETTINGS_INTERVAL = 5000;
const unsigned long UPLOAD_INTERVAL = 10000;
const unsigned long WIFI_INTERVAL = 5000;

const unsigned long CONFIG_TIMEOUT = 30000;

// =================================================
// 5. FIREBASE URL
// =================================================

String authURL() {
  return "https://identitytoolkit.googleapis.com/v1/"
         "accounts:signInWithPassword?key=" +
         String(API_KEY);
}

String refreshURL() {
  return "https://securetoken.googleapis.com/v1/token?key=" +
         String(API_KEY);
}

String firestoreDocumentURL(
  String collection,
  String documentId
) {
  return "https://firestore.googleapis.com/v1/projects/" +
         String(PROJECT_ID) +
         "/databases/(default)/documents/" +
         collection + "/" + documentId;
}

String firestoreCommitURL() {
  return "https://firestore.googleapis.com/v1/projects/" +
         String(PROJECT_ID) +
         "/databases/(default)/documents:commit";
}

// =================================================
// 6. VARIABLES
// =================================================

String idToken = "";
String refreshToken = "";

float soilMoisture = 0;
float lowerThreshold = 35;
float upperThreshold = 65;

int rawADC = 0;

int64_t configVersion = 0;

String operatingMode = "automatic";

bool authReady = false;
bool configReady = false;
bool pumpState = false;

unsigned long tokenExpiry = 0;

unsigned long lastSensor = 0;
unsigned long lastSettings = 0;
unsigned long lastUpload = 0;
unsigned long lastWiFi = 0;
unsigned long lastConfigSuccess = 0;


// =================================================
// RIWAYAT PERUBAHAN STATUS POMPA
// =================================================

struct PumpEventRecord {
  String eventId;
  bool state;
  String reason;
  float moisture;
  unsigned long durationSeconds;
};

const uint8_t PUMP_EVENT_QUEUE_SIZE = 8;
PumpEventRecord pumpEventQueue[PUMP_EVENT_QUEUE_SIZE];
uint8_t pumpEventHead = 0;
uint8_t pumpEventTail = 0;
uint8_t pumpEventCount = 0;

unsigned long pumpOnStartedAt = 0;
String nextPumpReason = "state_change";

// =================================================
// 7. RELAY SAFETY + EVENT QUEUE
// =================================================

void enqueuePumpEvent(bool state, const String &reason,
                      float moisture, unsigned long durationSeconds) {
  if (pumpEventCount >= PUMP_EVENT_QUEUE_SIZE) {
    Serial.println("[PUMP EVENT] Antrean penuh, event tidak tersimpan.");
    return;
  }

  PumpEventRecord &event = pumpEventQueue[pumpEventTail];
  event.eventId = String(DEVICE_ID) + "_" +
                  String(millis()) + "_" +
                  String(random(100000, 999999));
  event.state = state;
  event.reason = reason;
  event.moisture = moisture;
  event.durationSeconds = durationSeconds;

  pumpEventTail = (pumpEventTail + 1) % PUMP_EVENT_QUEUE_SIZE;
  pumpEventCount++;

  Serial.print("[PUMP EVENT] Masuk antrean: ");
  Serial.println(state ? "ON" : "OFF");
}

void recordPumpTransition(bool newState, const String &reason) {

  // Pastikan kondisi fisik relay selalu sesuai dengan status.
  if (newState == pumpState) {
    digitalWrite(
      RELAY_PIN,
      newState ? RELAY_ON : RELAY_OFF
    );
    return;
  }

  unsigned long durationSeconds = 0;

  if (newState) {
    digitalWrite(RELAY_PIN, RELAY_ON);
    pumpState = true;
    pumpOnStartedAt = millis();
  } else {
    digitalWrite(RELAY_PIN, RELAY_OFF);
    pumpState = false;

    if (pumpOnStartedAt > 0) {
      durationSeconds = (millis() - pumpOnStartedAt) / 1000UL;
    }

    pumpOnStartedAt = 0;
  }

  enqueuePumpEvent(
    newState,
    reason,
    soilMoisture,
    durationSeconds
  );

  Serial.print("[POMPA] Status berubah menjadi ");
  Serial.println(newState ? "ON" : "OFF");

  Serial.print("[POMPA] Alasan: ");
  Serial.println(reason);
}
void pumpOff() {
  recordPumpTransition(false, nextPumpReason);
  nextPumpReason = "state_change";
}

void pumpOn() {
  recordPumpTransition(true, nextPumpReason);
  nextPumpReason = "state_change";
}

void controlPump() {
  if (WiFi.status() != WL_CONNECTED ||
      !configReady ||
      millis() - lastConfigSuccess > CONFIG_TIMEOUT ||
      !authReady) {
    nextPumpReason = "safety_connection_or_config_invalid";
    pumpOff();
    return;
  }

  if (operatingMode != "automatic") {
    nextPumpReason = "operating_mode_not_automatic";
    pumpOff();
    return;
  }

  if (soilMoisture <= lowerThreshold) {
    nextPumpReason = "soil_moisture_at_or_below_lower_threshold";
    pumpOn();
  } else if (soilMoisture >= upperThreshold) {
    nextPumpReason = "soil_moisture_at_or_above_upper_threshold";
    pumpOff();
  }
  // Di antara ambang bawah dan atas, status pompa dipertahankan (histeresis).
}

// =================================================
// 8. WIFI
// =================================================

void connectWiFi() {

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.println();
  Serial.println("[WIFI] Menghubungkan...");

  unsigned long start = millis();

  while (WiFi.status() != WL_CONNECTED &&
         millis() - start < 20000) {

    pumpOff();

    delay(500);
    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {

    Serial.println("[WIFI] BERHASIL");

    Serial.print("IP: ");
    Serial.println(WiFi.localIP());

  } else {

    Serial.println("[WIFI] GAGAL");
  }
}

void checkWiFi() {

  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  Serial.println("[WIFI] Koneksi terputus");

  pumpOff();

  authReady = false;
  configReady = false;

  idToken = "";
  refreshToken = "";

  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

// =================================================
// 9. HTTPS HELPER
// =================================================

bool beginHTTPS(
  HTTPClient &http,
  WiFiClientSecure &client,
  String url
) {

  client.setInsecure();

  return http.begin(client, url);
}

// =================================================
// 10. FIREBASE LOGIN
// =================================================

bool loginFirebase() {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  Serial.println("[AUTH] Login Cloud...");

  WiFiClientSecure client;
  HTTPClient http;

  if (!beginHTTPS(http, client, authURL())) {
    return false;
  }

  http.setTimeout(15000);

  http.addHeader(
    "Content-Type",
    "application/json"
  );

  DynamicJsonDocument requestDoc(512);

  requestDoc["email"] = DEVICE_EMAIL;
  requestDoc["password"] = DEVICE_PASSWORD;
  requestDoc["returnSecureToken"] = true;

  String body;

  serializeJson(requestDoc, body);

  int code = http.POST(body);

  bool success = false;

  if (code == 200) {

    DynamicJsonDocument responseDoc(4096);

    DeserializationError error =
      deserializeJson(responseDoc, http.getString());

    if (!error) {

      idToken = responseDoc["idToken"] | "";
      refreshToken = responseDoc["refreshToken"] | "";

      int expiresIn =
        responseDoc["expiresIn"] | 3600;

      Serial.println("[AUTH] LOGIN BERHASIL");

      Serial.print("[AUTH] UID: ");
      Serial.println(responseDoc["localId"] | "");

      Serial.print("[AUTH] EMAIL: ");
      Serial.println(responseDoc["email"] | "");

      if (idToken.length() > 0 &&
          refreshToken.length() > 0) {

        tokenExpiry =
          millis() + ((unsigned long)expiresIn * 1000UL);

        authReady = true;

        success = true;
      }
    }

  } else {

    Serial.print("[AUTH] HTTP: ");
    Serial.println(code);

    Serial.println(http.getString());
  }

  http.end();

  return success;
}

// =================================================
// 11. REFRESH TOKEN
// =================================================

bool refreshFirebaseToken() {

  if (refreshToken.length() == 0) {
    return loginFirebase();
  }

  Serial.println("[AUTH] Refresh token...");

  WiFiClientSecure client;
  HTTPClient http;

  if (!beginHTTPS(http, client, refreshURL())) {
    return false;
  }

  http.setTimeout(15000);

  http.addHeader(
    "Content-Type",
    "application/x-www-form-urlencoded"
  );

  String body =
    "grant_type=refresh_token&refresh_token=" +
    refreshToken;

  int code = http.POST(body);

  bool success = false;

  if (code == 200) {

    DynamicJsonDocument responseDoc(4096);

    DeserializationError error =
      deserializeJson(responseDoc, http.getString());

    if (!error) {

      String newToken =
        responseDoc["id_token"] | "";

      String newRefresh =
        responseDoc["refresh_token"] | "";

      int expiresIn =
        responseDoc["expires_in"] | 3600;

      if (newToken.length() > 0) {

        idToken = newToken;

        if (newRefresh.length() > 0) {
          refreshToken = newRefresh;
        }

        tokenExpiry =
          millis() + ((unsigned long)expiresIn * 1000UL);

        authReady = true;
        success = true;

        Serial.println("[AUTH] REFRESH BERHASIL");
      }
    }

  } else {

    Serial.print("[AUTH] Refresh gagal: ");
    Serial.println(code);

    Serial.println(http.getString());
  }

  http.end();

  if (!success) {

    authReady = false;
    idToken = "";
    refreshToken = "";

    return loginFirebase();
  }

  return success;
}

// =================================================
// 12. AUTH CHECK
// =================================================

bool ensureAuthentication() {

  if (!authReady ||
      idToken.length() == 0) {

    return loginFirebase();
  }

  if ((long)(millis() - tokenExpiry) >= 0) {

    return refreshFirebaseToken();
  }

  return true;
}
// =================================================
// 13. FIRESTORE NUMBER PARSER
// =================================================

bool readNumber(
  JsonObject fields,
  const char* name,
  double &result
) {

  if (!fields.containsKey(name)) {
    return false;
  }

  JsonObject value = fields[name];

  if (value.containsKey("doubleValue")) {
    result = value["doubleValue"].as<double>();
    return true;
  }

  if (value.containsKey("integerValue")) {

    const char* numberText =
      value["integerValue"].as<const char*>();

    if (numberText == nullptr) {
      return false;
    }

    result = atof(numberText);
    return true;
  }

  return false;
}

bool readVersion(
  JsonObject fields,
  int64_t &result
) {

  if (!fields.containsKey("version")) {
    return false;
  }

  JsonObject value = fields["version"];

  if (!value.containsKey("integerValue")) {
    return false;
  }

  const char* textValue =
    value["integerValue"].as<const char*>();

  if (textValue == nullptr) {
    return false;
  }

  result = strtoll(textValue, nullptr, 10);

  return result > 0;
}

// =================================================
// 14. READ CLOUD SETTINGS
// =================================================

bool readSettings() {

  if (!ensureAuthentication()) {
    return false;
  }

  WiFiClientSecure client;
  HTTPClient http;

  String url =
    firestoreDocumentURL("settings", DEVICE_ID);

  if (!beginHTTPS(http, client, url)) {
    return false;
  }

  http.setTimeout(15000);

  http.addHeader(
    "Authorization",
    "Bearer " + idToken
  );

  int code = http.GET();

  if (code != 200) {

    Serial.print("[SETTINGS] HTTP: ");
    Serial.println(code);

    Serial.println(http.getString());

    http.end();
    return false;
  }

  String response = http.getString();

  http.end();

  DynamicJsonDocument doc(4096);

  DeserializationError error =
    deserializeJson(doc, response);

  if (error) {

    Serial.println("[SETTINGS] JSON error");
    return false;
  }

  JsonObject fields = doc["fields"];

  double newLower;
  double newUpper;

  int64_t newVersion;

  String deviceId =
    fields["deviceId"]["stringValue"] | "";

  String newMode =
    fields["mode"]["stringValue"] | "";

  if (deviceId != DEVICE_ID ||
      !readNumber(fields, "lowerThreshold", newLower) ||
      !readNumber(fields, "upperThreshold", newUpper) ||
      !readVersion(fields, newVersion)) {

    Serial.println("[SETTINGS] Data tidak valid");
    return false;
  }

  if (newLower < 0 ||
      newUpper > 100 ||
      newLower >= newUpper ||
      (newMode != "automatic" &&
       newMode != "manual")) {

    Serial.println("[SETTINGS] Nilai tidak valid");
    return false;
  }

  lowerThreshold = newLower;
  upperThreshold = newUpper;

  operatingMode = newMode;
  configVersion = newVersion;

  configReady = true;

  lastConfigSuccess = millis();

  Serial.println();
  Serial.println("===== CLOUD SETTINGS =====");

  Serial.print("Lower: ");
  Serial.println(lowerThreshold);

  Serial.print("Upper: ");
  Serial.println(upperThreshold);

  Serial.print("Mode: ");
  Serial.println(operatingMode);

  Serial.print("Version: ");
  Serial.println((long long)configVersion);

  Serial.println("[SETTINGS] BERHASIL");

  return true;
}

// =================================================
// 15. SENSOR
// =================================================

float calculateMoisture(int adc) {

  float value =
    ((float)ADC_DRY - adc) * 100.0 /
    ((float)ADC_DRY - ADC_WET);

  return constrain(value, 0.0, 100.0);
}

void readSensor() {

  rawADC = analogRead(SOIL_PIN);

  soilMoisture = calculateMoisture(rawADC);

  Serial.println();
  Serial.println("===== CABAICARE =====");

  Serial.print("ADC: ");
  Serial.println(rawADC);

  Serial.print("Moisture: ");
  Serial.print(soilMoisture, 1);
  Serial.println("%");

  Serial.print("Lower: ");
  Serial.println(lowerThreshold);

  Serial.print("Upper: ");
  Serial.println(upperThreshold);

  Serial.print("Mode: ");
  Serial.println(operatingMode);

  Serial.print("Pump: ");
  Serial.println(pumpState ? "ON" : "OFF");

  Serial.println("=====================");
}

// =================================================
// 16. FIRESTORE FIELD HELPERS
// =================================================

void addStringField(
  JsonObject fields,
  const char* name,
  const char* value
) {

  fields[name]["stringValue"] = value;
}

void addBoolField(
  JsonObject fields,
  const char* name,
  bool value
) {

  fields[name]["booleanValue"] = value;
}

void addIntegerField(
  JsonObject fields,
  const char* name,
  int64_t value
) {

  fields[name]["integerValue"] =
    String((long long)value);
}
// =================================================
// 16A. UPLOAD RIWAYAT POMPA KE FIRESTORE
// =================================================

bool uploadPumpEvent(const String &eventId, bool state,
                     const String &reason, float moisture,
                     unsigned long durationSeconds) {
  if (WiFi.status() != WL_CONNECTED || !ensureAuthentication()) {
    return false;
  }

  String documentPath =
    "projects/" + String(PROJECT_ID) +
    "/databases/(default)/documents/pump_events/" + eventId;

  DynamicJsonDocument eventDoc(2048);
  JsonArray writes = eventDoc.createNestedArray("writes");
  JsonObject write = writes.createNestedObject();
  JsonObject update = write.createNestedObject("update");

  update["name"] = documentPath;

  JsonObject fields = update.createNestedObject("fields");

  addStringField(fields, "eventId", eventId.c_str());
  addStringField(fields, "deviceId", DEVICE_ID);
  addStringField(fields, "state", state ? "ON" : "OFF");
  addStringField(fields, "reason", reason.c_str());

  fields["moistureAtSwitch"]["doubleValue"] = moisture;

  if (!state) {
    fields["durationSeconds"]["integerValue"] =
      String(durationSeconds);
  }

  JsonArray transforms = write.createNestedArray("updateTransforms");
  JsonObject createdAt = transforms.createNestedObject();
  createdAt["fieldPath"] = "createdAt";
  createdAt["setToServerValue"] = "REQUEST_TIME";

  String body;
  serializeJson(eventDoc, body);

  WiFiClientSecure client;
  HTTPClient http;

  if (!beginHTTPS(http, client, firestoreCommitURL())) {
    Serial.println("[PUMP EVENT] HTTPS gagal dimulai");
    return false;
  }

  http.setTimeout(20000);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + idToken);

  int code = http.POST(body);

  Serial.print("[PUMP EVENT] HTTP: ");
  Serial.println(code);

  bool success = (code == 200);

  if (success) {
    Serial.println("[PUMP EVENT] BERHASIL disimpan");
  } else {
    Serial.println("[PUMP EVENT] GAGAL disimpan");
    Serial.println(http.getString());
  }

  http.end();
  return success;
}

void flushPumpEvent() {
  if (pumpEventCount == 0 ||
      WiFi.status() != WL_CONNECTED ||
      !authReady) {
    return;
  }

  PumpEventRecord &event = pumpEventQueue[pumpEventHead];

  if (uploadPumpEvent(event.eventId,
                      event.state,
                      event.reason,
                      event.moisture,
                      event.durationSeconds)) {
    pumpEventHead = (pumpEventHead + 1) % PUMP_EVENT_QUEUE_SIZE;
    pumpEventCount--;
  }
}

// =================================================
// 17. UPLOAD SENSOR + DEVICE
// =================================================

bool uploadFirestore() {

  if (WiFi.status() != WL_CONNECTED ||
      !configReady ||
      millis() - lastConfigSuccess > CONFIG_TIMEOUT) {

    Serial.println("[UPLOAD] Settings tidak valid");

    pumpOff();
    return false;
  }

  if (!ensureAuthentication()) {

    Serial.println("[UPLOAD] Authentication gagal");

    pumpOff();
    return false;
  }

  // ===============================================
  // 1. UPLOAD SENSOR READINGS
  // ===============================================

  String readingId =
    String(DEVICE_ID) + "_" +
    String(millis()) + "_" +
    String(random(100000, 999999));

  String sensorPath =
    "projects/" + String(PROJECT_ID) +
    "/databases/(default)/documents/sensor_readings/" +
    readingId;

  DynamicJsonDocument sensorDoc(2048);

  JsonArray sensorWrites =
    sensorDoc.createNestedArray("writes");

  JsonObject sensorWrite =
    sensorWrites.createNestedObject();

  JsonObject sensorUpdate =
    sensorWrite.createNestedObject("update");

  sensorUpdate["name"] = sensorPath;

  JsonObject sensorFields =
    sensorUpdate.createNestedObject("fields");

  addStringField(
    sensorFields,
    "deviceId",
    DEVICE_ID
  );

  sensorFields["soilMoisture"]["doubleValue"] =
    soilMoisture;

  sensorFields["rawAdc"]["integerValue"] =
    String(rawADC);

  addBoolField(
    sensorFields,
    "pumpState",
    pumpState
  );

  JsonArray sensorTransforms =
    sensorWrite.createNestedArray("updateTransforms");

  JsonObject sensorTimestamp =
    sensorTransforms.createNestedObject();

  sensorTimestamp["fieldPath"] = "createdAt";

  sensorTimestamp["setToServerValue"] =
    "REQUEST_TIME";

  String sensorBody;

  serializeJson(sensorDoc, sensorBody);

  WiFiClientSecure sensorClient;
  HTTPClient sensorHttp;

  bool sensorSuccess = false;

  if (beginHTTPS(
        sensorHttp,
        sensorClient,
        firestoreCommitURL()
      )) {

    sensorHttp.setTimeout(20000);

    sensorHttp.addHeader(
      "Content-Type",
      "application/json"
    );

    sensorHttp.addHeader(
      "Authorization",
      "Bearer " + idToken
    );

    int sensorCode = sensorHttp.POST(sensorBody);

    Serial.println();
    Serial.println("===== SENSOR UPLOAD =====");

    Serial.print("HTTP: ");
    Serial.println(sensorCode);

    if (sensorCode == 200) {

      Serial.println("[SENSOR] BERHASIL");
      sensorSuccess = true;

    } else {

      Serial.println("[SENSOR] GAGAL");
      Serial.println(sensorHttp.getString());
    }

    sensorHttp.end();

  } else {

    Serial.println("[SENSOR] HTTPS gagal dimulai");
  }

  if (!sensorSuccess) {

    pumpOff();
    return false;
  }

  // ===============================================
  // 2. UPDATE DEVICE STATUS
  // ===============================================

  String devicePath =
    "projects/" + String(PROJECT_ID) +
    "/databases/(default)/documents/devices/" +
    String(DEVICE_ID);

  DynamicJsonDocument deviceDoc(4096);

  JsonArray deviceWrites =
    deviceDoc.createNestedArray("writes");

  JsonObject deviceWrite =
    deviceWrites.createNestedObject();

  JsonObject deviceUpdate =
    deviceWrite.createNestedObject("update");

  deviceUpdate["name"] = devicePath;

  JsonObject deviceFields =
    deviceUpdate.createNestedObject("fields");

  addStringField(
    deviceFields,
    "deviceId",
    DEVICE_ID
  );

  addStringField(
    deviceFields,
    "name",
    "Cabaicare ESP32 Device 01"
  );

  addStringField(
    deviceFields,
    "connectionStatus",
    "online"
  );

  addStringField(
    deviceFields,
    "status",
    "online"
  );

  addBoolField(
    deviceFields,
    "pumpState",
    pumpState
  );

  addBoolField(
    deviceFields,
    "isArmed",
    false
  );

  addStringField(
    deviceFields,
    "operatingMode",
    operatingMode.c_str()
  );

  addIntegerField(
    deviceFields,
    "configVersion",
    configVersion
  );

  addStringField(
    deviceFields,
    "ipAddress",
    WiFi.localIP().toString().c_str()
  );

  deviceFields["rssi"]["integerValue"] =
    String(WiFi.RSSI());

  deviceFields["uptimeSeconds"]["integerValue"] =
    String(millis() / 1000);

  // UPDATE MASK
  JsonObject updateMask =
    deviceWrite.createNestedObject("updateMask");

  JsonArray paths =
    updateMask.createNestedArray("fieldPaths");

  const char* allowed[] = {
    "deviceId",
    "name",
    "connectionStatus",
    "status",
    "pumpState",
    "isArmed",
    "operatingMode",
    "configVersion",
    "ipAddress",
    "rssi",
    "uptimeSeconds"
  };

  for (const char* field : allowed) {
    paths.add(field);
  }

  // SERVER TIMESTAMP LASTSEEN
  JsonArray deviceTransforms =
    deviceWrite.createNestedArray("updateTransforms");

  JsonObject lastSeen =
    deviceTransforms.createNestedObject();

  lastSeen["fieldPath"] = "lastSeen";

  lastSeen["setToServerValue"] =
    "REQUEST_TIME";

  String deviceBody;

  serializeJson(deviceDoc, deviceBody);

  WiFiClientSecure deviceClient;
  HTTPClient deviceHttp;

  bool deviceSuccess = false;

  if (beginHTTPS(
        deviceHttp,
        deviceClient,
        firestoreCommitURL()
      )) {

    deviceHttp.setTimeout(20000);

    deviceHttp.addHeader(
      "Content-Type",
      "application/json"
    );

    deviceHttp.addHeader(
      "Authorization",
      "Bearer " + idToken
    );

    int deviceCode = deviceHttp.POST(deviceBody);

    Serial.println();
    Serial.println("===== DEVICE UPDATE =====");

    Serial.print("HTTP: ");
    Serial.println(deviceCode);

    if (deviceCode == 200) {

      Serial.println("[DEVICE] BERHASIL");
      deviceSuccess = true;

    } else {

      Serial.println("[DEVICE] GAGAL");
      Serial.println(deviceHttp.getString());
    }

    deviceHttp.end();

  } else {

    Serial.println("[DEVICE] HTTPS gagal dimulai");
  }

  Serial.println();
  Serial.println("===== HASIL UPLOAD =====");

  if (sensorSuccess && deviceSuccess) {

    Serial.println("[UPLOAD] SEMUA BERHASIL");

  } else {

    Serial.println("[UPLOAD] ADA YANG GAGAL");
  }

  Serial.println("========================");
  Serial.print("[PUMP EVENT] Antrean tersisa: ");
  Serial.println(pumpEventCount);

  return sensorSuccess && deviceSuccess;
}
// =================================================
// 18. SETUP
// =================================================

void setup() {

  Serial.begin(115200);

  delay(1000);

  // RELAY SAFETY
  pinMode(RELAY_PIN, OUTPUT);

  pumpOff();

  pinMode(SOIL_PIN, INPUT);

  analogReadResolution(12);

  randomSeed(micros());

  Serial.println();
  Serial.println("==============================");
  Serial.println(" CABAICARE FIREBASE CLOUD");
  Serial.println(" TWO THRESHOLD CONTROL + FIRESTORE HISTORY");
  Serial.println("==============================");

  connectWiFi();

  if (WiFi.status() == WL_CONNECTED) {
    loginFirebase();
  }

  lastSettings =
    millis() - SETTINGS_INTERVAL;

  lastUpload =
    millis() - UPLOAD_INTERVAL;
}

// =================================================
// 19. LOOP
// =================================================

void loop() {

  unsigned long now = millis();

  // Kirim antrean riwayat perubahan pompa jika koneksi tersedia.
  flushPumpEvent();

  // WIFI
  if (now - lastWiFi >= WIFI_INTERVAL) {

    lastWiFi = now;

    checkWiFi();
  }

  // SENSOR
  if (now - lastSensor >= SENSOR_INTERVAL) {

    lastSensor = now;

    readSensor();
    controlPump();
  }

  // SETTINGS
  if (now - lastSettings >= SETTINGS_INTERVAL) {

    lastSettings = now;

    if (WiFi.status() == WL_CONNECTED) {

      if (!readSettings()) {
        nextPumpReason = "settings_read_failed";
        pumpOff();
      }

      controlPump();
    }
  }

  // UPLOAD
  if (now - lastUpload >= UPLOAD_INTERVAL) {

    lastUpload = now;

    uploadFirestore();
  }

  // FAIL-SAFE
  if (WiFi.status() != WL_CONNECTED ||
      !configReady ||
      millis() - lastConfigSuccess > CONFIG_TIMEOUT) {

    pumpOff();
  }
}