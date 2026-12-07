/*
 * LabGate ESP32 Firmware (MQTT Mode - Terintegrasi dengan Local Edge Gateway)
 * Hardware: ESP32 + MFRC522 RFID + LCD 16x2 I2C + Relay Solenoid + Buzzer + LED Hijau/Merah
 * Protokol: MQTT (broker.hivemq.com:1883) -> Subscribe: labgate/lab-01/cmd | Publish: labgate/lab-01/scan & /status
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <SPI.h>
#include <MFRC522.h>

// ==========================================
// KONFIGURASI WIFI & BROKER MQTT
// ==========================================
const char* WIFI_SSID   = "Wokwi-GUEST";
const char* WIFI_PASS   = "";

const char* MQTT_SERVER = "broker.hivemq.com";
const int   MQTT_PORT   = 1883;
const char* TOPIC_ROOT  = "labgate/lab-01";
const char* ROOM_CODE   = "lab-01";

// ==========================================
// PIN PERANGKAT KERAS (ESP32 8-PIN WOKWI)
// ==========================================
#define SS_PIN        5
#define RST_PIN       22
#define RELAY_PIN     26
#define BUZZER_PIN    2
#define LED_GREEN     15
#define LED_RED       4

// Objek Perangkat Keras & Klien Jaringan
LiquidCrystal_I2C lcd(0x27, 16, 2);
MFRC522 rfc(SS_PIN, RST_PIN);
WiFiClient espClient;
PubSubClient mqttClient(espClient);

// ==========================================
// STATE MACHINE & COUNTER
// ==========================================
enum DoorState {
  STATE_IDLE,
  STATE_WAITING_RESPONSE,
  STATE_DOOR_OPEN,
  STATE_DENIED
};

DoorState currentState = STATE_IDLE;
unsigned long currentSeq = 0;
unsigned long stateTimer = 0;
unsigned long holdDuration = 5000;
unsigned long lastStatusPublish = 0;
unsigned long lastMqttReconnectAttempt = 0;
unsigned long lastWifiRetryTime = 0;

// ==========================================
// FUNGSI KONTROL LCD, RELAY, LED & BUZZER
// ==========================================
void setLcdIdle() {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("LabGate: ");
  lcd.print(ROOM_CODE);
  lcd.setCursor(0, 1);
  lcd.print("Tempelkan KTM...");

  digitalWrite(RELAY_PIN, LOW); // Solenoid terkunci
  digitalWrite(LED_GREEN, LOW);
  digitalWrite(LED_RED, LOW);
}

void openDoor(const char* displayName, unsigned long durationMs) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("AKSES DITERIMA");
  lcd.setCursor(0, 1);

  char truncated[17];
  strncpy(truncated, displayName, 16);
  truncated[16] = '\0';
  lcd.print(truncated);

  digitalWrite(RELAY_PIN, HIGH); // Buka kunci solenoid
  digitalWrite(LED_GREEN, HIGH);
  digitalWrite(LED_RED, LOW);

  // Nada sukses: 2 beep pendek
  tone(BUZZER_PIN, 2000, 120);
  delay(150);
  tone(BUZZER_PIN, 2500, 150);

  holdDuration = durationMs;
  currentState = STATE_DOOR_OPEN;
  stateTimer = millis();
}

void denyDoor(const char* reason) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("AKSES DITOLAK");
  lcd.setCursor(0, 1);

  char truncated[17];
  strncpy(truncated, reason, 16);
  truncated[16] = '\0';
  lcd.print(truncated);

  digitalWrite(RELAY_PIN, LOW);
  digitalWrite(LED_GREEN, LOW);
  digitalWrite(LED_RED, HIGH);

  // Nada tolak: 1 beep panjang
  tone(BUZZER_PIN, 800, 600);

  currentState = STATE_DENIED;
  stateTimer = millis();
}

// ==========================================
// KOMUNIKASI MQTT (PUBLISH & SUBSCRIBE)
// ==========================================
void publishStatus(const char* statusStr) {
  if (!mqttClient.connected()) return;

  StaticJsonDocument<128> doc;
  doc["room"] = ROOM_CODE;
  doc["status"] = statusStr;
  doc["uptime"] = millis() / 1000;

  char buffer[128];
  serializeJson(doc, buffer);

  String statusTopic = String(TOPIC_ROOT) + "/status";
  mqttClient.publish(statusTopic.c_str(), buffer);
  Serial.println("[MQTT PUBLISH] " + statusTopic + " -> " + String(buffer));
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  char message[256];
  if (length >= sizeof(message)) {
    length = sizeof(message) - 1;
  }
  memcpy(message, payload, length);
  message[length] = '\0';

  Serial.println("[MQTT CMD] " + String(topic) + " -> " + String(message));

  StaticJsonDocument<256> doc;
  DeserializationError err = deserializeJson(doc, message);
  if (err) {
    Serial.println("[MQTT ERROR] Gagal parse JSON perintah");
    return;
  }

  unsigned long msgSeq = doc["seq"] | 0;
  const char* action = doc["action"] | "";

  // 1. Cocokkan balasan terhadap currentSeq saat menunggu respon Gateway
  bool isMatchingSeq = (currentState == STATE_WAITING_RESPONSE && msgSeq == currentSeq);
  // 2. Kontrak Remote Unlock / Kiosk QR / Manual PIN (seq == 0 diterima saat state IDLE)
  bool isRemoteUnlock = (currentState == STATE_IDLE && msgSeq == 0 && strcmp(action, "open") == 0);

  if (isMatchingSeq || isRemoteUnlock) {
    if (strcmp(action, "open") == 0) {
      const char* userName = doc["name"] | "Mahasiswa";
      unsigned long ms = doc["holdMs"] | 5000;
      openDoor(userName, ms);
    } else if (strcmp(action, "deny") == 0) {
      const char* reason = doc["reason"] | "Ditolak Gate";
      denyDoor(reason);
    }
  }
}

void triggerRfidScan(String uidStr) {
  uidStr.trim();
  uidStr.toLowerCase();
  if (uidStr.length() == 0) return;

  if (WiFi.status() != WL_CONNECTED || !mqttClient.connected()) {
    Serial.println("[ERROR] WiFi/MQTT belum terhubung ke Local Gateway.");
    denyDoor("MQTT Offline");
    return;
  }

  currentSeq++;

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Memverifikasi...");
  lcd.setCursor(0, 1);
  lcd.print("UID: " + uidStr);

  StaticJsonDocument<160> doc;
  doc["seq"] = currentSeq;
  doc["room"] = ROOM_CODE;
  doc["method"] = "rfid";
  doc["uid"] = uidStr;

  char buffer[160];
  serializeJson(doc, buffer);

  String scanTopic = String(TOPIC_ROOT) + "/scan";
  bool ok = mqttClient.publish(scanTopic.c_str(), buffer);

  if (ok) {
    Serial.println("[MQTT PUBLISH] " + scanTopic + " -> " + String(buffer));
    currentState = STATE_WAITING_RESPONSE;
    stateTimer = millis();
  } else {
    Serial.println("[MQTT ERROR] Gagal publish scan ke broker");
    denyDoor("Gagal Kirim");
  }
}

// ==========================================
// KONEKSI WIFI & RECONNECT MQTT
// ==========================================
void setupWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true);
  delay(100);
  WiFi.begin(WIFI_SSID, WIFI_PASS, 6);

  Serial.print("Menghubungkan ke WiFi");
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 40) {
    delay(250);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi Terhubung! IP: " + WiFi.localIP().toString());
  } else {
    Serial.println("\n[INFO] WiFi belum terhubung, akan dicoba ulang otomatis.");
  }
}

bool tryConnectMqtt() {
  if (WiFi.status() != WL_CONNECTED) return false;

  String clientId = "ESP32Gate-" + String(ROOM_CODE) + "-" + String(random(0xffff), HEX);
  Serial.print("[MQTT] Menghubungkan ke " + String(MQTT_SERVER) + ":" + String(MQTT_PORT) + "... ");

  if (mqttClient.connect(clientId.c_str())) {
    Serial.println("TERHUBUNG!");
    String cmdTopic = String(TOPIC_ROOT) + "/cmd";
    mqttClient.subscribe(cmdTopic.c_str());
    Serial.println("[MQTT] Subscribe topik: " + cmdTopic);
    publishStatus("online");
    lastStatusPublish = millis();
    return true;
  } else {
    Serial.println("GAGAL (rc=" + String(mqttClient.state()) + ")");
    return false;
  }
}

// ==========================================
// PEMBACAAN HARDWARE RFID & SERIAL TEST
// ==========================================
void checkRfidHardware() {
  if (rfc.PICC_IsNewCardPresent() && rfc.PICC_ReadCardSerial()) {
    String uidStr = "";
    for (byte i = 0; i < rfc.uid.size; i++) {
      if (rfc.uid.uidByte[i] < 0x10) uidStr += "0";
      uidStr += String(rfc.uid.uidByte[i], HEX);
    }
    uidStr.toLowerCase();

    rfc.PICC_HaltA();
    rfc.PCD_StopCrypto1();

    Serial.println("[RFID] Kartu Terdeteksi: " + uidStr);
    triggerRfidScan(uidStr);
  }
}

void checkSerialInputs() {
  if (Serial.available() > 0) {
    String input = Serial.readStringUntil('\n');
    input.trim();
    if (input.length() > 0) {
      if (input == "isya" || input == "tap" || input == "ktm") {
        triggerRfidScan("01020304");
      } else if (input == "malvin") {
        triggerRfidScan("11223344");
      } else if (input == "bintang") {
        triggerRfidScan("55667788");
      } else {
        triggerRfidScan(input);
      }
    }
  }
}

// ==========================================
// SETUP & LOOP UTAMA
// ==========================================
void setup() {
  Serial.begin(115200);

  pinMode(RELAY_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_GREEN, OUTPUT);
  pinMode(LED_RED, OUTPUT);

  digitalWrite(RELAY_PIN, LOW);
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(LED_GREEN, LOW);
  digitalWrite(LED_RED, LOW);

  Wire.begin();
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("LabGate Booting");
  lcd.setCursor(0, 1);
  lcd.print("Init MQTT...");

  SPI.begin();
  rfc.PCD_Init();

  setupWiFi();
  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  tryConnectMqtt();

  setLcdIdle();

  Serial.println("\n================================================");
  Serial.println("     LABGATE ESP32 MQTT GATEWAY MODE READY      ");
  Serial.println("================================================");
  Serial.println("Broker MQTT : " + String(MQTT_SERVER) + ":" + String(MQTT_PORT));
  Serial.println("Room / Topic: " + String(ROOM_CODE) + " (" + String(TOPIC_ROOT) + ")");
  Serial.println("Serial Test : ketik isya (01020304), malvin (11223344), bintang (55667788)\n");
}

void loop() {
  unsigned long now = millis();

  // Auto-reconnect WiFi non-blocking
  if (WiFi.status() != WL_CONNECTED && (now - lastWifiRetryTime > 10000)) {
    lastWifiRetryTime = now;
    Serial.println("[WIFI] Mencoba menghubungkan ulang ke " + String(WIFI_SSID) + "...");
    WiFi.begin(WIFI_SSID, WIFI_PASS, 6);
  }

  // Kelola koneksi MQTT & heartbeat status berkala (30 detik)
  if (WiFi.status() == WL_CONNECTED) {
    if (!mqttClient.connected()) {
      if (now - lastMqttReconnectAttempt > 5000) {
        lastMqttReconnectAttempt = now;
        tryConnectMqtt();
      }
    } else {
      mqttClient.loop();
      if (now - lastStatusPublish > 30000) {
        lastStatusPublish = now;
        publishStatus("online");
      }
    }
  }

  // State Machine Pintu Laboratorium
  switch (currentState) {
    case STATE_IDLE:
      checkRfidHardware();
      checkSerialInputs();
      break;

    case STATE_WAITING_RESPONSE:
      if (now - stateTimer > 4000) {
        Serial.println("[TIMEOUT] Tidak ada respon dari Local Gateway (labgate/lab-01/cmd).");
        denyDoor("Gate Timeout");
      }
      break;

    case STATE_DOOR_OPEN:
      if (now - stateTimer >= holdDuration) {
        digitalWrite(RELAY_PIN, LOW);
        setLcdIdle();
        currentState = STATE_IDLE;
      }
      break;

    case STATE_DENIED:
      if (now - stateTimer >= 2500) {
        setLcdIdle();
        currentState = STATE_IDLE;
      }
      break;
  }

  delay(20);
}
