#include <ModbusMaster.h>
#include <PZEM004Tv30.h>
#include <HardwareSerial.h>
#include <OneWire.h>
#include <DallasTemperature.h>

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
#include <Firebase_ESP_Client.h>
#include "time.h" 

#include "addons/TokenHelper.h"
#include "addons/RTDBHelper.h"

#define WIFI_SSID "Agrinergy.ITK"         
#define WIFI_PASSWORD "K@mpusM3rdeka!" 
// #define WIFI_SSID "IDZHAR"         
// #define WIFI_PASSWORD "Gaknyambung" 

#define API_KEY "AIzaSyC_SAn7oNZx4okzbl3GXPFQ5qldq1U2SwE"
#define DATABASE_URL "test-web-ta-e92b2-default-rtdb.asia-southeast1.firebasedatabase.app" 

const char* ntpServer = "pool.ntp.org";
const long  gmtOffset_sec = 28800; // WITA (UTC+8)
const int   daylightOffset_sec = 0; 

FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;
bool signupOK = false;

#define RELAY1 12
#define RELAY2 14
#define RELAY3 27
#define RELAY4 26

#define MAX485_RE_DE 4
#define RXD2 16
#define TXD2 17

HardwareSerial mySerial(2);
ModbusMaster pzemPV;
ModbusMaster pzemBat;

#define PZEM004T_RX 32
#define PZEM004T_TX 33
HardwareSerial serialPZEM004T(1);
PZEM004Tv30 pzemAC(serialPZEM004T, PZEM004T_RX, PZEM004T_TX);

#define DS18B20_PIN 13
OneWire oneWire(DS18B20_PIN);
DallasTemperature sensors(&oneWire);

const float BATTERY_CAPACITY_AH = 200.0;
float socBattery = 0.0;
bool socInitialized = false;
unsigned long lastSocMillis = 0;
float lastVBat = 0.0;

const float DV_CHARGE_THRESHOLD = 0.04;      
const float DV_DISCHARGE_THRESHOLD = -0.04;  
const float I_IDLE = 0.10;
const float CHARGE_EFFICIENCY = 0.90;

unsigned long previousMillisStatus = 0;    
const long intervalStatus = 10000;         

// VARIABEL LOGIKA UPLOAD DINAMIS P-LOAD
unsigned long lastUploadMillis = 0;
unsigned long highLoadStartTime = 0;
bool isHighLoad = false;

// Filter gagal baca PZEM PV (Tahan terhadap EMI Heavy Load)
int pvFailCount = 0;
float lastValidVPV = 0, lastValidIPV = 0, lastValidPPV = 0, lastValidEPV = 0;

// =========================================================================
// STRUKTUR PAKET ESP-NOW DARI LOGGER LINGKUNGAN (MENDUKUNG LAMA & BARU)
// =========================================================================
typedef struct struct_message_pv_legacy {
  float teganganPV;
} struct_message_pv_legacy;

typedef struct struct_message_env {
  float teganganPV;   // v7 (Tegangan 7 Panel)
  float arusPV;       // c (Arus sampel logger)
  float dayaPV;       // p7 (Daya sampel 7 panel logger)
  float iradiasi;     // W/m2 dari BH1750
  float suhuPanel;    // °C dari DS18B20 Panel
  float suhuUdara;    // °C dari DHT22
  float kelembapan;   // % dari DHT22
} struct_message_env;

volatile float envVPV = 0.0, envIPV = 0.0, envPPV = 0.0;
volatile float envIradiasi = 0.0, envSuhuPanel = 25.0, envSuhuUdara = 0.0, envKelembapan = 0.0;
volatile unsigned long lastTerimaESPNow = 0;
volatile bool dataEnvSiap = false;
const unsigned long BATAS_VALID_ESPNOW_MS = 180000;

const float P_ARRAY_REF_W = 1600.0;
const float KOEF_SUHU_PV  = 0.004;
String statusKondisiPV = "Normal";
float pPVPotensi = 0.0;
float pPVEfektif = 0.0;

enum ActionRBC { A1_CHARGE = 0, A2_SUPPLY = 1, A3_DISCHARGE = 2, A4_LOADSHEDDING = 3 };

String rbcStateAktual = "-";
String rbcActionAktual = "-";

const float BATTERY_TEMP_HIGH = 45.0;   
bool proteksiSuhuAktif = false;
String statusProteksiSuhu = "Normal";

void prosesPaketESPNow(const uint8_t *incomingData, int len) {
  if (len == sizeof(struct_message_env)) {
    struct_message_env pkt;
    memcpy(&pkt, incomingData, sizeof(pkt));
    envVPV        = pkt.teganganPV;
    envIPV        = pkt.arusPV;
    envPPV        = pkt.dayaPV;
    envIradiasi   = pkt.iradiasi;
    envSuhuPanel  = pkt.suhuPanel;
    envSuhuUdara  = pkt.suhuUdara;
    envKelembapan = pkt.kelembapan;
    lastTerimaESPNow = millis();
    dataEnvSiap = true;
  } 
  else if (len == sizeof(struct_message_pv_legacy)) {
    struct_message_pv_legacy pktLama;
    memcpy(&pktLama, incomingData, sizeof(pktLama));
    envVPV = pktLama.teganganPV;
    lastTerimaESPNow = millis();
    dataEnvSiap = true;
  }
}

#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void OnDataRecv(const esp_now_recv_info_t *recv_info, const uint8_t *incomingData, int len) {
  prosesPaketESPNow(incomingData, len);
}
#else
void OnDataRecv(const uint8_t *mac, const uint8_t *incomingData, int len) {
  prosesPaketESPNow(incomingData, len);
}
#endif

void evaluasiKondisiPVUntukTelemetri(float vPV_scc, float pPV_scc, float vBat, float soc, float acP, int jam) {
  bool envValid = dataEnvSiap && ((millis() - lastTerimaESPNow) <= BATAS_VALID_ESPNOW_MS);
  bool jamSiang = (jam >= 6 && jam < 18);

  if (!envValid) {
    pPVPotensi = pPV_scc;
    pPVEfektif = pPV_scc;
    statusKondisiPV = "Normal (Tanpa Logger)";
    return;
  }

  float g = envIradiasi;
  float tCell = (envSuhuPanel > 0.0) ? envSuhuPanel : 30.0;
  float deratingSuhu = 1.0 - (KOEF_SUHU_PV * max(0.0f, tCell - 25.0f));
  if (deratingSuhu < 0.70f) deratingSuhu = 0.70f;

  pPVPotensi = P_ARRAY_REF_W * (g / 1000.0f) * deratingSuhu;
  if (envPPV > pPVPotensi) pPVPotensi = envPPV;

  if (g < 35.0f || !jamSiang) {
    statusKondisiPV = "Normal (Gelap/Malam)";
    pPVEfektif = pPV_scc;
    return;
  }

  float rasioPerforma = (pPVPotensi > 10.0f) ? (pPV_scc / pPVPotensi) : 1.0f;
  bool indikasiSCCThrottling = ((vBat >= 52.2f || soc >= 88.0f) && acP < 350.0f) || (acP < 150.0f && (vPV_scc >= 150.0f || envVPV >= 150.0f));
  bool sistemButuhDayaPenuh  = (acP >= 350.0f) || (vBat < 51.5f && soc < 85.0f);

  if (g >= 150.0f && rasioPerforma < 0.45f) {
    if (indikasiSCCThrottling && !sistemButuhDayaPenuh) {
      statusKondisiPV = "SCC_Throttling";
      pPVEfektif = max(pPV_scc, pPVPotensi);
    } else if (g >= 250.0f && sistemButuhDayaPenuh && rasioPerforma < 0.35f) {
      statusKondisiPV = "Shading_Terdeteksi";
      pPVEfektif = pPV_scc;
    } else {
      statusKondisiPV = "Normal";
      pPVEfektif = pPV_scc;
    }
  } else {
    statusKondisiPV = "Normal";
    pPVEfektif = pPV_scc;
  }
}

void eksekusiTindakanRBC(ActionRBC act) {
  switch(act) {
    case A1_CHARGE:
      digitalWrite(RELAY1, LOW); 
      digitalWrite(RELAY2, HIGH); 
      digitalWrite(RELAY3, HIGH); 
      digitalWrite(RELAY4, HIGH);
      rbcActionAktual = "A1_CHARGE"; 
      break;
      
    case A2_SUPPLY:
      digitalWrite(RELAY1, LOW); 
      digitalWrite(RELAY2, LOW); 
      digitalWrite(RELAY3, LOW); 
      digitalWrite(RELAY4, LOW);
      rbcActionAktual = "A2_SUPPLY"; 
      break;
      
    case A3_DISCHARGE:
      digitalWrite(RELAY1, LOW); 
      digitalWrite(RELAY2, LOW); 
      digitalWrite(RELAY3, HIGH); 
      digitalWrite(RELAY4, HIGH);  
      rbcActionAktual = "A3_DISCHARGE"; 
      break;
      
    case A4_LOADSHEDDING:
      digitalWrite(RELAY1, HIGH); 
      digitalWrite(RELAY2, HIGH); 
      digitalWrite(RELAY3, HIGH); 
      digitalWrite(RELAY4, HIGH);
      rbcActionAktual = "A4_LOADSHEDDING"; 
      break;
  }
}

void prosesProteksiSuhu(float tempC) {
  proteksiSuhuAktif = true;
  statusProteksiSuhu = "Proteksi Suhu Aktif";
  rbcStateAktual = "PROTEKSI_SUHU";
  rbcActionAktual = "A1_CHARGE (Shedding)";
  digitalWrite(RELAY1, LOW); digitalWrite(RELAY2, HIGH); digitalWrite(RELAY3, HIGH); digitalWrite(RELAY4, HIGH);
}

void preTransmission() { digitalWrite(MAX485_RE_DE, HIGH); delay(3); }
void postTransmission() { mySerial.flush(); delay(3); digitalWrite(MAX485_RE_DE, LOW); }
void relayAllOn() { digitalWrite(RELAY1, LOW); digitalWrite(RELAY2, LOW); digitalWrite(RELAY3, LOW); digitalWrite(RELAY4, LOW); }

bool readPZEM(ModbusMaster &node, float &voltage, float &current, float &power, float &energy) {
  for (int attempt = 0; attempt < 3; attempt++) {
    digitalWrite(MAX485_RE_DE, LOW);
    delay(20);
    while (mySerial.available()){
      mySerial.read();
    }
    uint8_t result = node.readInputRegisters(0x0000, 6);
    if (result == node.ku8MBSuccess) {
      voltage = node.getResponseBuffer(0) / 100.0;
      current = node.getResponseBuffer(1) / 100.0;
      power   = node.getResponseBuffer(2) / 10.0;
      energy  = node.getResponseBuffer(3);
      return true;
    }
    delay(40);
  }
  return false;
}

float estimateSocFromVoltage(float vBat) {
  if (vBat >= 53.0) return 100.0; else if (vBat >= 52.0) return 97.0; else if (vBat >= 51.5) return 93.0; else if (vBat >= 51.0) return 88.0; else if (vBat >= 50.5) return 82.0; else if (vBat >= 50.0) return 75.0; else if (vBat >= 49.5) return 65.0; else if (vBat >= 49.0) return 55.0; else if (vBat >= 48.5) return 45.0; else return 35.0;
}

void updateBatterySOC(float vBat, float iBat) {
  unsigned long now = millis();
  if (!socInitialized) { socBattery = estimateSocFromVoltage(vBat); lastVBat = vBat; lastSocMillis = now; socInitialized = true; return; }
  float dtHours = (now - lastSocMillis) / 3600000.0; lastSocMillis = now;
  float dV = vBat - lastVBat; lastVBat = vBat;
  float deltaSoc = (iBat * dtHours / BATTERY_CAPACITY_AH) * 100.0; if (deltaSoc > 1.0) deltaSoc = 1.0;
  float socVoltage = estimateSocFromVoltage(vBat);
  if (iBat < I_IDLE) { socBattery = (0.995 * socBattery) + (0.005 * socVoltage); }
  else if (dV >= DV_CHARGE_THRESHOLD) { socBattery += deltaSoc * CHARGE_EFFICIENCY; if (socBattery < socVoltage) { socBattery = (0.98 * socBattery) + (0.02 * socVoltage); } }
  else if (dV <= DV_DISCHARGE_THRESHOLD) { socBattery -= deltaSoc; if (socBattery > socVoltage) { socBattery = (0.98 * socBattery) + (0.02 * socVoltage); } }
  else { socBattery = (0.998 * socBattery) + (0.002 * socVoltage); }
  if (socBattery > 100.0) socBattery = 100.0; if (socBattery < 0.0) socBattery = 0.0;
}

void setup() {
  Serial.begin(115200);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) { delay(500); }

  Serial.print("WiFi Terhubung! MAC Address ESP RBC ini: ");
  Serial.println(WiFi.macAddress());

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(OnDataRecv);
    Serial.println("ESP-NOW Receiver Siap Menerima Data Lingkungan!");
  }

  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
  config.api_key = API_KEY; config.database_url = DATABASE_URL;
  if (Firebase.signUp(&config, &auth, "", "")) signupOK = true;
  Firebase.begin(&config, &auth); Firebase.reconnectWiFi(true);

  pinMode(RELAY1, OUTPUT); pinMode(RELAY2, OUTPUT); pinMode(RELAY3, OUTPUT); pinMode(RELAY4, OUTPUT); relayAllOn();
  pinMode(MAX485_RE_DE, OUTPUT); digitalWrite(MAX485_RE_DE, LOW);
  mySerial.begin(9600, SERIAL_8N2, RXD2, TXD2);
  pzemPV.begin(1, mySerial); pzemBat.begin(2, mySerial);
  pzemPV.preTransmission(preTransmission); pzemPV.postTransmission(postTransmission);
  pzemBat.preTransmission(preTransmission); pzemBat.postTransmission(postTransmission);
  serialPZEM004T.begin(9600, SERIAL_8N1, PZEM004T_RX, PZEM004T_TX);
  sensors.begin();
}

void uploadDataToFirebase(String waktuStr, float vPV, float iPV, float pPV, float ePV, float vBat, float iBat, float pBat, float eBat, float tempC, float acV, float acI, float acP, float acE, float acPF, bool sensorSuhuOK, String keterangan) {
  if (Firebase.ready() && signupOK) {
    FirebaseJson json;
    json.set("waktu_update", waktuStr);
    json.set("tipe_sistem", "RBC");
    json.set("action_terkini", rbcActionAktual);

    json.set("pv_tegangan", vPV);
    json.set("pv_arus", iPV);
    json.set("pv_daya", pPV);
    json.set("pv_energi", ePV); 

    json.set("pv_daya_potensi", pPVPotensi);
    json.set("pv_daya_efektif", pPVEfektif);
    json.set("status_pv_kondisi", statusKondisiPV);
    json.set("iradiasi", envIradiasi);
    json.set("suhu_panel", envSuhuPanel);
    json.set("suhu_udara", envSuhuUdara);
    json.set("kelembapan", envKelembapan);
    
    json.set("bat_tegangan", vBat);
    json.set("bat_arus", iBat);
    json.set("bat_daya", pBat);
    json.set("bat_energi", eBat); 
    json.set("bat_soc", socBattery);
    
    json.set("suhu_baterai", sensorSuhuOK ? tempC : 0);
    json.set("proteksi_suhu_aktif", proteksiSuhuAktif);
    
    json.set("beban_tegangan", isnan(acV) ? 0 : acV);
    json.set("beban_arus", isnan(acI) ? 0 : acI);
    json.set("beban_daya", isnan(acP) ? 0 : acP);
    json.set("beban_energi", isnan(acE) ? 0 : acE); 
    json.set("beban_pf", isnan(acPF) ? 0 : acPF);   

    json.set("rbc_state", rbcStateAktual);
    json.set("rbc_action", rbcActionAktual);
    json.set("mdp_state_aktual", rbcStateAktual);
    json.set("mdp_action_aktual", rbcActionAktual);

    json.set("relay1_status", digitalRead(RELAY1) == LOW ? "ON" : "OFF");
    json.set("relay2_status", digitalRead(RELAY2) == LOW ? "ON" : "OFF");
    json.set("relay3_status", digitalRead(RELAY3) == LOW ? "ON" : "OFF");
    json.set("relay4_status", digitalRead(RELAY4) == LOW ? "ON" : "OFF");
    
    json.set("keterangan", keterangan);

    Firebase.RTDB.setJSON(&fbdo, "/monitoring", &json);
  }
}

void loop() {
  unsigned long currentMillis = millis();
  
  // 1. HEARTBEAT FIREBASE (10 DETIK)
  if (currentMillis - previousMillisStatus >= intervalStatus) {
    previousMillisStatus = currentMillis;
    if (Firebase.ready() && signupOK) { 
      Firebase.RTDB.setInt(&fbdo, "/status/last_beat", millis()); 
    }
  }

  // =======================================================
  // BACA SENSOR & LOGIKA RBC SETIAP 3 DETIK SEKALI
  // =======================================================
  static unsigned long lastSensorReadMillis = 0;
  if (currentMillis - lastSensorReadMillis >= 3000) {
    lastSensorReadMillis = currentMillis;

    struct tm timeinfo;
    if(getLocalTime(&timeinfo)){
      int jamSekarang = timeinfo.tm_hour;
      int menitSekarang = timeinfo.tm_min; 
      static int lastDataMinute = -1;

      char waktuBuffer[25];
      strftime(waktuBuffer, sizeof(waktuBuffer), "%Y-%m-%d %H:%M:%S", &timeinfo);
      String waktuStr = String(waktuBuffer);

      float vPV = 0, iPV = 0, pPV = 0, ePV = 0;
      float vBat = 0, iBat = 0, pBat = 0, eBat = 0;

      float acV  = pzemAC.voltage(); 
      float acI  = pzemAC.current(); 
      float acP  = pzemAC.power(); 
      float acE  = pzemAC.energy(); 
      float acPF = pzemAC.pf();
      bool sedangHeavyLoad = (!isnan(acP) && acP >= 500.0);

      delay(50);

      bool okPV = readPZEM(pzemPV, vPV, iPV, pPV, ePV);
      if (okPV) {
        pvFailCount = 0;
        lastValidVPV = vPV; lastValidIPV = iPV; lastValidPPV = pPV; lastValidEPV = ePV;
      } else {
        pvFailCount++;
        if ((sedangHeavyLoad && lastValidVPV > 20.0 && pvFailCount < 40) || (pvFailCount < 6)) {
          vPV = lastValidVPV; iPV = lastValidIPV; pPV = lastValidPPV; ePV = lastValidEPV;
        } else if (dataEnvSiap && ((millis() - lastTerimaESPNow) <= BATAS_VALID_ESPNOW_MS)) {
          vPV = envVPV; iPV = envIPV; pPV = envPPV;
        } else {
          vPV = 0; iPV = 0; pPV = 0;
        }
      }
        
      delay(200);
      
      bool okBat = readPZEM(pzemBat, vBat, iBat, pBat, eBat);
      if (!okBat) { vBat = 0; iBat = 0; pBat = 0; eBat = 0; }
      digitalWrite(MAX485_RE_DE, LOW);
      delay(50);
      
      sensors.requestTemperatures();
      delay(50); 
      float tempC = sensors.getTempCByIndex(0);

      if (okBat) updateBatterySOC(vBat, iBat);

      bool sensorSuhuOK = !(tempC == DEVICE_DISCONNECTED_C || tempC == -127.0);

      evaluasiKondisiPVUntukTelemetri(vPV, pPV, vBat, socBattery, isnan(acP) ? 0 : acP, jamSekarang);

      // ==============================================================
      // LOGIKA RULE-BASED CONTROL (RBC KONVENSIONAL)
      // Batas SoC: Kritis (<75%), Rendah (75-<82%), Aman (82-93%), Penuh (>93%)
      // ==============================================================
      if (sensorSuhuOK && tempC >= BATTERY_TEMP_HIGH) {
        prosesProteksiSuhu(tempC);
      }
      else if (okBat && !isnan(acP)) { 
        proteksiSuhuAktif = false;
        statusProteksiSuhu = "Normal";

        if (socBattery < 75.0) {
          rbcStateAktual = "Rule1_SoC_Kritis";
          eksekusiTindakanRBC(A4_LOADSHEDDING);
        } 
        else if (socBattery < 82.0) {
          rbcStateAktual = "Rule2_SoC_Rendah";
          eksekusiTindakanRBC(A1_CHARGE);
        } 
        else if (socBattery <= 93.0) {
          rbcStateAktual = "Rule3_SoC_Aman";
          eksekusiTindakanRBC(A3_DISCHARGE);
        } 
        else {
          rbcStateAktual = "Rule4_SoC_Penuh";
          eksekusiTindakanRBC(A2_SUPPLY);
        }
      }
      else {
        rbcStateAktual = "Sensor_Error"; 
        rbcActionAktual = "Hold/Idle";
      }

      // ====================================
      // LOGIKA UPLOAD FIREBASE DINAMIS
      // ====================================
      bool shouldUpload = false;
      String uploadReason = "Normal 5 Menit";

      if (acP > 3500) {
          if (!isHighLoad) {
              highLoadStartTime = currentMillis;
              isHighLoad = true;
          }
          shouldUpload = true;
          if (currentMillis - highLoadStartTime >= 5000) {
              uploadReason = "Pload > 3.5kW (> 5 detik!)";
          } else {
              uploadReason = "Pload > 3.5kW";
          }
      } else {
          isHighLoad = false; 
          
          if (acP > 1000) {
              shouldUpload = true;
              uploadReason = "Pload > 1kW";
          } else if (acP > 500) {
              if (currentMillis - lastUploadMillis >= 30000) {
                   shouldUpload = true;
                   uploadReason = "Pload > 500W";
              }
          } else {
              if ((menitSekarang % 5 == 0) && (menitSekarang != lastDataMinute)) {
                  lastDataMinute = menitSekarang; 
                  shouldUpload = true;
                  uploadReason = "Normal 5 Menit";
              }
          }
      }

      if (shouldUpload) {
          String ketLengkap = uploadReason + " [" + statusKondisiPV + "]";
          uploadDataToFirebase(waktuStr, vPV, iPV, pPV, ePV, vBat, iBat, pBat, eBat, tempC, acV, acI, acP, acE, acPF, sensorSuhuOK, ketLengkap);
          lastUploadMillis = currentMillis;
      }
    }
  }
  delay(10); 
}