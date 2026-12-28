#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <HTTPUpdate.h>
#include <ModbusMaster.h>
#include <BH1750.h>
#include <DHT.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include "time.h"
#include <esp_task_wdt.h>
#include <esp_now.h>
#include <esp_arduino_version.h>
#include <esp_wifi.h>

#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// --- PENGATURAN SKENARIO MENIT ---
const int INTERVAL_MENIT = 5;

// ==========================================
// ⏱️ VARIABEL INTERVAL JAM OPERASIONAL ALAT
// ==========================================
const int START_HOUR = 7;
const int END_HOUR   = 17;

// --- KONFIGURASI WIFI & SERVER ---
const char* ssid     = "Agrinergy.ITK";
const char* password = "K@mpusM3rdeka!";
const String serverURL = "http://agrienergy.id/api/create.php";

// URL Firebase Realtime Database Logger
const String fbBaseURL = "https://synchronous-buck-converter-iot-default-rtdb.asia-southeast1.firebasedatabase.app/";

// ==========================================
// 📡 KONFIGURASI ESP-NOW (PAKET ENV KE ESP MDP/RBC)
// ==========================================
// uint8_t receiverAddress[] = {0x1C, 0xC3, 0xAB, 0xD2, 0x97, 0x14}; // MAC ESP Sebelah
uint8_t receiverAddress[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}; // MAC ESP Sebelah

// Struktur 28-byte (Sinkron dengan codeMDP_pzem9)
typedef struct struct_message_env {
  float teganganPV;   // v7 (Tegangan 7 Panel)
  float arusPV;       // c (Arus sampel logger)
  float dayaPV;       // p7 (Daya sampel 7 panel logger)
  float iradiasi;     // W/m2 dari BH1750
  float suhuPanel;    // °C dari DS18B20 Panel
  float suhuUdara;    // °C dari DHT22
  float kelembapan;   // % dari DHT22
} struct_message_env;

struct_message_env dataEnv;
esp_now_peer_info_t peerInfo;
bool espNowSiap = false;
int wifiChannel = 0;

// --- KONFIGURASI WAKTU (NTP MULTI-SERVER AGAR ANTI GAGAL SYNC) ---
const char* ntpServer1 = "pool.ntp.org";
const char* ntpServer2 = "id.pool.ntp.org";
const char* ntpServer3 = "time.google.com";
const long gmtOffset_sec = 28800; // WITA (GMT+8)
const int daylightOffset_sec = 0;

// --- KONFIGURASI PIN ---
#define DHTPIN 5
#define DHTTYPE DHT22
#define DS18B20_PIN 14
#define RELAY_PIN 2
#define RX2_PIN 16
#define TX2_PIN 17

// --- OBJEK ---
ModbusMaster pzem;
HardwareSerial pzemSerial(2);
BH1750 lightMeter;
DHT dht(DHTPIN, DHTTYPE);
LiquidCrystal_I2C lcd(0x27, 16, 2);
OneWire oneWire(DS18B20_PIN);
DallasTemperature ds18b20(&oneWire);

// --- VARIABEL GLOBAL ---
float v = 0, v7 = 0, c = 0, p = 0, p7 = 0;
float lux = 0, irradiance = 0;
float temp_udara = 0, hum = 0, temp_sel = 0;

// 🔥 VARIABEL REKOR TERTINGGI (PEAK-HOLD)
float arusTertinggi = 0.0;
float daya2PanelTertinggi = 0.0;
float daya7PanelTertinggi = 0.0;

// 🛡️ COUNTER ANTI-FREEZE DHT22
int dhtErrorCounter = 0;

int menitTerakhirEksekusi = -1;
int menitTerakhirEspNow = -1;

unsigned long lastLCDMillis = 0;
unsigned long lastSensingMillis = 0;
unsigned long waktuLamaCekOTA = 0;
int slideHalaman = 0;
int sensorPhase = 0;

int detikTerakhirKirimSiklus = -1; 
unsigned long antiStuckWireMillis = 0;

// CALLBACK STATUS KIRIM ESP-NOW
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void OnDataSent(const wifi_tx_info_t *tx_info, esp_now_send_status_t status) {
#else
void OnDataSent(const uint8_t *mac_addr, esp_now_send_status_t status) {
#endif
  Serial.print(" 📡 [ESP-NOW Status] -> ");
  if (status == ESP_NOW_SEND_SUCCESS) {
    Serial.println("BERHASIL sampai ke ESP penerima!");
  } else {
    Serial.println("GAGAL sampai ke penerima!");
  }
}

// FUNGSI TEMBAK DATA KE ESP SEBELAH
void kirimTeganganPV(float nilaiV7) {
  if (!espNowSiap) {
    Serial.println(" ❌ ESP-NOW belum siap, skip kirim.");
    return;
  }
  dataEnv.teganganPV = nilaiV7;
  dataEnv.arusPV     = c;
  dataEnv.dayaPV     = p7;
  dataEnv.iradiasi   = irradiance;
  dataEnv.suhuPanel  = temp_sel;
  dataEnv.suhuUdara  = temp_udara;
  dataEnv.kelembapan = hum;

  esp_err_t result = esp_now_send(receiverAddress, (uint8_t *) &dataEnv, sizeof(dataEnv));
  
  if (result == ESP_OK) {
    Serial.printf(" 🚀 [ESP-NOW Sent 24H] V7:%.2fV | G:%.1f W/m2 | Tpanel:%.1fC\n",
                  dataEnv.teganganPV, dataEnv.iradiasi, dataEnv.suhuPanel);
  } else {
    Serial.println(" ❌ ESP-NOW gagal diproses!");
  }
}

// SETUP ENGINE ESP-NOW
void setupESPNow() {
  if (esp_now_init() != ESP_OK) {
    Serial.println("Gagal inisialisasi ESP-NOW");
    espNowSiap = false;
    return;
  }
  esp_now_register_send_cb(OnDataSent);

  memset(&peerInfo, 0, sizeof(peerInfo));
  memcpy(peerInfo.peer_addr, receiverAddress, 6);
  peerInfo.channel = 0; // Gunakan 0 agar otomatis mengikuti channel WiFi aktif tanpa konflik
  peerInfo.ifidx = WIFI_IF_STA;
  peerInfo.encrypt = false;

  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("Gagal menambahkan peer ESP penerima");
    espNowSiap = false;
    return;
  }
  espNowSiap = true;
  Serial.println("ESP-NOW System Ready!");
}

// PERBAIKAN PENTING ANTI-WDT CRASH:
// Ambil JAM, MENIT, DETIK sekaligus dalam 1 panggilan dengan timeout maksimal 100 ms (bukan 3 x 5000 ms!)
bool ambilWaktuLengkap(int &jam, int &menit, int &detik) {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 100)) { // Maksimal tunggu 100 ms agar WDT tidak pernah trigger!
    return false;
  }
  jam   = timeinfo.tm_hour;
  menit = timeinfo.tm_min;
  detik = timeinfo.tm_sec;
  return true;
}

void connectToWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(ssid, password);
  
  unsigned long startAttemptTime = millis();
  while (WiFi.status() != WL_CONNECTED) {
    delay(500); Serial.print("."); esp_task_wdt_reset();
    if (millis() - startAttemptTime > 20000) break;
  }
  
  if(WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi Connected!");
    configTime(gmtOffset_sec, daylightOffset_sec, ntpServer1, ntpServer2, ntpServer3);
    wifiChannel = WiFi.channel();
  }
}

void kirimKeFirebase() {
  if (WiFi.status() != WL_CONNECTED) connectToWiFi();
  esp_task_wdt_reset();
  
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(3); // Timeout koneksi SSL maksimal 3 detik
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(3000);
  
  unsigned long waktuSekarangESP = millis();
  String urlLogger = fbBaseURL + "Sistem_Logger.json";
  
  http.begin(client, urlLogger);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Connection", "close");

  char payload[256];
  snprintf(payload, sizeof(payload),
           "{\"status_baca\":%lu,\"waktu_esp\":%lu,\"iradiasi\":%.1f,\"suhu_panel\":%.1f,\"suhu_udara\":%.1f,\"kelembapan\":%.0f,\"v_panel\":%.2f,\"arus\":%.2f}",
           waktuSekarangESP, waktuSekarangESP, irradiance, temp_sel, temp_udara, hum, v, c);

  int codeLogger = http.PUT((uint8_t*)payload, strlen(payload));
  Serial.printf("   >> [Firebase] Node Logger -> Code: %d\n", codeLogger);
  http.end();
  client.stop();
  esp_task_wdt_reset();
}

void kirimDetikanKeFirebase(int detik) {
  if (WiFi.status() != WL_CONNECTED) return;
  esp_task_wdt_reset();
  
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(1);
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(800);
  
  char nodeKey[8];
  snprintf(nodeKey, sizeof(nodeKey), "D%02d", detik);
  String urlDetik = fbBaseURL + "Riwayat_Logger/" + String(nodeKey) + ".json";
  
  http.begin(client, urlDetik);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Connection", "close");
  
  char payload[128];
  snprintf(payload, sizeof(payload), 
           "{\"v_panel\":%.2f,\"arus\":%.2f,\"iradiasi\":%.1f,\"suhu_panel\":%.1f}", 
           v, c, irradiance, temp_sel);
           
  http.PUT((uint8_t*)payload, strlen(payload));
  http.end();
  client.stop();
  esp_task_wdt_reset();
}

void bersihkanUrlFirebaseLogger() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(2);
  HTTPClient http;
  http.setTimeout(2000);
  String urlReset = fbBaseURL + "fw_url_logger.json";
  http.begin(client, urlReset);
  http.addHeader("Content-Type", "application/json");
  http.PUT("\"\"");
  http.end();
}

void eksekusiFirebaseLoggerOTA(String downloadUrl) {
  if (downloadUrl == "" || downloadUrl == "null" || downloadUrl == "NULL") return;

  Serial.println("\n🔥 [LOGGER OTA] Link Update Ditemukan! Memulai proses flash...");
  lcd.clear();
  lcd.setCursor(0, 0); lcd.print("OTA UPDATING...");
  lcd.setCursor(0, 1); lcd.print("DON'T TURN OFF");

  esp_task_wdt_delete(NULL);

  WiFiClientSecure client;
  client.setInsecure();

  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(true);
  t_httpUpdate_return ret = httpUpdate.update(client, downloadUrl);

  esp_task_wdt_add(NULL);

  switch (ret) {
    case HTTP_UPDATE_FAILED:
      Serial.printf("❌ [LOGGER OTA] Gagal! Error (%d): %s\n", httpUpdate.getLastError(), httpUpdate.getLastErrorString().c_str());
      lcd.clear(); lcd.setCursor(0, 0); lcd.print("OTA FAILED!");
      delay(5000);
      break;
    case HTTP_UPDATE_NO_UPDATES:
      break;
    case HTTP_UPDATE_OK:
      break;
  }
}

void kirimDataKeServer() {
  if (WiFi.status() != WL_CONNECTED) connectToWiFi();
  esp_task_wdt_reset();
  HTTPClient http; WiFiClient client;
  
  String url = serverURL + "?nilai_sensor_cahaya=" + String(lux, 2) +
                "&nilai_sensor_temperature=" + String(temp_udara, 2) +
                "&nilai_sensor_humidity=" + String(hum, 2) +
                "&nilai_sensor_tegangan_2_panel=" + String(v, 2) +
                "&nilai_sensor_tegangan_7_panel=" + String(v7, 2) +
                "&nilai_sensor_arus=" + String(c, 2) +
                "&nilai_sensor_daya_2_panel=" + String(p, 2) +
                "&nilai_sensor_daya_7_panel=" + String(p7, 2) +
                "&nilai_sensor_suhu_panel=" + String(temp_sel, 2) +
                "&nilai_sensor_iradiasi=" + String(irradiance, 2) +
                "&device=PLTS01" + "&uptime=" + String(millis()) +
                "&sinyal=" + String(WiFi.RSSI());
  
  esp_task_wdt_reset();
  http.setTimeout(4000);
  http.begin(client, url);
  int httpCode = http.GET();
  Serial.printf("   >> [Agrinergy HTTP] Server Respon: %d\n", httpCode);
  http.end();
  esp_task_wdt_reset();
}

void updateLCD(int m, int s) {
  unsigned long currentMillis = millis();
  if (currentMillis - lastLCDMillis >= 3000) {
    lastLCDMillis = currentMillis;
    lcd.clear();
    
    switch(slideHalaman) {
      case 0:
        lcd.setCursor(0, 0);
        char jamBuff[16];
        snprintf(jamBuff, sizeof(jamBuff), "LOG M:%02d:%02d INTV5", m, s);
        lcd.print(jamBuff);
        lcd.setCursor(0, 1); lcd.print(v,1); lcd.print("V "); lcd.print(v7,1); lcd.print("V7 "); lcd.print(p,0); lcd.print("W");
        break;
      case 1:
        lcd.setCursor(0, 0); lcd.print("T:"); lcd.print(temp_udara,1); lcd.print("C S:"); lcd.print(temp_sel,1); lcd.print("C");
        lcd.setCursor(0, 1); lcd.print("H:"); lcd.print(hum,0); lcd.print("% RAD:"); lcd.print(irradiance,1);
        break;
    }
    slideHalaman = (slideHalaman + 1) % 2;
  }
}

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  Serial.begin(115200);

  esp_task_wdt_config_t twdt_config = { .timeout_ms = 30000, .idle_core_mask = (1 << portNUM_PROCESSORS) - 1, .trigger_panic = true };
  esp_task_wdt_reconfigure(&twdt_config); esp_task_wdt_add(NULL);

  pinMode(RELAY_PIN, OUTPUT); digitalWrite(RELAY_PIN, LOW);

  pzemSerial.begin(9600, SERIAL_8N2, RX2_PIN, TX2_PIN); pzem.begin(1, pzemSerial);
  pzem.writeSingleRegister(0x0003, 0x0001); delay(500);
  esp_task_wdt_reset();
  
  Wire.begin(); 
  Wire.setClock(100000);
  
  lightMeter.begin(); lightMeter.setMTreg(31); dht.begin(); ds18b20.begin();
  lcd.init(); lcd.backlight();
  
  lcd.setCursor(0, 0); lcd.print("LOGGER INIT OK");
  lcd.setCursor(0, 1); lcd.print("INTV LOG RUNNING");
  delay(1500);
  esp_task_wdt_reset();
  
  lcd.clear(); lcd.setCursor(0, 0); lcd.print("WIFI CONNECTING");
  connectToWiFi();
  lcd.clear();

  setupESPNow();
  antiStuckWireMillis = millis();
  waktuLamaCekOTA = millis(); // Inisialisasi agar tidak langsung memblokir di milidetik pertama loop()
}

void loop() {
  esp_task_wdt_reset();

  // 🛡️ RECOVERY: Reset bus Wire (I2C) otomatis jika mendeteksi hardware macet
  if (millis() - antiStuckWireMillis > 10000) {
    antiStuckWireMillis = millis();
    Wire.beginTransmission(0x27);
    if (Wire.endTransmission() != 0) {
      Serial.println("🔄 [Anti-Freeze] I2C Bus Terkunci Gangguan Relay! Melepaskan lock...");
      Wire.begin();
      lcd.init(); lcd.backlight();
    }
  }

  // LOGIKA ROUTINE CHECK OTA FIREBASE (SUDAH DIAMANKAN DENGAN TIMEOUT 2.5 DETIK & WDT RESET)
  if (WiFi.status() == WL_CONNECTED && (millis() - waktuLamaCekOTA > 10000)) {
    waktuLamaCekOTA = millis();
    esp_task_wdt_reset();
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(2); // Maksimal 2 detik untuk SSL handshake
    HTTPClient http;
    http.useHTTP10(true);
    http.setTimeout(2500); // Maksimal 2.5 detik agar tidak pernah memicu WDT!
    String urlCek = fbBaseURL + "fw_url_logger.json";
    
    http.begin(client, urlCek);
    int httpCode = http.GET();
    esp_task_wdt_reset();
    if (httpCode == 200) {
      String payload = http.getString();
      payload.replace("\"", "");
      payload.trim();

      if (payload != "" && payload != "null" && payload != "NULL") {
        Serial.print("🎯 Link Logger OTA Ditemukan: "); Serial.println(payload);
        bersihkanUrlFirebaseLogger();      
        eksekusiFirebaseLoggerOTA(payload);
      }
    }
    http.end();
    client.stop();
    esp_task_wdt_reset();
  }

  int jam_asli = -1, menit_asli = -1, detik_asli = -1;
  if (!ambilWaktuLengkap(jam_asli, menit_asli, detik_asli)) {
    delay(50);
    return;
  }

  // ======================================================================
  // 🛡️ LOGIKA RESTART 10 DETIK SEBELUM RELAY MENYALA
  // ======================================================================
  if (((menit_asli + 1) % INTERVAL_MENIT == 0) && detik_asli == 50) {
    Serial.println("🚨 [CRITICAL SHIELD] 10 Detik Before Cycle Starts! ESP32 Restarting...");
    lcd.clear(); lcd.setCursor(0,0); lcd.print("AUTO-REFRESH OS");
    lcd.setCursor(0,1); lcd.print("PREPARING RELAY");
    delay(1000);
    ESP.restart();
  }

// ======================================================================
  // 📡 SEKUENS ESP-NOW 1 MENIT SEKALI (PASTIKAN BACA BH1750 & DS18B20 DULU!)
  // ======================================================================
  if (detik_asli == 5 && menit_asli != menitTerakhirEspNow) {
    menitTerakhirEspNow = menit_asli;
    
    // Wajib baca suhu panel & iradiasi jika baru bangun dari restart (masih 0)
    if (temp_sel <= 1.0f || irradiance <= 0.1f) {
      ds18b20.requestTemperatures();
      temp_sel = ds18b20.getTempCByIndex(0) + 8.18f;
      float rawLux24 = lightMeter.readLightLevel();
      lux = (rawLux24 < 0 || isnan(rawLux24) || rawLux24 > 180000) ? 0.0f : rawLux24;
      irradiance = lux * 0.0104f;
    }

    uint8_t resPzem24H = pzem.readInputRegisters(0x0000, 6);
    if (resPzem24H == pzem.ku8MBSuccess) {
      float rawV_24H = pzem.getResponseBuffer(0x0000) / 100.0f;
      float v_24H = constrain(rawV_24H - 0.19f, 0, 1000);
      v7 = (v_24H / 2.0f) * 7.0f;
    }
    kirimTeganganPV(v7);
  }

  // ======================================================================
  // ⏱️ VALIDASI INTERVAL JAM OPERASIONAL ALAT
  // ======================================================================
  bool isStandby = false;
  if (START_HOUR > END_HOUR) {
      if (jam_asli < START_HOUR && jam_asli >= END_HOUR) {
          isStandby = true;
      }
  } else {
      if (jam_asli < START_HOUR || jam_asli >= END_HOUR) {
          isStandby = true;
      }
  }

  if (isStandby) {
    digitalWrite(RELAY_PIN, LOW);
    
    arusTertinggi = 0.0;
    daya2PanelTertinggi = 0.0;
    daya7PanelTertinggi = 0.0;
    menitTerakhirEksekusi = -1;

    static unsigned long lastStandbyLCD = 0;
    if (millis() - lastStandbyLCD >= 2000) {
      lastStandbyLCD = millis();
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("SYSTEM STANDBY");
      lcd.setCursor(0, 1);
      char timeBuff[16];
      snprintf(timeBuff, sizeof(timeBuff), "TIME: %02d:%02d:%02d", jam_asli, menit_asli, detik_asli);
      lcd.print(timeBuff);
    }
  }
  
  // ======================================================================
  // ☀️ JALUR AKTIF: DALAM JAM OPERASIONAL
  // ======================================================================
  else {
    bool isSiklusMenitLima = (menit_asli % INTERVAL_MENIT == 0);
    bool isWaktuKrusial = (detik_asli >= 0 && detik_asli <= 38);

    if (!isSiklusMenitLima || (isSiklusMenitLima && !isWaktuKrusial)) {
      if (millis() - lastSensingMillis > 2000) {
        lastSensingMillis = millis();
        antiStuckWireMillis = millis();
        if (sensorPhase == 0) {
          float h = dht.readHumidity(); float t = dht.readTemperature();
          
          if (!isnan(h) && !isnan(t)) {
            temp_udara = t - 6.45f;
            hum = constrain(h + 17.28f, 0, 100);
            dhtErrorCounter = 0;
          } else {
            dhtErrorCounter++;
            Serial.printf("⚠️ [Warning] DHT22 Bermasalah! Gagal baca ke-%d\n", dhtErrorCounter);
            
            if (dhtErrorCounter % 5 == 0) {
              Serial.println("🔄 Mencoba Soft-Reset Driver DHT22...");
              dht.begin();
            }
            if (dhtErrorCounter >= 15) {
              Serial.println("🚨 DHT22 Freeze Parah! ESP32 Mengambil Tindakan Restart Otomatis...");
              delay(500);
              ESP.restart();
            }
          }
          sensorPhase = 1;
        } else if (sensorPhase == 1) {
          ds18b20.requestTemperatures(); temp_sel = ds18b20.getTempCByIndex(0) + 8.18f;
          float rawLux = lightMeter.readLightLevel();
          lux = (rawLux < 0 || isnan(rawLux) || rawLux > 180000) ? 0.0f : rawLux;
          irradiance = lux * 0.0104f;
          
          uint8_t res = pzem.readInputRegisters(0x0000, 6);
          if (res == pzem.ku8MBSuccess) {
            float rawV = pzem.getResponseBuffer(0x0000) / 100.0f; v = constrain(rawV - 0.19f, 0, 1000);
            float rawC = pzem.getResponseBuffer(0x0001) / 100.0f; c = constrain(rawC - 0.06f, 0, 100); p = v * c;
            v7 = (v / 2.0f) * 7.0f; p7 = (p / 2.0f) * 7.0f;
          }
          sensorPhase = 0;
        }
      }
      updateLCD(menit_asli, detik_asli);
    }
    else if (isSiklusMenitLima && detik_asli > 55) {
      lcd.setCursor(0, 0); lcd.print("PREPARING COIL.. ");
      lcd.setCursor(0, 1); lcd.print("TIME DETIK: "); lcd.print(detik_asli);
    }

    // 🔥 LOGIKA PEAK-HOLD PZEM & STREAMING DATA PER DETIK (DETIK 05 - 50 BURST)
    if (isSiklusMenitLima && detik_asli >= 0 && detik_asli <= 53) {
      if (detik_asli != 2 && detik_asli != 4) {
        static unsigned long lastPeakSensing = 0;
        if (millis() - lastPeakSensing > 250) {
          lastPeakSensing = millis();
          uint8_t res = pzem.readInputRegisters(0x0000, 6);
          if (res == pzem.ku8MBSuccess) {
            float rawV = pzem.getResponseBuffer(0x0000) / 100.0f; v = constrain(rawV - 0.19f, 0, 1000);
            float rawC = pzem.getResponseBuffer(0x0001) / 100.0f; c = constrain(rawC - 0.06f, 0, 100); p = v * c;
            v7 = (v / 2.0f) * 7.0f; p7 = (p / 2.0f) * 7.0f;
          }
        }
      }

      if (c > arusTertinggi)          { arusTertinggi = c; }
      if (p > daya2PanelTertinggi)   { daya2PanelTertinggi = p; }
      if (p7 > daya7PanelTertinggi)  { daya7PanelTertinggi = p7; }
      
      if (detik_asli >= 5 && detik_asli <= 50 && detik_asli != detikTerakhirKirimSiklus) {
        detikTerakhirKirimSiklus = detik_asli;
        kirimDetikanKeFirebase(detik_asli);
      }
    }

    // ======================================================================
    // ⏱️ SEKUENS UTAMA BERDASARKAN SKENARIO BARU TIMELINE DETIK PRESISI
    // ======================================================================
    if (isSiklusMenitLima) {
      // --- DETIK 00: RELAY NYALA ---
      if (detik_asli == 0 && menit_asli != menitTerakhirEksekusi) {
        menitTerakhirEksekusi = menit_asli;
        arusTertinggi = 0.0;
        daya2PanelTertinggi = 0.0;
        daya7PanelTertinggi = 0.0;

        digitalWrite(RELAY_PIN, HIGH);
        Serial.printf("\n⏱️ [%02d:%02d:00] -> [SEKUENS] 1. RELAY ON!\n", jam_asli, menit_asli);
      }
      
      // --- DETIK 02: SENSOR BACA SEMUA (DHT22, DS18B20, BH1750, PZEM) ---
      else if (detik_asli == 2 && menit_asli == menitTerakhirEksekusi) {
        Serial.printf("⏱️ [%02d:%02d:02] -> [SEKUENS] 2. SENSING ALL PARAMETERS (DHT, DS, BH, PZEM)...\n", jam_asli, menit_asli);
        
        float h = dht.readHumidity(); float t = dht.readTemperature();
        if (!isnan(h) && !isnan(t)) {
          temp_udara = t - 6.45f;
          hum = constrain(h + 17.28f, 0, 100);
          dhtErrorCounter = 0;
        } else {
          dhtErrorCounter++;
        }
        
        ds18b20.requestTemperatures(); 
        temp_sel = ds18b20.getTempCByIndex(0) + 8.18f;
        
        float rawLux = lightMeter.readLightLevel();
        lux = (rawLux < 0 || isnan(rawLux) || rawLux > 180000) ? 0.0f : rawLux;
        irradiance = lux * 0.0104f;
        
        uint8_t res = pzem.readInputRegisters(0x0000, 6);
        if (res == pzem.ku8MBSuccess) {
          float rawV = pzem.getResponseBuffer(0x0000) / 100.0f; v = constrain(rawV - 0.19f, 0, 1000);
          float rawC = pzem.getResponseBuffer(0x0001) / 100.0f; c = constrain(rawC - 0.06f, 0, 100); p = v * c;
          v7 = (v / 2.0f) * 7.0f; p7 = (p / 2.0f) * 7.0f;
        }
      }
      
      // --- DETIK 04: KIRIM DATA SENSING AWAL KE FIREBASE & TRANSMIT V7 KE ESP SEBELAH ---
      else if (detik_asli == 4 && menit_asli == menitTerakhirEksekusi) {
        Serial.printf("⏱️ [%02d:%02d:04] -> [SEKUENS] 3. TRANSMIT V7 VIA ESP-NOW & UPLOAD FIREBASE LOGGER AWAL...\n", jam_asli, menit_asli);
        
        kirimKeFirebase();
        
        uint8_t resPzem4 = pzem.readInputRegisters(0x0000, 6);
        if (resPzem4 == pzem.ku8MBSuccess) {
          float rawV4 = pzem.getResponseBuffer(0x0000) / 100.0f;
          float v4 = constrain(rawV4 - 0.19f, 0, 1000);
          v7 = (v4 / 2.0f) * 7.0f;
        }
        kirimTeganganPV(v7);
      }
      
      // --- DETIK 53: RELAY MATI ---
      else if (detik_asli == 53 && menit_asli == menitTerakhirEksekusi) {
        digitalWrite(RELAY_PIN, LOW);
        Serial.printf("⏱️ [%02d:%02d:53] -> [SEKUENS] 4. RELAY OFF. I_max: %0.2fA\n", jam_asli, menit_asli, arusTertinggi);
      }
      
      // --- DETIK 55: UPLOAD REKOR PUNCAK KE AGRINERGY ---
      else if (detik_asli == 55 && menit_asli == menitTerakhirEksekusi) {
        Serial.printf("⏱️ [%02d:%02d:55] -> [SEKUENS] 5. UPLOAD REKOR PUNCAK KE AGRINERGY...\n", jam_asli, menit_asli);
        
        c = arusTertinggi;
        p = daya2PanelTertinggi;
        p7 = daya7PanelTertinggi;
        
        kirimDataKeServer();
        Serial.println("--------------------------------------------------");
      }
    } else {
      if (menit_asli != menitTerakhirEksekusi) {
         menitTerakhirEksekusi = -1;
      }
    }
  }
  
  if (detik_asli != 5) {
    if (menit_asli != menitTerakhirEspNow) {
      menitTerakhirEspNow = -1;
    }
  }

  delay(10);
}