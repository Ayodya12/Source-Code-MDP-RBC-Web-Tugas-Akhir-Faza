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

const char* ntpServer1 = "pool.ntp.org";
const char* ntpServer2 = "id.pool.ntp.org";
const char* ntpServer3 = "time.google.com";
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

// =========================================================================
// TETAP 24 STATE (4 SoC x 3 PV x 2 Beban)
// =========================================================================
enum StateSoC { KRITIS = 0, RENDAH = 1, AMAN = 2, PENUH = 3 };
enum StatePV  { GELAP = 0, SEDANG = 1, TERANG = 2 };
enum StateBeban { RINGAN = 0, BERAT = 1 };
enum Action { A1_CHARGE =0 , A2_SUPPLY = 1, A3_DISCHARGE = 2, A4_LOADSHEDDING = 3 };

StateSoC currentSoCState = PENUH;
bool soCStateInitialized = false;

// Filter gagal baca PZEM PV saat EMI Heavy Load
int pvFailCount = 0;
float lastValidVPV = 0, lastValidIPV = 0, lastValidPPV = 0, lastValidEPV = 0;

// Kunci Recovery Load Shedding:
bool loadSheddingLocked = false;
const int JAM_MULAI_SIANG = 7;          // Mulai dianggap siang pukul 07:00 WITA
const int JAM_BATAS_SORE  = 16;         // Batas sebelum sore pukul 16:00 WITA (07:00 - 15:59)
const float BATAS_PV_CERAH_W = 100.0;   // Daya PV efektif minimal (Watt) agar dipastikan matahari cerah

// =========================================================================
// STRUKTUR PAKET ESP-NOW DARI LOGGER LINGKUNGAN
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
const unsigned long BATAS_VALID_ESPNOW_MS = 300000; // Valid hingga 5 menit

// Parameter Referensi PV & Deteksi Anomali Terpusat
const float P_ARRAY_REF_W = 1600.0;     // Referensi kapasitas efektif array pada 1000 W/m2
const float KOEF_SUHU_PV  = 0.004;      // Penurunan efisiensi 0.4% per derajat C di atas 25°C
String statusKondisiPV = "Normal";
String diagnosaMaintenance = "Performa Panel Optimal";
float pPVPotensi = 0.0;
float pPVEfektif = 0.0;
float rasioPR_Persen = 100.0;
int pvAnomalyStreak = 0;                // Penghitung siklus Shading/Maintenance langsung di ESP32

// =========================================================================
// MATRIKS KEBIJAKAN OPTIMAL MDP (24 STATE)
// =========================================================================
Action policyTable[4][3][2] = {
  // --- 0: SoC KRITIS (< 75%) ---
  {
    {A4_LOADSHEDDING, A4_LOADSHEDDING},
    {A1_CHARGE,       A4_LOADSHEDDING},
    {A1_CHARGE,       A4_LOADSHEDDING}
  },
  // --- 1: SoC RENDAH (75% - < 82%) ---
  {
    {A4_LOADSHEDDING, A4_LOADSHEDDING},
    {A1_CHARGE,       A4_LOADSHEDDING},
    {A3_DISCHARGE,    A1_CHARGE}
  },
  // --- 2: SoC AMAN / SEDANG (82% - 93%) ---
  {
    {A3_DISCHARGE,    A4_LOADSHEDDING},
    {A2_SUPPLY,       A3_DISCHARGE},
    {A2_SUPPLY,       A2_SUPPLY}
  },
  // --- 3: SoC PENUH (> 93%) ---
  {
    {A2_SUPPLY,       A3_DISCHARGE},
    {A2_SUPPLY,       A2_SUPPLY},
    {A2_SUPPLY,       A2_SUPPLY}
  }
};

String mdpStateAktual = "-";
String mdpActionAktual = "-";

const float BATTERY_TEMP_HIGH = 45.0;   
bool proteksiSuhuAktif = false;
String statusProteksiSuhu = "Normal";

// =========================================================================
// CALLBACK PENERIMA ESP-NOW (DENGAN FILTER ANTI-RESET 0.0 SAAT LOGGER REBOOT)
// =========================================================================
void prosesPaketESPNow(const uint8_t *incomingData, int len) {
  if (len == sizeof(struct_message_env)) {
    struct_message_env pkt;
    memcpy(&pkt, incomingData, sizeof(pkt));
    
    // Filter Anti-Zero: Jika Logger baru saja auto-restart (suhuPanel masih 0.0 dan iradiasi 0.0),
    // JANGAN timpa nilai envIradiasi & envSuhuPanel yang sudah valid sebelumnya!
    if (pkt.suhuPanel <= 1.0f && pkt.iradiasi <= 0.1f && dataEnvSiap) {
      Serial.println("🛡️ [ESP-NOW Filter] Paket 0.0 pasca-restart Logger diabaikan, mempertahankan data valid terakhir.");
      lastTerimaESPNow = millis();
      return;
    }

    envVPV        = pkt.teganganPV;
    envIPV        = pkt.arusPV;
    envPPV        = pkt.dayaPV;
    envIradiasi   = pkt.iradiasi;
    envSuhuPanel  = (pkt.suhuPanel > 5.0f) ? pkt.suhuPanel : envSuhuPanel;
    envSuhuUdara  = pkt.suhuUdara;
    envKelembapan = pkt.kelembapan;
    lastTerimaESPNow = millis();
    dataEnvSiap = true;
    Serial.printf("📡 [ESP-NOW ENV] V7:%.1fV | G:%.1f W/m2 | Tpanel:%.1fC\n", envVPV, envIradiasi, envSuhuPanel);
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

// =========================================================================
// EVALUASI KONDISI PV: ANTI-SCC THROTTLING, SHADING SIKLUS KE-1 & VPV=0
// (Hanya dipanggil ketika pembacaan dieksekusi, dan streak dihitung saat upload)
// =========================================================================
float evaluasiKondisiPV(float vPV_scc, float iPV_scc, float pPV_scc, float vBat, float soc, float acP, int jam, bool updateStreak) {
  bool envValid = dataEnvSiap && ((millis() - lastTerimaESPNow) <= BATAS_VALID_ESPNOW_MS);
  bool jamSiang = (jam >= 6 && jam < 18);

  if (!envValid) {
    pPVPotensi = pPV_scc;
    rasioPR_Persen = 100.0f;
    if (jamSiang && vPV_scc < 50.0f && pPV_scc < 10.0f) {
      if (updateStreak) pvAnomalyStreak++;
      statusKondisiPV = "PERLU_MAINTENANCE (Vpv 0V)";
      diagnosaMaintenance = "Tegangan PV 0V/Drop di siang hari! Cek MCB PV, sekering, atau konektor MC4.";
      pPVEfektif = 0.0f;
      rasioPR_Persen = 0.0f;
      return pPVEfektif;
    }
    if (jamSiang && vPV_scc >= 160.0f && (vBat >= 52.5f || soc >= 93.0f || loadSheddingLocked) && pPV_scc < 60.0f) {
      if (updateStreak) pvAnomalyStreak = 0;
      statusKondisiPV = "SCC_Throttling (Fallback Vpv)";
      diagnosaMaintenance = "Arus PV ditahan SCC karena baterai penuh / beban ringan.";
      pPVEfektif = 120.0f;
      return pPVEfektif;
    }
    if (updateStreak) pvAnomalyStreak = 0;
    statusKondisiPV = "Normal (Tanpa Logger)";
    diagnosaMaintenance = "Operasi normal tanpa telemetri iradiasi.";
    pPVEfektif = pPV_scc;
    return pPVEfektif;
  }

  // 1. Hitung Daya Potensi PV dari Iradiasi (BH1750) & Suhu Panel (DS18B20)
  float g = envIradiasi;
  float tCell = (envSuhuPanel > 5.0f) ? envSuhuPanel : 35.0f;
  float deratingSuhu = 1.0f - (KOEF_SUHU_PV * max(0.0f, tCell - 25.0f));
  if (deratingSuhu < 0.70f) deratingSuhu = 0.70f;

  pPVPotensi = P_ARRAY_REF_W * (g / 1000.0f) * deratingSuhu;
  if (envPPV > pPVPotensi) pPVPotensi = envPPV;

  // Malam hari atau cuaca sangat gelap (< 50 W/m2)
  if (g < 50.0f || !jamSiang) {
    statusKondisiPV = "Normal (Gelap/Malam)";
    diagnosaMaintenance = "Iradiasi rendah (sore/malam/mendung gelap).";
    pPVEfektif = pPV_scc;
    rasioPR_Persen = (pPVPotensi > 5.0f) ? constrain((pPV_scc / pPVPotensi) * 100.0f, 0.0f, 150.0f) : 100.0f;
    return pPVEfektif;
  }

  float rasioPerforma = (pPVPotensi > 10.0f) ? (pPV_scc / pPVPotensi) : 1.0f;
  rasioPR_Persen = constrain(rasioPerforma * 100.0f, 0.0f, 150.0f);

  // 2. KONDISI FATAL: Cuaca Cerah (g >= 80 W/m2), tetapi Tegangan PV Drop/Nol (vPV_scc < 50V)!
  // Ini langsung menangkap kasus saat MCB PV dimatikan / kabel putus / modul rusak!
  if (g >= 80.0f && vPV_scc < 50.0f) {
    if (updateStreak) pvAnomalyStreak++;
    statusKondisiPV = "PERLU_MAINTENANCE (Vpv 0V)";
    diagnosaMaintenance = "Iradiasi " + String(g, 0) + " W/m2 (Potensi " + String(pPVPotensi, 0) + "W) tetapi Vpv=" + String(vPV_scc, 1) + "V! Cek MCB PV / kabel konektor MC4 putus!";
    pPVEfektif = pPV_scc; // 0 W
    return pPVEfektif;
  }

  // 3. Cek apakah murni SCC Throttling:
  // Tegangan panel WAJIB tinggi (>= 135V) DAN baterai memang sudah tahap penuh/float (vBat >= 52.5V atau SoC >= 93%)
  // atau sedang terkunci Load Shedding dengan tegangan panel sehat (>= 135V)
  bool murniSCCThrottling = (vPV_scc >= 135.0f) && 
                            ((vBat >= 52.5f || soc >= 93.0f) && acP < 350.0f || loadSheddingLocked);

  // 4. Evaluasi perbedaan jauh antara Ppv Potensi vs Ppv Aktual (rasio < 55%) saat g >= 100 W/m2
  if (g >= 100.0f && pPVPotensi >= 100.0f && rasioPerforma < 0.55f) {
    if (murniSCCThrottling) {
      // KASUS A: Murni SCC Throttling (Baterai Penuh & Tegangan Panel Sehat)
      if (updateStreak) pvAnomalyStreak = 0;
      statusKondisiPV = "SCC_Throttling";
      diagnosaMaintenance = "Baterai penuh/float, SCC membatasi arus secara normal.";
      pPVEfektif = max(pPV_scc, pPVPotensi);
    } 
    else {
      // KASUS B: ANOMALI SHADING / MAINTENANCE (Langsung Terhitung Sejak Siklus Pertama!)
      if (updateStreak) pvAnomalyStreak++;
      int streakTampil = max(1, pvAnomalyStreak);

      if (streakTampil >= 3 || vPV_scc < 90.0f) {
        statusKondisiPV = "PERLU_MAINTENANCE (" + String(streakTampil) + "x)";
        diagnosaMaintenance = "Daya PV aktual (" + String(pPV_scc, 1) + "W) jauh di bawah potensi (" + String(pPVPotensi, 1) + "W) selama " + String(streakTampil) + " siklus! Bersihkan permukaan panel / cek shading permanen!";
      } else {
        statusKondisiPV = "Partial_Shading (" + String(streakTampil) + "x)";
        diagnosaMaintenance = "Indikasi Partial Shading siklus ke-" + String(streakTampil) + " (PR: " + String(rasioPR_Persen, 1) + "%). Pantau kebersihan modul PV.";
      }
      // Jangan palsukan daya efektif saat shading! Gunakan pPV_scc aktual agar MDP melindungi baterai
      pPVEfektif = pPV_scc;
    }
  } 
  else {
    // Kondisi Normal (Daya PV Aktual sesuai dengan Potensi Iradiasi)
    if (updateStreak) pvAnomalyStreak = 0;
    statusKondisiPV = "Normal";
    diagnosaMaintenance = "Performa array panel surya optimal sesuai iradiasi.";
    pPVEfektif = pPV_scc;
  }

  return pPVEfektif;
}

void eksekusiTindakanMDP(Action act) {
  switch(act) {
    case A1_CHARGE:
      digitalWrite(RELAY1, LOW); digitalWrite(RELAY2, HIGH); digitalWrite(RELAY3, HIGH); digitalWrite(RELAY4, HIGH);
      mdpActionAktual = "A1_CHARGE"; break;
    case A2_SUPPLY:
      digitalWrite(RELAY1, LOW); digitalWrite(RELAY2, LOW); digitalWrite(RELAY3, LOW); digitalWrite(RELAY4, LOW);
      mdpActionAktual = "A2_SUPPLY"; break;
    case A3_DISCHARGE:
      digitalWrite(RELAY1, LOW); digitalWrite(RELAY2, LOW); digitalWrite(RELAY3, HIGH); digitalWrite(RELAY4, HIGH);  
      mdpActionAktual = "A3_DISCHARGE"; break;
    case A4_LOADSHEDDING:
      digitalWrite(RELAY1, HIGH); digitalWrite(RELAY2, HIGH); digitalWrite(RELAY3, HIGH); digitalWrite(RELAY4, HIGH);
      mdpActionAktual = "A4_LOADSHEDDING"; break;
  }
}

void prosesProteksiSuhu(float tempC) {
  proteksiSuhuAktif = true;
  statusProteksiSuhu = "Proteksi Suhu Aktif";
  mdpStateAktual = "PROTEKSI_SUHU";
  mdpActionAktual = "A1_CHARGE (Shedding)";
  digitalWrite(RELAY1, LOW); digitalWrite(RELAY2, HIGH); digitalWrite(RELAY3, HIGH); digitalWrite(RELAY4, HIGH);
}

void preTransmission() { digitalWrite(MAX485_RE_DE, HIGH); delay(3); }
void postTransmission() { mySerial.flush(); delay(3); digitalWrite(MAX485_RE_DE, LOW); }
void relayAllOn() { digitalWrite(RELAY1, LOW); digitalWrite(RELAY2, LOW); digitalWrite(RELAY3, LOW); digitalWrite(RELAY4, LOW); }

bool readPZEM(ModbusMaster &node, float &voltage, float &current, float &power, float &energy) {
  for (int attempt = 0; attempt < 3; attempt++) {
    digitalWrite(MAX485_RE_DE, LOW);
    delay(20);
    while (mySerial.available()) { mySerial.read(); }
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

StateSoC tentukanStateSoCHisteresis(float soc) {
  if (!soCStateInitialized) {
    soCStateInitialized = true;
    if (soc < 75.0)       currentSoCState = KRITIS;
    else if (soc < 82.0)  currentSoCState = RENDAH;
    else if (soc <= 93.0) currentSoCState = AMAN;
    else                  currentSoCState = PENUH;
    return currentSoCState;
  }

  switch (currentSoCState) {
    case KRITIS: if (soc >= 75.5) currentSoCState = RENDAH; break;
    case RENDAH: if (soc < 74.5) currentSoCState = KRITIS; else if (soc >= 82.5) currentSoCState = AMAN; break;
    case AMAN:   if (soc < 81.5) currentSoCState = RENDAH; else if (soc >= 93.5) currentSoCState = PENUH; break;
    case PENUH:  if (soc < 92.5) currentSoCState = AMAN; break;
  }
  return currentSoCState;
}

void setup() {
  Serial.begin(115200);
  pinMode(RELAY1, OUTPUT); pinMode(RELAY2, OUTPUT); pinMode(RELAY3, OUTPUT); pinMode(RELAY4, OUTPUT); relayAllOn();
  pinMode(MAX485_RE_DE, OUTPUT); digitalWrite(MAX485_RE_DE, LOW);
  mySerial.begin(9600, SERIAL_8N2, RXD2, TXD2);
  pzemPV.begin(1, mySerial); pzemBat.begin(2, mySerial);
  pzemPV.preTransmission(preTransmission); pzemPV.postTransmission(postTransmission);
  pzemBat.preTransmission(preTransmission); pzemBat.postTransmission(postTransmission);
  serialPZEM004T.begin(9600, SERIAL_8N1, PZEM004T_RX, PZEM004T_TX);
  sensors.begin();

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) { delay(500); }
  
  Serial.print("WiFi Terhubung! MAC Address ESP MDP: ");
  Serial.println(WiFi.macAddress());

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(OnDataRecv);
    Serial.println("ESP-NOW Receiver Siap!");
  }

  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer1, ntpServer2, ntpServer3);
  fbdo.setBSSLBufferSize(4096, 1024);
  fbdo.setResponseSize(2048);
  config.api_key = API_KEY; config.database_url = DATABASE_URL;
  config.token_status_callback = tokenStatusCallback;
  if (Firebase.signUp(&config, &auth, "", "")) signupOK = true;
  Firebase.begin(&config, &auth); Firebase.reconnectWiFi(true);
}

void uploadDataToFirebase(String waktuStr, float vPV, float iPV, float pPV, float ePV, float vBat, float iBat, float pBat, float eBat, float tempC, float acV, float acI, float acP, float acE, float acPF, bool sensorSuhuOK, String keterangan) {
  if (Firebase.ready() && signupOK) {
    FirebaseJson json;
    json.set("waktu_update", waktuStr);
    json.set("tipe_sistem", "MDP");
    json.set("action_terkini", mdpActionAktual);

    json.set("pv_tegangan", vPV);
    json.set("pv_arus", iPV);
    json.set("pv_daya", pPV);
    json.set("pv_energi", ePV); 
    
    json.set("pv_daya_potensi", pPVPotensi);
    json.set("pv_daya_efektif", pPVEfektif);
    json.set("pv_pr_persen", rasioPR_Persen);
    json.set("status_pv_kondisi", statusKondisiPV);
    json.set("diagnosa_maintenance", diagnosaMaintenance);
    json.set("anomali_streak", pvAnomalyStreak);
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

    json.set("mdp_state_aktual", mdpStateAktual);
    json.set("mdp_action_aktual", mdpActionAktual);

    json.set("relay1_status", digitalRead(RELAY1) == LOW ? "ON" : "OFF");
    json.set("relay2_status", digitalRead(RELAY2) == LOW ? "ON" : "OFF");
    json.set("relay3_status", digitalRead(RELAY3) == LOW ? "ON" : "OFF");
    json.set("relay4_status", digitalRead(RELAY4) == LOW ? "ON" : "OFF");
    
    json.set("keterangan", keterangan);

    // 1. Update node live /monitoring
    Firebase.RTDB.setJSON(&fbdo, "/monitoring", &json);

    // 2. Simpan ke node Cloud History (/riwayat_sensor/<key>) agar HP & Laptop punya histori 100% sama!
    String safeKey = waktuStr;
    safeKey.replace(" ", "_");
    safeKey.replace(":", "-");
    Firebase.RTDB.setJSON(&fbdo, "/riwayat_sensor/" + safeKey, &json);

    // 3. Jika terjadi Shading atau Perlu Maintenance, langsung simpan ke /riwayat_maintenance/<key>
    if (statusKondisiPV.indexOf("Shading") >= 0 || statusKondisiPV.indexOf("MAINTENANCE") >= 0) {
      Firebase.RTDB.setJSON(&fbdo, "/riwayat_maintenance/" + safeKey, &json);
    }
  }
}

void loop() {
  unsigned long currentMillis = millis();
  
  if (currentMillis - previousMillisStatus >= intervalStatus) {
    previousMillisStatus = currentMillis;
    if (Firebase.ready() && signupOK) { 
      Firebase.RTDB.setInt(&fbdo, "/status/last_beat", millis()); 
    }
  }

  static unsigned long lastSensorReadMillis = 0;
  if (currentMillis - lastSensorReadMillis >= 3000) {
    lastSensorReadMillis = currentMillis;

    struct tm timeinfo;
    if(getLocalTime(&timeinfo, 100)){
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

      // PERBAIKAN BACA PZEM PV:
      // Hanya tahan lastValidVPV jika sedang Heavy Load (gangguan EMI inverter maksimal 8 siklus).
      // Jika tidak sedang Heavy Load dan PZEM PV mati (MCB PV dimatikan / Vpv = 0V),
      // JANGAN timpa dengan envVPV dari logger agar Vpv = 0V langsung terdeteksi sebagai masalah!
      bool okPV = readPZEM(pzemPV, vPV, iPV, pPV, ePV);
      if (okPV) {
        pvFailCount = 0;
        lastValidVPV = vPV; lastValidIPV = iPV; lastValidPPV = pPV; lastValidEPV = ePV;
      } else {
        pvFailCount++;
        if (sedangHeavyLoad && lastValidVPV > 20.0 && pvFailCount <= 8) {
          vPV = lastValidVPV; iPV = lastValidIPV; pPV = lastValidPPV; ePV = lastValidEPV;
        } else {
          vPV = 0; iPV = 0; pPV = 0; ePV = lastValidEPV;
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

      // Cek terlebih dahulu apakah siklus ini jadwalnya upload ke Firebase/Spreadsheet
      bool shouldUpload = false;
      String uploadReason = "Normal 5 Menit";

      if (acP > 3500) {
          if (!isHighLoad) { highLoadStartTime = currentMillis; isHighLoad = true; }
          shouldUpload = true;
          uploadReason = (currentMillis - highLoadStartTime >= 5000) ? "Pload > 3.5kW (> 5 detik!)" : "Pload > 3.5kW";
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

      // Evaluasi kondisi PV (naikkan counter streak setiap jadwal rekam/upload agar 1 siklus = 1 baris rekam)
      float dayaPVUntukState = evaluasiKondisiPV(vPV, iPV, pPV, vBat, socBattery, isnan(acP) ? 0 : acP, jamSekarang, shouldUpload);

      // ==============================================================
      // LOGIKA KONTROL MDP (TETAP 24 STATE)
      // ==============================================================
      if (sensorSuhuOK && tempC >= BATTERY_TEMP_HIGH) {
        prosesProteksiSuhu(tempC);
      }
      else if (okBat && !isnan(acP)) { 
        proteksiSuhuAktif = false;
        statusProteksiSuhu = "Normal";

        StateSoC sSoC = tentukanStateSoCHisteresis(socBattery);
        String labelSoC = (sSoC == KRITIS) ? "Kritis" : (sSoC == RENDAH) ? "Rendah" : (sSoC == AMAN) ? "Aman" : "Penuh";

        StatePV sPV; String labelPV;
        if (dayaPVUntukState < 50.0)         { sPV = GELAP;  labelPV = "Gelap"; } 
        else if (dayaPVUntukState <= 800.0)  { sPV = SEDANG; labelPV = "Sedang"; } 
        else                                 { sPV = TERANG; labelPV = "Terang"; }

        StateBeban sBeban; String labelBeban;
        if (acP < 500.0) { sBeban = RINGAN; labelBeban = "Ringan"; } 
        else             { sBeban = BERAT;  labelBeban = "Berat"; }

        mdpStateAktual = labelSoC + "_" + labelPV + "_" + labelBeban;

        if (loadSheddingLocked) {
          bool masihSiangBelumSore = (jamSekarang >= JAM_MULAI_SIANG && jamSekarang < JAM_BATAS_SORE);
          bool matahariCerah       = (sPV >= SEDANG && dayaPVUntukState >= BATAS_PV_CERAH_W && statusKondisiPV.indexOf("Shading") < 0 && statusKondisiPV.indexOf("MAINTENANCE") < 0);
          bool bateraiAman         = (sSoC >= AMAN);

          if (masihSiangBelumSore && matahariCerah && bateraiAman) {
            loadSheddingLocked = false;
            Action keputusan = policyTable[sSoC][sPV][sBeban];
            eksekusiTindakanMDP(keputusan);
          } else {
            eksekusiTindakanMDP(A4_LOADSHEDDING);
            mdpActionAktual = "A4_LOADSHEDDING";
          }
        } 
        else {
          Action keputusan = policyTable[sSoC][sPV][sBeban];
          eksekusiTindakanMDP(keputusan);
          if (keputusan == A4_LOADSHEDDING) loadSheddingLocked = true;
        }
      }
      else {
        mdpStateAktual = "Sensor_Error"; 
        mdpActionAktual = "Hold/Idle";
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