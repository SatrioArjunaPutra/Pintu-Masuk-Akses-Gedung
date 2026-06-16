#define BLYNK_TEMPLATE_ID "TMPL6kXX2j90F"
#define BLYNK_TEMPLATE_NAME "KENDALI AKSES GEDUNG PT INTI"
#define BLYNK_AUTH_TOKEN "PDx1I4t26A-3UWR9LMgZfs_4bxZC5ARu"

#include <HTTPClient.h>
#include <SPI.h>
#include <MFRC522.h>
#include <WiFi.h>
#include <BlynkSimpleEsp32.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>
#include <Keypad.h>
#include <time.h>

// ==============================
// NTP / JADWAL OPERASIONAL
// ==============================
const char* NTP_SERVER     = "pool.ntp.org";
const long  GMT_OFFSET_SEC = 7 * 3600;  // WIB (UTC+7)
const int   DST_OFFSET_SEC = 0;

const int JAM_BUKA  = 8;   // 08:00
const int JAM_TUTUP = 17;  // 17:00

// Flag status jam operasional (diakses banyak task -> volatile)
volatile bool dalamJamOperasional = true;

// ==============================
// RFID
// ==============================
#define SS_PIN 5
#define RST_PIN 4
MFRC522 rfid(SS_PIN, RST_PIN);

// ==============================
// PIN LAIN
// ==============================
const int pinServo = 2;
const int buzzer   = 13;

// ==============================
// EMERGENCY BUTTON
// ==============================
#define EMERGENCY_PIN 16

// ==============================
// WIFI & BLYNK
// ==============================
char auth[] = BLYNK_AUTH_TOKEN;
char ssid[] = "Wokwi-GUEST";
char pass[] = "";

const char* SUPABASE_URL = "https://rlyeguuqzwdmgqfeuqbz.supabase.co/rest/v1/";
const char* SUPABASE_KEY = "sb_publishable_kp3zYvgS7naWN3q8yWnU3A_Ag3pCFov";

// ==============================
// LCD & SERVO (Virtual Peripherals)
// ==============================
LiquidCrystal_I2C lcd(0x27, 16, 2);
Servo gate;

BlynkTimer timer;

// ==============================
// KEYPAD 4x4
// ==============================
const byte ROWS = 4;
const byte COLS = 4;

char keys[ROWS][COLS] = {
  {'1','2','3','A'},
  {'4','5','6','B'},
  {'7','8','9','C'},
  {'*','0','#','D'}
};

byte rowPins[ROWS] = {14, 27, 26, 25};
byte colPins[COLS] = {33, 32, 15, 12};

Keypad keypad = Keypad(makeKeymap(keys), rowPins, colPins, ROWS, COLS);

// ==============================
// DATA RFID
// ==============================
String masterCards[] = {
  "01 02 03 04",
  "11 22 33 44",
  "55 66 77 88",
  "AA BB CC DD"
};

String memberNames[] = {
  "Member 1",
  "Member 2",
  "Member 3",
  "Member 4"
};

String memberPins[] = {
  "1234",
  "5678",
  "1111",
  "9999"
};

// ==============================
// FREERTOS HANDLES
// ==============================
QueueHandle_t     queueUID;
QueueHandle_t     queueResult;
SemaphoreHandle_t lcdMutex;
TaskHandle_t      emergencyTaskHandle = NULL;

// Flag state gate emergency
volatile bool emergencyGateOpen = false;
// Flag ISR sudah diproses (cegah double trigger)
volatile bool isrHandled = true;

// ==============================
// STRUCT DATA ANTAR TASK
// ==============================
typedef struct {
  int    memberIndex;
  String uid;
} UidMessage;

typedef struct {
  bool   granted;
  String name;
  String reason;
} ResultMessage;

// ==============================
// ISR TOMBOL DARURAT (GPIO16)
// Pakai Task Notification + flag isrHandled
// agar tidak double trigger
// ==============================
volatile unsigned long lastInterruptTime = 0;

void IRAM_ATTR emergencyISR()
{
  if (emergencyTaskHandle == NULL) return;

  unsigned long now = millis();
  if (now - lastInterruptTime < 800) return;
  if (!isrHandled) return;
  lastInterruptTime = now;
  isrHandled = false;

  BaseType_t xHigherPriorityTaskWoken = pdFALSE;
  vTaskNotifyGiveFromISR(emergencyTaskHandle, &xHigherPriorityTaskWoken);
  if (xHigherPriorityTaskWoken) portYIELD_FROM_ISR();
}

// ==============================
// FUNGSI SUPABASE
// ==============================
String getStatus(String uid)
{
  HTTPClient http;
  String uidEncoded = uid;
  uidEncoded.replace(" ", "%20");
  String url = String(SUPABASE_URL) + "akses_pengguna?uid=eq." + uidEncoded;
  http.begin(url);
  http.addHeader("apikey", SUPABASE_KEY);
  http.addHeader("Authorization", "Bearer " + String(SUPABASE_KEY));
  int code = http.GET();
  Serial.print("HTTP GET Code: "); Serial.println(code);
  String payload = http.getString();
  http.end();
  Serial.println(payload);
  if (payload.indexOf("INSIDE")  >= 0) return "INSIDE";
  if (payload.indexOf("OUTSIDE") >= 0) return "OUTSIDE";
  return "UNKNOWN";
}

bool updateStatus(String uid, String status)
{
  HTTPClient http;
  String uidEncoded = uid;
  uidEncoded.replace(" ", "%20");
  String url = String(SUPABASE_URL) + "akses_pengguna?uid=eq." + uidEncoded;
  http.begin(url);
  http.addHeader("apikey", SUPABASE_KEY);
  http.addHeader("Authorization", "Bearer " + String(SUPABASE_KEY));
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Prefer", "return=minimal");
  String body = "{\"status\":\"" + status + "\"}";
  int code = http.PATCH(body);
  Serial.print("PATCH Code: "); Serial.println(code);
  http.end();
  return (code == 200 || code == 204);
}

// Reset semua member ke OUTSIDE
void updateAllToOutside()
{
  for (int i = 0; i < 4; i++) {
    String s = getStatus(masterCards[i]);
    if (s == "INSIDE") {
      updateStatus(masterCards[i], "OUTSIDE");
      Serial.print("Reset OUTSIDE: ");
      Serial.println(masterCards[i]);
    }
  }
}

// ==============================
// CEK JAM OPERASIONAL
// ==============================
bool cekJamOperasional()
{
  struct tm timeinfo;

  if (!getLocalTime(&timeinfo)) {
    Serial.println("Gagal ambil waktu NTP");
    return true; // fallback: anggap masih dalam jam operasional
  }

  int jamSekarang = timeinfo.tm_hour;

  return (jamSekarang >= JAM_BUKA && jamSekarang < JAM_TUTUP);
}

String getJamString()
{
  struct tm timeinfo;
  char buf[6];

  if (!getLocalTime(&timeinfo)) return "--:--";

  sprintf(buf, "%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min);
  return String(buf);
}

// ==============================
// VERIFIKASI PIN
// ==============================
bool verifyPIN(String correctPin)
{
  String enteredPin = "";

  if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
    lcd.clear();
    lcd.setCursor(0, 0); lcd.print("MASUKKAN PIN");
    lcd.setCursor(0, 1);
    xSemaphoreGive(lcdMutex);
  }

  while (true) {
    char key = keypad.getKey();
    if (key) {
      if (key >= '0' && key <= '9') {
        if (enteredPin.length() < 8) {
          enteredPin += key;
          if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
            lcd.print("*");
            xSemaphoreGive(lcdMutex);
          }
        }
      }
      if (key == '*') {
        enteredPin = "";
        if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
          lcd.setCursor(0, 1);
          lcd.print("                ");
          lcd.setCursor(0, 1);
          xSemaphoreGive(lcdMutex);
        }
      }
      if (key == '#') return enteredPin == correctPin;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ==============================
// TASK 1 : RFID + KEYPAD
// ==============================
void TaskRFID(void *pvParameters)
{
  for (;;) {
    // Jika di luar jam operasional, gerbang tidak menerima akses sama sekali
    if (!dalamJamOperasional) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    if (rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
      String content = "";
      for (byte i = 0; i < rfid.uid.size; i++) {
        content.concat(String(rfid.uid.uidByte[i] < 0x10 ? " 0" : " "));
        content.concat(String(rfid.uid.uidByte[i], HEX));
      }
      content.toUpperCase();
      String readUID = content.substring(1);
      Serial.print("UID : "); Serial.println(readUID);

      int foundIndex = -1;
      for (int i = 0; i < 4; i++) {
        if (readUID == masterCards[i]) { foundIndex = i; break; }
      }

      if (foundIndex >= 0) {
        if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
          lcd.clear();
          lcd.setCursor(0, 0); lcd.print("KARTU VALID");
          lcd.setCursor(0, 1); lcd.print(memberNames[foundIndex]);
          xSemaphoreGive(lcdMutex);
        }
        vTaskDelay(pdMS_TO_TICKS(300));

        bool pinOK = verifyPIN(memberPins[foundIndex]);

        if (pinOK) {
          UidMessage msg;
          msg.memberIndex = foundIndex;
          msg.uid = readUID;
          xQueueSend(queueUID, &msg, portMAX_DELAY);
        } else {
          ResultMessage res;
          res.granted = false;
          res.name    = memberNames[foundIndex];
          res.reason  = "PIN_SALAH";
          xQueueSend(queueResult, &res, portMAX_DELAY);
        }
      } else {
        ResultMessage res;
        res.granted = false;
        res.name    = "UNKNOWN";
        res.reason  = "KARTU_TIDAK_DIKENAL";
        xQueueSend(queueResult, &res, portMAX_DELAY);
      }

      rfid.PICC_HaltA();
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// ==============================
// TASK 2 : SERVER (SUPABASE)
// Cek status OUTSIDE -> update INSIDE
// ==============================
void TaskServer(void *pvParameters)
{
  UidMessage msg;
  for (;;) {
    if (xQueueReceive(queueUID, &msg, portMAX_DELAY) == pdTRUE) {
      String currentStatus = getStatus(msg.uid);
      Serial.println(currentStatus);

      ResultMessage res;
      res.name = memberNames[msg.memberIndex];

      if (currentStatus == "OUTSIDE") {
        updateStatus(msg.uid, "INSIDE");
        res.granted = true;
        res.reason  = "OK";
      } else {
        res.granted = false;
        res.reason  = "SUDAH_MASUK";
      }

      xQueueSend(queueResult, &res, portMAX_DELAY);
    }
  }
}

// ==============================
// TASK 3 : AKTUATOR
// LCD + Servo + Buzzer + Blynk
// ==============================
void TaskAktuator(void *pvParameters)
{
  ResultMessage res;
  for (;;) {
    if (xQueueReceive(queueResult, &res, portMAX_DELAY) == pdTRUE) {
      if (res.granted) {
        if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
          lcd.clear();
          lcd.setCursor(0, 0); lcd.print("AKSES DITERIMA");
          lcd.setCursor(0, 1); lcd.print(res.name);
          xSemaphoreGive(lcdMutex);
        }
        Blynk.virtualWrite(V1, "Masuk: " + res.name);
        Blynk.virtualWrite(V2, "TERBUKA");
        tone(buzzer, 1500, 200);
        gate.write(90);
        vTaskDelay(pdMS_TO_TICKS(2000));
        gate.write(0);
        Blynk.virtualWrite(V2, "MENUTUP");
        vTaskDelay(pdMS_TO_TICKS(300));
        if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
          lcd.clear();
          xSemaphoreGive(lcdMutex);
        }
      } else {
        if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
          lcd.clear();
          lcd.setCursor(0, 0);
          if      (res.reason == "SUDAH_MASUK")        lcd.print("SUDAH MASUK");
          else if (res.reason == "PIN_SALAH")           lcd.print("PIN SALAH");
          else {
            lcd.print("AKSES DITOLAK");
            lcd.setCursor(0, 1); lcd.print("KARTU TDK VALID");
          }
          xSemaphoreGive(lcdMutex);
        }
        Blynk.virtualWrite(V1, "Akses Ditolak: " + res.name + " (" + res.reason + ")");
        if (res.reason == "SUDAH_MASUK") {
          tone(buzzer, 3000, 3000);
          vTaskDelay(pdMS_TO_TICKS(3000));
        } else {
          tone(buzzer, 500, 1000);
          vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
          lcd.clear();
          xSemaphoreGive(lcdMutex);
        }
      }

      // Kembali ke layar utama
      if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
        lcd.setCursor(0, 0); lcd.print("PT INTI CENTER");
        lcd.setCursor(0, 1); lcd.print("TAP YOUR CARD");
        xSemaphoreGive(lcdMutex);
      }
    }
  }
}

// ==============================
// TASK 4 : EMERGENCY (TOGGLE)
// Tekan 1x -> gate BUKA 
// Tekan lagi -> gate TUTUP
// ==============================
void TaskEmergency(void *pvParameters)
{
  for (;;) {
    // Tunggu notifikasi dari ISR
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    // Tandai ISR boleh kirim lagi setelah task selesai proses
    isrHandled = true;

    // Toggle state
    emergencyGateOpen = !emergencyGateOpen;

    if (emergencyGateOpen) {
      // ===== BUKA GATE =====
      gate.write(90);

      if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
        lcd.clear();
        lcd.setCursor(0, 0); lcd.print("!! EMERGENCY !!");
        lcd.setCursor(0, 1); lcd.print("GATE TERBUKA");
        xSemaphoreGive(lcdMutex);
      }

      Blynk.virtualWrite(V1, "EMERGENCY: Gate dibuka manual");
      Blynk.virtualWrite(V2, "TERBUKA (EMERGENCY)");
      tone(buzzer, 2000, 1000);

      updateAllToOutside();

    } else {
      // ===== TUTUP GATE =====
      gate.write(0);

      Blynk.virtualWrite(V1, "EMERGENCY: Gate ditutup");
      Blynk.virtualWrite(V2, "TERTUTUP");
      tone(buzzer, 1000, 300);

      if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
        lcd.clear();
        lcd.setCursor(0, 0); lcd.print("PT INTI CENTER");
        lcd.setCursor(0, 1); lcd.print("TAP YOUR CARD");
        xSemaphoreGive(lcdMutex);
      }
    }
  }
}

// ==============================
// TASK 5 : SCHEDULER
// Cek jam operasional setiap 30 detik,
// update flag dalamJamOperasional dan LCD
// ==============================
void TaskScheduler(void *pvParameters)
{
  bool statusSebelumnya = true;

  for (;;)
  {
    dalamJamOperasional = cekJamOperasional();

    // Hanya update LCD jika status BERUBAH (operasional <-> tutup)
    if (dalamJamOperasional != statusSebelumnya)
    {
      statusSebelumnya = dalamJamOperasional;

      if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
        lcd.clear();
        if (dalamJamOperasional) {
          lcd.setCursor(0, 0); lcd.print("PT INTI CENTER");
          lcd.setCursor(0, 1); lcd.print("TAP YOUR CARD");
        } else {
          lcd.setCursor(0, 0); lcd.print("GEDUNG TUTUP");
          lcd.setCursor(0, 1); lcd.print("Jam: " + getJamString());
        }
        xSemaphoreGive(lcdMutex);
      }

      Blynk.virtualWrite(V1, dalamJamOperasional
                              ? "Gerbang dibuka untuk operasional"
                              : "Gerbang ditutup (di luar jam operasional)");
    }

    vTaskDelay(pdMS_TO_TICKS(30000)); // cek tiap 30 detik
  }
}

// ==============================
// SETUP
// ==============================
void setup()
{
  Serial.begin(115200);

  SPI.begin();
  rfid.PCD_Init();

  gate.attach(pinServo);
  gate.write(0);

  pinMode(buzzer, OUTPUT);

  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print("PT INTI CENTER");
  lcd.setCursor(0, 1); lcd.print("CONNECTING...");

  Blynk.begin(auth, ssid, pass);

  // Sinkronisasi waktu via NTP
  configTime(GMT_OFFSET_SEC, DST_OFFSET_SEC, NTP_SERVER);

  delay(1000);

  // Cek status jam operasional di awal
  dalamJamOperasional = cekJamOperasional();

  lcd.clear();
  if (dalamJamOperasional) {
    lcd.setCursor(0, 0); lcd.print("PT INTI CENTER");
    lcd.setCursor(0, 1); lcd.print("TAP YOUR CARD");
  } else {
    lcd.setCursor(0, 0); lcd.print("GEDUNG TUTUP");
    lcd.setCursor(0, 1); lcd.print("Jam: " + getJamString());
  }

  // Buat Queue, Mutex
  queueUID    = xQueueCreate(5, sizeof(UidMessage));
  queueResult = xQueueCreate(5, sizeof(ResultMessage));
  lcdMutex    = xSemaphoreCreateMutex();

  // Buat semua task dulu sebelum interrupt aktif
  xTaskCreatePinnedToCore(TaskRFID,      "TaskRFID",      8192, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(TaskServer,    "TaskServer",    8192, NULL, 1, NULL, 1);
  xTaskCreatePinnedToCore(TaskAktuator,  "TaskAktuator",  8192, NULL, 1, NULL, 0);
  xTaskCreatePinnedToCore(TaskEmergency, "TaskEmergency", 8192, NULL, 3, &emergencyTaskHandle, 0);
  xTaskCreatePinnedToCore(TaskScheduler, "TaskScheduler", 4096, NULL, 1, NULL, 1);

  // Aktifkan interrupt SETELAH task handle siap
  pinMode(EMERGENCY_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(EMERGENCY_PIN), emergencyISR, FALLING);
}

// ==============================
// LOOP
// ==============================
void loop()
{
  Blynk.run();
  vTaskDelay(pdMS_TO_TICKS(10));
}