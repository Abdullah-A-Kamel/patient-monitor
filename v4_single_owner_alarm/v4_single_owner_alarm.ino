/*
IoT-based remote patient monitoring prototype (ESP32-CAM): heart rate & SpO2 sensing, SOS button, and Telegram alerts with live photos. Educational prototype, not a medical device.
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Preferences.h>
#include <time.h>
#include "MAX30105.h"
#include "spo2_algorithm.h"
#include "esp_camera.h"
#include "esp_task_wdt.h"

// ================= 1. Wi-Fi, Telegram & NTP Settings =================
const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";
String BOTtoken = "YOUR_TELEGRAM_BOT_TOKEN";
String CHAT_ID = "YOUR_CHAT_ID";
String HEARTBEAT_CHAT_ID = ""; // Optional: Set a separate muted channel/chat ID for hourly heartbeats

// Egypt Timezone Rule (EET/EEST DST active)
const char* ntpServer = "pool.ntp.org";
const char* egyptTzRule = "EET-2EEST,M4.5.5/0,M10.5.4/24";

WiFiClientSecure clientTCP;
UniversalTelegramBot bot(BOTtoken, clientTCP);
Preferences preferences;

// ================= 2. Safe Pin Definitions =================
#define I2C_SDA 14
#define I2C_SCL 15
#define SOS_BUTTON 13
#define ALARM_PIN 2       // Connect via NPN transistor (2N2222) + 1k base + 10k pull-down

// ================= 3. AI-Thinker ESP32-CAM Pinout =================
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

// ================= 4. Hardware Health & Single-Owner Alarm State =================
bool cameraOk = false;
bool sensorOk = false;
bool cameraAlertSent = false;
bool sensorAlertSent = false;
unsigned long lastSensorFaultReminder = 0;
bool sensorStallAlertSent = false;
unsigned long sensorStalledSince = 0;

// Single-Owner Alarm Control (Owned exclusively by buttonAndAlarmTask)
volatile unsigned long alarmRequestDurationMs = 0;
volatile bool alarmRequestIsSos = false;
volatile bool alarmWifiLost = false;

// ================= 5. Shared Sensor Variables (Volatile) =================
MAX30105 particleSensor;
#define BUFFER_LENGTH 100
uint32_t irBuffer[BUFFER_LENGTH];
uint32_t redBuffer[BUFFER_LENGTH];

volatile int32_t spo2 = 0;
volatile int8_t validSPO2 = 0;
volatile int32_t heartRate = 0;
volatile int8_t validHeartRate = 0;
volatile bool fingerPresent = false;
volatile unsigned long lastFingerTime = 0;
volatile unsigned long lastValidReadingTime = 0;
volatile unsigned long lastSensorLoopTime = 0;
volatile unsigned long lastCriticalReadingTime = 0;

// Persistent Dynamic Thresholds (Loaded from Flash)
int maxHR = 120;
int minHR = 50;
int minSpO2 = 92;
unsigned long noFingerAlertMs = 300000; // Default 5 minutes
unsigned long pauseAbsentUntil = 0;     // Temporary pause timestamp (/pause)

// SOS, Photo & Offline Event Logging
volatile bool sosRequested = false;
bool sendPhotoFlag = false;
int missedEventsCount = 0;
String lastMissedEventSummary = "";

// Cooldown & Connectivity Timers
unsigned long abnormalStartTime = 0;
unsigned long lastVitalsAlert = 0 - 60000UL;
unsigned long lastCriticalAlert = 0 - 20000UL;
unsigned long lastSosAlert = 0 - 15000UL;
unsigned long lastNoFingerAlert = 0 - 300000UL;
unsigned long lastSignalLossAlert = 0 - 300000UL;
unsigned long lastHeartbeatTime = 0;

unsigned long lastTelegramOk = 0;
unsigned long lastTgCheck = 0;
unsigned long offlineSince = 0;
unsigned long wifiDownSince = 0;
unsigned long lastWifiReconnect = 0;

const unsigned long VITALS_COOLDOWN_MS = 60000;
const unsigned long CRITICAL_COOLDOWN_MS = 20000;
const unsigned long SOS_COOLDOWN_MS = 15000;
const unsigned long SIGNAL_LOSS_COOLDOWN_MS = 300000;
const unsigned long ABNORMAL_HOLD_MS = 15000;
const unsigned long HEARTBEAT_INTERVAL_MS = 3600000;

// ================= 6. Timestamp, Missed Event & Alarm Request Helpers =================
String getFormattedTime() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 50)) {
    return "غير متزامن (Uptime: " + String(millis() / 1000) + "s)";
  }
  char timeStr[32];
  strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeinfo);
  return String(timeStr);
}

void requestTimedAlarm(unsigned long durationMs, bool isSos) {
  alarmRequestIsSos = isSos;
  alarmRequestDurationMs = durationMs;
}

void logMissedEvent(String eventDesc) {
  missedEventsCount++;
  lastMissedEventSummary = "[" + getFormattedTime() + "] " + eventDesc;
}

// ================= 7. Single-Owner Fast Task: Button & Alarm Pin (Core 1) =================
void buttonAndAlarmTask(void *pvParameters) {
  uint8_t held = 0;
  bool beepAck = false;
  bool sosActive = false;
  bool vitalsActive = false;
  unsigned long timerEnd = 0;
  unsigned long beepEnd = 0;

  for (;;) {
    unsigned long now = millis();

    // 1. Pick up new alarm requests from loop() atomically
    unsigned long reqDur = alarmRequestDurationMs;
    if (reqDur > 0) {
      alarmRequestDurationMs = 0;
      if (alarmRequestIsSos) sosActive = true;
      else vitalsActive = true;
      timerEnd = now + reqDur;
    }

    // 2. Rollover-safe expiration checks
    if (timerEnd != 0 && (long)(now - timerEnd) >= 0) {
      timerEnd = 0;
      sosActive = false;
      vitalsActive = false;
    }
    if (beepEnd != 0 && (long)(now - beepEnd) >= 0) {
      beepEnd = 0;
      beepAck = false;
    }

    // 3. SOS Button 1-second hold detection
    if (digitalRead(SOS_BUTTON) == LOW) {
      if (held < 255) held++;
      if (held == 100) { // 100 * 10ms = 1 second
        sosRequested = true;
        beepAck = true;
        beepEnd = now + 150; // 150ms tactile confirmation beep
      }
    } else {
      held = 0;
    }

    // 4. Exclusive write to ALARM_PIN (Zero race condition)
    bool shouldSound = beepAck || sosActive || vitalsActive || alarmWifiLost;
    digitalWrite(ALARM_PIN, shouldSound ? HIGH : LOW);

    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

// ================= 8. Independent Sensor Task (Core 1) =================
void sensorTask(void *pvParameters) {
  if (!sensorOk) {
    vTaskDelete(NULL);
    return;
  }

  for (byte i = 0; i < BUFFER_LENGTH; i++) {
    lastSensorLoopTime = millis();
    while (particleSensor.available() == false) {
      particleSensor.check();
      vTaskDelay(2 / portTICK_PERIOD_MS);
    }
    redBuffer[i] = particleSensor.getRed();
    irBuffer[i] = particleSensor.getIR();
    particleSensor.nextSample();
  }

  int32_t tempSpo2, tempHR;
  int8_t tempValidSpo2, tempValidHR;
  maxim_heart_rate_and_oxygen_saturation(irBuffer, BUFFER_LENGTH, redBuffer, &tempSpo2, &tempValidSpo2, &tempHR, &tempValidHR);

  for (;;) {
    lastSensorLoopTime = millis();

    for (byte i = 25; i < 100; i++) {
      redBuffer[i - 25] = redBuffer[i];
      irBuffer[i - 25] = irBuffer[i];
    }

    for (byte i = 75; i < 100; i++) {
      while (particleSensor.available() == false) {
        particleSensor.check();
        vTaskDelay(2 / portTICK_PERIOD_MS);
      }
      redBuffer[i] = particleSensor.getRed();
      irBuffer[i] = particleSensor.getIR();
      particleSensor.nextSample();
    }

    if (irBuffer[99] > 50000) {
      if (!fingerPresent) {
        lastValidReadingTime = millis();
      }
      fingerPresent = true;
      lastFingerTime = millis();

      maxim_heart_rate_and_oxygen_saturation(irBuffer, BUFFER_LENGTH, redBuffer, &tempSpo2, &tempValidSpo2, &tempHR, &tempValidHR);

      if (tempValidHR && tempHR > 10 && tempHR < 240) {
        heartRate = tempHR;
        validHeartRate = 1;
        lastValidReadingTime = millis();
      } else {
        validHeartRate = 0;
      }

      if (tempValidSpo2 && tempSpo2 >= 40 && tempSpo2 <= 100) {
        spo2 = tempSpo2;
        validSPO2 = 1;
        lastValidReadingTime = millis();
        if (tempSpo2 <= 70) {
          lastCriticalReadingTime = millis();
        }
      } else {
        validSPO2 = 0;
      }
    } else {
      if (millis() - lastFingerTime > 3000) {
        fingerPresent = false;
        heartRate = 0;
        spo2 = 0;
        validHeartRate = 0;
        validSPO2 = 0;
      }
    }
    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

// ================= 9. Safe Camera Initialization =================
bool configInitCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY; // Reduces sensor heat during 24/7 operation

  if (psramFound()) {
    config.frame_size = FRAMESIZE_SVGA;
    config.jpeg_quality = 12;
    config.fb_count = 2;
    config.fb_location = CAMERA_FB_IN_PSRAM;
  } else {
    config.frame_size = FRAMESIZE_VGA;
    config.jpeg_quality = 15;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_DRAM;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed with error 0x%x\n", err);
    return false;
  }
  return true;
}

// ================= 10. Memory-Safe Photo Upload =================
bool sendPhotoTelegram() {
  if (!cameraOk) return false;

  const char* myDomain = "api.telegram.org";
  bool success = false;

  camera_fb_t * fb = esp_camera_fb_get();
  if (fb) esp_camera_fb_return(fb);

  fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("Camera capture failed");
    return false;
  }

  if (clientTCP.connect(myDomain, 443)) {
    String head = "--PatientMonitorBoundary\r\nContent-Disposition: form-data; name=\"chat_id\"; \r\n\r\n" + CHAT_ID + "\r\n--PatientMonitorBoundary\r\nContent-Disposition: form-data; name=\"photo\"; filename=\"patient.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n";
    String tail = "\r\n--PatientMonitorBoundary--\r\n";

    size_t imageLen = fb->len;
    size_t totalLen = imageLen + head.length() + tail.length();

    clientTCP.println("POST /bot" + BOTtoken + "/sendPhoto HTTP/1.1");
    clientTCP.println("Host: " + String(myDomain));
    clientTCP.println("Content-Length: " + String(totalLen));
    clientTCP.println("Content-Type: multipart/form-data; boundary=PatientMonitorBoundary");
    clientTCP.println();
    clientTCP.print(head);

    size_t sent = 0;
    while (sent < fb->len) {
      size_t chunk = min((size_t)1024, fb->len - sent);
      clientTCP.write(fb->buf + sent, chunk);
      sent += chunk;
    }
    clientTCP.print(tail);

    long startTimer = millis();
    while ((millis() - startTimer) < 10000) {
      if (clientTCP.available()) {
        String response = clientTCP.readStringUntil('\n');
        if (response.indexOf("200 OK") != -1) {
          success = true;
          lastTelegramOk = millis();
        }
        break;
      }
      delay(50);
    }
    clientTCP.stop();
  }

  esp_camera_fb_return(fb);
  return success;
}

// ================= 11. Reliable & Silent Alert Helpers =================
bool sendAlertReliable(String message) {
  if (WiFi.status() != WL_CONNECTED) return false;
  for (int attempt = 0; attempt < 3; attempt++) {
    esp_task_wdt_reset();
    if (bot.sendMessage(CHAT_ID, message, attempt == 2 ? "" : "Markdown")) {
      lastTelegramOk = millis();
      return true;
    }
    delay(500);
  }
  return false;
}

bool sendSilentHeartbeat(String message) {
  if (WiFi.status() != WL_CONNECTED) return false;
  String targetChat = (HEARTBEAT_CHAT_ID.length() > 0) ? HEARTBEAT_CHAT_ID : CHAT_ID;

  DynamicJsonDocument payload(1024);
  payload["chat_id"] = targetChat;
  payload["text"] = message;
  payload["disable_notification"] = true;

  String response = bot.sendPostMessage(payload.as<JsonObject>(), false);
  if (response.indexOf("\"ok\":true") != -1) {
    lastTelegramOk = millis();
    return true;
  }
  return false;
}

// ================= 12. Telegram Command Handler =================
void handleNewMessages(int numNewMessages) {
  lastTelegramOk = millis();
  for (int i = 0; i < numNewMessages; i++) {
    String chat_id = String(bot.messages[i].chat_id);
    if (chat_id != CHAT_ID) continue;

    String text = bot.messages[i].text;

    if (text == "/photo") {
      if (!cameraOk) {
        bot.sendMessage(CHAT_ID, "❌ عذراً، وحدة الكاميرا معطلة حالياً.", "");
      } else {
        bot.sendMessage(CHAT_ID, "📸 جاري التقاط صورة حية للمريض...", "");
        sendPhotoFlag = true;
      }
    }
    else if (text == "/status") {
      bool sensorStalled = sensorOk && (millis() - lastSensorLoopTime > 5000);
      String report = "🏥 *تقرير حالة المريض:*\n";
      report += "🕒 الوقت: " + getFormattedTime() + "\n";

      if (!sensorOk || sensorStalled) {
        report += "❌ *خطأ:* مستشعر النبض معطل أو منفصل!\n";
      } else if (fingerPresent) {
        unsigned long ageSec = (millis() - lastValidReadingTime) / 1000;
        if (heartRate > 0 || spo2 > 0) {
          report += "❤️ النبض: *" + String(heartRate) + "* BPM (" + (validHeartRate ? "صالح" : "غير مستقر") + ")\n";
          report += "🫁 الأكسجين (SpO2): *" + String(spo2) + "%* (" + (validSPO2 ? "صالح" : "غير مستقر") + ")\n";
          report += "⏱️ عمر القراءة: قبل " + String(ageSec) + " ثانية\n";
        } else {
          report += "⏳ جاري تحليل الإشارة (منذ " + String(ageSec) + " ثانية)...\n";
        }
      } else {
        unsigned long absentMins = (millis() - lastFingerTime) / 60000;
        report += "⚠️ *لا يوجد إصبع على المستشعر* (منذ " + String(absentMins) + " دقيقة).\n";
        if (pauseAbsentUntil > 0 && (long)(pauseAbsentUntil - millis()) > 0) {
          report += "⏸️ تنبيه الغياب متوقف مؤقتاً لمدة " + String((pauseAbsentUntil - millis()) / 60000) + " دقيقة متبقية.\n";
        }
      }

      report += "📷 الكاميرا: " + String(cameraOk ? "تعمل ✅" : "معطلة ❌") + "\n";
      report += "📶 الواي فاي: " + String(WiFi.RSSI()) + " dBm\n";
      report += "🧠 الذاكرة الحرة (Heap): " + String(ESP.getFreeHeap() / 1024) + " KB\n";
      report += "⚙️ الحدود: النبض (" + String(minHR) + "-" + String(maxHR) + ") | الأكسجين (>" + String(minSpO2) + "%) | الغياب (" + String(noFingerAlertMs / 60000) + " دقيقة)";
      bot.sendMessage(CHAT_ID, report, "Markdown");
    }
    else if (text.startsWith("/pause ")) {
      int mins = text.substring(7).toInt();
      if (mins >= 1 && mins <= 180) {
        pauseAbsentUntil = millis() + ((unsigned long)mins * 60000UL);
        bot.sendMessage(CHAT_ID, "⏸️ تم إيقاف تنبيه عدم المراقبة مؤقتاً لمدة " + String(mins) + " دقيقة (للوجبات أو الاستحمام).", "");
      } else {
        bot.sendMessage(CHAT_ID, "❌ أدخل مدة صحيحة بالدقائق (من 1 إلى 180).", "");
      }
    }
    else if (text == "/resume") {
      pauseAbsentUntil = 0;
      bot.sendMessage(CHAT_ID, "▶️ تم استئناف تنبيهات عدم المراقبة فوراً.", "");
    }
    else if (text.startsWith("/set_hr ")) {
      int firstSpace = text.indexOf(' ');
      int secondSpace = text.indexOf(' ', firstSpace + 1);
      if (secondSpace > 0) {
        int lo = text.substring(firstSpace + 1, secondSpace).toInt();
        int hi = text.substring(secondSpace + 1).toInt();
        if (lo >= 30 && hi <= 220 && lo < hi) {
          minHR = lo;
          maxHR = hi;
          preferences.putInt("minHR", minHR);
          preferences.putInt("maxHR", maxHR);
          bot.sendMessage(CHAT_ID, "✅ تم حفظ حدود النبض: من " + String(minHR) + " إلى " + String(maxHR), "");
        } else {
          bot.sendMessage(CHAT_ID, "❌ قيم غير صالحة! (الحد الأدنى >= 30 والأعلى <= 220).", "");
        }
      }
    }
    else if (text.startsWith("/set_spo2 ")) {
      int val = text.substring(10).toInt();
      if (val >= 80 && val <= 98) {
        minSpO2 = val;
        preferences.putInt("minSpO2", minSpO2);
        bot.sendMessage(CHAT_ID, "✅ تم حفظ الحد الأدنى للأكسجين: " + String(minSpO2) + "%", "");
      } else {
        bot.sendMessage(CHAT_ID, "❌ قيمة غير صالحة! أدخل رقماً بين 80 و 98.", "");
      }
    }
    else if (text.startsWith("/set_absent ")) {
      int mins = text.substring(12).toInt();
      if (mins >= 1 && mins <= 60) {
        noFingerAlertMs = (unsigned long)mins * 60000UL;
        preferences.putULong("absentMs", noFingerAlertMs);
        bot.sendMessage(CHAT_ID, "✅ تم ضبط تنبيه إزالة الإصبع بعد: " + String(mins) + " دقيقة.", "");
      } else {
        bot.sendMessage(CHAT_ID, "❌ أدخل مدة صحيحة بالدقائق (من 1 إلى 60).", "");
      }
    }
    else if (text == "/start") {
      String welcome = "مرحباً بك في نظام المراقبة الطبية المطور (v4) 🏥\n\n";
      welcome += "الأوامر المتاحة:\n";
      welcome += "/status - تقرير النبض والأكسجين والذاكرة\n";
      welcome += "/photo - تصوير المريض فوراً مع القراءات\n";
      welcome += "/pause [mins] - إيقاف تنبيه غياب الإصبع مؤقتاً\n";
      welcome += "/resume - استئناف تنبيه غياب الإصبع\n";
      welcome += "/set_hr [min] [max] - تعديل وحفظ حدود النبض\n";
      welcome += "/set_spo2 [min] - تعديل وحفظ حد الأكسجين\n";
      welcome += "/set_absent [mins] - تعديل مهلة تنبيه غياب الإصبع";
      bot.sendMessage(CHAT_ID, welcome, "");
    }
  }
}

// ================= 13. Main Setup =================
void setup() {
  Serial.begin(115200);
  pinMode(SOS_BUTTON, INPUT_PULLUP);
  pinMode(ALARM_PIN, OUTPUT);
  digitalWrite(ALARM_PIN, LOW);

  preferences.begin("patient_mon", false);
  minHR = preferences.getInt("minHR", 50);
  maxHR = preferences.getInt("maxHR", 120);
  minSpO2 = preferences.getInt("minSpO2", 92);
  noFingerAlertMs = preferences.getULong("absentMs", 300000);

  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = 60000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_reconfigure(&wdt_config);
  esp_task_wdt_add(NULL);

  // Start Single-Owner Button & Alarm Task on Core 1
  xTaskCreatePinnedToCore(buttonAndAlarmTask, "BtnAlarmTask", 2048, NULL, 3, NULL, 1);

  cameraOk = configInitCamera();

  // Use Standard I2C speed (100kHz) for higher noise immunity on breadboard wires
  Wire.begin(I2C_SDA, I2C_SCL);
  if (particleSensor.begin(Wire, I2C_SPEED_STANDARD)) {
    sensorOk = true;
    lastSensorLoopTime = millis();
    particleSensor.setup(60, 4, 2, 100, 411, 4096);
    xTaskCreatePinnedToCore(sensorTask, "SensorTask", 8192, NULL, 2, NULL, 1);
  } else {
    Serial.println("Warning: MAX30102 not found!");
  }

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);
  clientTCP.setCACert(TELEGRAM_CERTIFICATE_ROOT);
  clientTCP.setTimeout(10);

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 15000) {
    delay(500);
    esp_task_wdt_reset();
  }

  if (WiFi.status() == WL_CONNECTED) {
    // Configure Egypt DST Timezone and wait up to 5s for NTP sync
    configTzTime(egyptTzRule, ntpServer);
    struct tm timeinfo;
    getLocalTime(&timeinfo, 5000);

    if (bot.getMe()) lastTelegramOk = millis();

    String bootMsg = "✅ *تم تشغيل نظام مراقبة المريض (v4).*\n🕒 " + getFormattedTime() + "\n";
    bootMsg += "🧠 الذاكرة الحرة: " + String(ESP.getFreeHeap() / 1024) + " KB\n";
    if (!cameraOk) bootMsg += "⚠️ *تحذير:* فشل تهيئة الكاميرا!\n";
    if (!sensorOk) bootMsg += "⚠️ *تحذير:* مستشعر النبض (MAX30102) غير متصل!\n";

    if (sendAlertReliable(bootMsg)) {
      if (!cameraOk) cameraAlertSent = true;
      if (!sensorOk) {
        sensorAlertSent = true;
        lastSensorFaultReminder = millis();
      }
      lastHeartbeatTime = millis();
    }
  } else {
    offlineSince = millis();
    wifiDownSince = millis();
  }
}

// ================= 14. Main Loop (Core 1) =================
void loop() {
  esp_task_wdt_reset();

  // Safe Heap Protection: Check only after 10 minutes uptime, threshold 16KB, never during pending SOS
  if (millis() > 600000 && !sosRequested && ESP.getFreeHeap() < 16384) {
    sendAlertReliable("🔄 *إعادة تشغيل وقائية:* انخفاض الذاكرة الحرة لتحسين استقرار النظام.");
    delay(1000);
    ESP.restart();
  }

  // A. End-to-End Connectivity & Wi-Fi Watchdog
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiDownSince == 0) wifiDownSince = millis();
    if (millis() - lastWifiReconnect > 30000) {
      WiFi.reconnect();
      lastWifiReconnect = millis();
    }
    // Reboot ONLY if Wi-Fi itself is disconnected > 10 minutes AND no SOS is pending
    if (millis() - wifiDownSince > 600000 && !sosRequested) {
      ESP.restart();
    }
  } else {
    wifiDownSince = 0;
    if (millis() - lastTgCheck > 60000) {
      lastTgCheck = millis();
      if (bot.getMe()) {
        lastTelegramOk = millis();
      } else {
        WiFi.reconnect(); // Reconnect if router is up but internet/Telegram is stalled
      }
    }
  }

  bool isOnline = (WiFi.status() == WL_CONNECTED) && (millis() - lastTelegramOk < 180000);

  if (!isOnline) {
    if (offlineSince == 0) offlineSince = millis();
    // Sound local alarm only after 2 full minutes of confirmed outage
    if (millis() - offlineSince > 120000) {
      alarmWifiLost = true;
    }
  } else {
    if (offlineSince != 0) {
      unsigned long outageDuration = millis() - offlineSince;
      offlineSince = 0;
      alarmWifiLost = false;
      configTzTime(egyptTzRule, ntpServer);

      if (outageDuration > 120000 || missedEventsCount > 0) {
        String recoveryMsg = "🌐 *عاد الاتصال بالإنترنت وتليجرام.*\n🕒 " + getFormattedTime();
        if (missedEventsCount > 0) {
          recoveryMsg += "\n📋 *ملخص أحداث وقعت أثناء الانقطاع (" + String(missedEventsCount) + "):*\n" + lastMissedEventSummary;
          missedEventsCount = 0;
          lastMissedEventSummary = "";
        }
        sendAlertReliable(recoveryMsg);
      }
    }

    // Deferred & Hourly Hardware Fault Reminders
    if (!cameraOk && !cameraAlertSent) {
      if (sendAlertReliable("⚠️ *تنبيه عطل:* فشل تشغيل الكاميرا منذ الإقلاع.")) cameraAlertSent = true;
    }
    if (!sensorOk && (!sensorAlertSent || (millis() - lastSensorFaultReminder > 3600000))) {
      if (sendAlertReliable("⚠️ *تذكير بعطل:* مستشعر النبض (MAX30102) غير متصل!")) {
        sensorAlertSent = true;
        lastSensorFaultReminder = millis();
      }
    }

    // Hourly Silent Heartbeat
    if (millis() - lastHeartbeatTime > HEARTBEAT_INTERVAL_MS) {
      String hb = "💓 نبضة حياة (Heartbeat): النظام يعمل بشكل طبيعي.\n🕒 " + getFormattedTime() + " | الذاكرة: " + String(ESP.getFreeHeap() / 1024) + " KB";
      if (sendSilentHeartbeat(hb)) {
        lastHeartbeatTime = millis();
      }
    }
  }

  // B. Detect I2C Sensor Stall During Runtime & Self-Recover after 60s
  bool sensorStalled = sensorOk && (millis() - lastSensorLoopTime > 5000);
  if (sensorStalled) {
    if (sensorStalledSince == 0) sensorStalledSince = millis();
    fingerPresent = false;
    heartRate = 0;
    spo2 = 0;
    validHeartRate = 0;
    validSPO2 = 0;

    if (!sensorStallAlertSent) {
      requestTimedAlarm(4000, false);
      String stallMsg = "❌ *عطل طارئ في المستشعر:* توقفت استجابة مستشعر النبض (انفصال سلك I2C).\n🕒 " + getFormattedTime();
      if (isOnline && sendAlertReliable(stallMsg)) {
        sensorStallAlertSent = true;
      } else if (!isOnline) {
        logMissedEvent("توقف استجابة مستشعر النبض (I2C Stall)");
        sensorStallAlertSent = true;
      }
    }

    // Auto-reboot after 60s of continuous I2C stall to reset bus (unless SOS is pending)
    if (millis() - sensorStalledSince > 60000 && !sosRequested) {
      ESP.restart();
    }
  } else {
    sensorStalledSince = 0;
    sensorStallAlertSent = false;
  }

  // C. Reliable SOS Handling
  if (sosRequested) {
    if (millis() - lastSosAlert >= SOS_COOLDOWN_MS) {
      requestTimedAlarm(4000, true);

      String msg = "🚨 *استغاثة عاجلة (SOS)!* المريض يطلب المساعدة الآن.\n";
      msg += "🕒 الوقت: " + getFormattedTime() + "\n";
      if (sensorOk && !sensorStalled && fingerPresent && (heartRate > 0 || spo2 > 0)) {
        msg += "❤️ النبض: " + String(heartRate) + " | 🫁 الأكسجين: " + String(spo2) + "%";
      } else {
        msg += "⚠️ لا تتوفر قراءة إصبع حالياً.";
      }

      if (sendAlertReliable(msg)) {
        sosRequested = false;
        lastSosAlert = millis();
        if (cameraOk) sendPhotoTelegram();
      } else {
        requestTimedAlarm(8000, true);
      }
    } else {
      sosRequested = false;
    }
  }

  // D. Vitals Monitoring (Fresh Critical Reading, Deduplicated Normal Alert, Actual Absence Duration)
  if (sensorOk && !sensorStalled && fingerPresent) {
    lastNoFingerAlert = millis();
    pauseAbsentUntil = 0; // Automatically resume absence monitoring when finger returns

    // 1. Critical Low SpO2 (<= 70%) must have occurred within the last 5 seconds
    if (lastCriticalReadingTime > 0 && (millis() - lastCriticalReadingTime < 5000)) {
      if (millis() - lastCriticalAlert >= CRITICAL_COOLDOWN_MS) {
        lastCriticalReadingTime = 0;
        requestTimedAlarm(4000, false);
        String critMsg = "🚨 *تحذير حرج جداً!* انخفاض شديد في الأكسجين (*" + String(spo2) + "%*) أو خلل في تثبيت المستشعر!\n🕒 " + getFormattedTime();
        if (isOnline && sendAlertReliable(critMsg)) {
          lastCriticalAlert = millis();
          if (cameraOk) sendPhotoTelegram();
        } else if (!isOnline) {
          logMissedEvent("انخفاض حرج في الأكسجين (" + String(spo2) + "%)");
          lastCriticalAlert = millis();
        }
      }
    }

    // 2. Signal Loss Alert (> 60s without valid reading)
    if (millis() - lastValidReadingTime > 60000 && (millis() - lastSignalLossAlert >= SIGNAL_LOSS_COOLDOWN_MS)) {
      if (isOnline && sendAlertReliable("⚠️ *تنبيه إشارة:* الإصبع موضوع منذ أكثر من دقيقة دون قراءة مستقرة. يرجى إعادة ضبط الإصبع.")) {
        lastSignalLossAlert = millis();
      }
    }

    // 3. Persistent Abnormal Thresholds (Suppressed if a Critical Alert fired within last 60s)
    bool hrBad   = validHeartRate && (heartRate > maxHR || heartRate < minHR);
    bool spo2Bad = validSPO2 && (spo2 < minSpO2);
    bool isAbnormal = hrBad || spo2Bad;

    if (isAbnormal) {
      if (abnormalStartTime == 0) {
        abnormalStartTime = millis();
      } else if (millis() - abnormalStartTime >= ABNORMAL_HOLD_MS) {
        bool recentCritical = (millis() - lastCriticalAlert < 60000);
        if (!recentCritical && (millis() - lastVitalsAlert >= VITALS_COOLDOWN_MS)) {
          requestTimedAlarm(4000, false);
          String alertMsg = "⚠️ *تحذير طبي مستمر!* اضطراب في المؤشرات الحيوية:\n";
          alertMsg += "🕒 " + getFormattedTime() + "\n";
          if (validHeartRate) alertMsg += "❤️ النبض: *" + String(heartRate) + "* BPM\n";
          if (validSPO2)      alertMsg += "🫁 الأكسجين: *" + String(spo2) + "%*";

          if (isOnline && sendAlertReliable(alertMsg)) {
            lastVitalsAlert = millis();
            if (cameraOk) sendPhotoTelegram();
          } else if (!isOnline) {
            logMissedEvent("اضطراب مؤشرات (نبض: " + String(heartRate) + "، أكسجين: " + String(spo2) + "%)");
            lastVitalsAlert = millis();
          }
        }
      }
    } else {
      abnormalStartTime = 0;
    }
  } else if (sensorOk && !sensorStalled && !fingerPresent) {
    abnormalStartTime = 0;
    bool isPaused = (pauseAbsentUntil > 0 && (long)(pauseAbsentUntil - millis()) > 0);
    unsigned long actualAbsentMs = millis() - lastFingerTime;

    if (!isPaused && actualAbsentMs > noFingerAlertMs && (millis() - lastNoFingerAlert >= noFingerAlertMs)) {
      unsigned long actualAbsentMins = actualAbsentMs / 60000;
      String absentMsg = "⚠️ *تنبيه عدم المراقبة:* لم يتم رصد إصبع المريض منذ *" + String(actualAbsentMins) + "* دقيقة.\n🕒 " + getFormattedTime();
      if (isOnline && sendAlertReliable(absentMsg)) {
        lastNoFingerAlert = millis();
      } else if (!isOnline) {
        logMissedEvent("غياب الإصبع عن المستشعر لمدة " + String(actualAbsentMins) + " دقيقة");
        lastNoFingerAlert = millis();
      }
    }
  }

  // E. Manual Photo Command (/photo)
  if (sendPhotoFlag && WiFi.status() == WL_CONNECTED) {
    sendPhotoFlag = false;
    if (sendPhotoTelegram()) {
      String caption = "🕒 " + getFormattedTime() + "\n";
      caption += (sensorOk && !sensorStalled && fingerPresent) ? ("❤️ النبض: " + String(heartRate) + " BPM | 🫁 الأكسجين: " + String(spo2) + "%") : "⚠️ لا يوجد إصبع على المستشعر حالياً.";
      bot.sendMessage(CHAT_ID, caption, "");
    } else {
      bot.sendMessage(CHAT_ID, "❌ تعذر إرسال الصورة، يرجى المحاولة مرة أخرى.", "");
    }
  }

  // F. Poll Incoming Telegram Commands
  static unsigned long lastBotCheck = 0;
  if (WiFi.status() == WL_CONNECTED && (millis() - lastBotCheck > 1500)) {
    int numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    while (numNewMessages) {
      handleNewMessages(numNewMessages);
      numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    }
    lastBotCheck = millis();
  }

  delay(10);
}


























































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































/*
 * Author: عبدالله أحمد كامل
 * Student ID: 26030201
 * Created: 2026-11-15
 * Copyright (c) 2026. All rights reserved.
 * Unauthorized copying or submission of this code is prohibited.
 * Any use or modification—whether manual or AI-assisted—is prohibited without written permission from the owner.
 */
