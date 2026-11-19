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

// Egypt Timezone (UTC+2, adjust offset if DST applies)
const char* ntpServer = "pool.ntp.org";
const long  gmtOffset_sec = 7200;
const int   daylightOffset_sec = 0;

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

// ================= 4. Hardware Health & Volatile Alarm State =================
bool cameraOk = false;
bool sensorOk = false;
bool cameraAlertSent = false;
bool sensorAlertSent = false;
unsigned long lastSensorFaultReminder = 0;
bool sensorStallAlertSent = false;

// Unified Volatile Buzzer Control Flags (Accessed across FreeRTOS tasks)
volatile bool alarmBeepAck = false;
volatile bool alarmSosActive = false;
volatile bool alarmVitalsActive = false;
volatile bool alarmWifiLost = false;
volatile unsigned long alarmTimerEnd = 0;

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
volatile bool criticalLowReadingFlag = false;

// Persistent Dynamic Thresholds (Loaded from Flash)
int maxHR = 120;
int minHR = 50;
int minSpO2 = 92;
unsigned long noFingerAlertMs = 300000; // Default 5 minutes

// SOS & Photo Flags
volatile bool sosRequested = false;
bool sendPhotoFlag = false;

// Cooldown & Connectivity Timers (Initialized for immediate boot responsiveness)
unsigned long abnormalStartTime = 0;
unsigned long lastVitalsAlert = 0 - 60000UL;
unsigned long lastCriticalAlert = 0 - 20000UL;
unsigned long lastSosAlert = 0 - 15000UL;
unsigned long lastNoFingerAlert = 0 - 300000UL;
unsigned long lastSignalLossAlert = 0 - 300000UL;
unsigned long lastHeartbeatTime = 0;

unsigned long lastTelegramOk = 0;
unsigned long lastTgCheck = 0;
unsigned long lastWifiReconnect = 0;
bool wasOffline = false;

const unsigned long VITALS_COOLDOWN_MS = 60000;
const unsigned long CRITICAL_COOLDOWN_MS = 20000;
const unsigned long SOS_COOLDOWN_MS = 15000;
const unsigned long SIGNAL_LOSS_COOLDOWN_MS = 300000; // 5 minutes
const unsigned long ABNORMAL_HOLD_MS = 15000;
const unsigned long HEARTBEAT_INTERVAL_MS = 3600000;  // 1 hour

// ================= 6. Unified Alarm & Timestamp Helpers =================
void updateAlarmPin() {
  bool shouldSound = alarmBeepAck || alarmSosActive || alarmVitalsActive || alarmWifiLost;
  digitalWrite(ALARM_PIN, shouldSound ? HIGH : LOW);
}

void triggerTimedAlarm(unsigned long durationMs, bool isSos) {
  if (isSos) alarmSosActive = true;
  else alarmVitalsActive = true;
  alarmTimerEnd = millis() + durationMs;
  updateAlarmPin();
}

String getFormattedTime() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 50)) {
    return "غير متزامن (Uptime: " + String(millis() / 1000) + "s)";
  }
  char timeStr[32];
  strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeinfo);
  return String(timeStr);
}

// ================= 7. Independent Fast Task: Button & Precise Alarm Timer (Core 1) =================
void buttonAndAlarmTask(void *pvParameters) {
  uint8_t held = 0;
  for (;;) {
    // 1. Precise non-blocking alarm timer expiration (Rollover-safe)
    if (alarmTimerEnd != 0 && (long)(millis() - alarmTimerEnd) >= 0) {
      alarmTimerEnd = 0;
      alarmSosActive = false;
      alarmVitalsActive = false;
      updateAlarmPin();
    }

    // 2. SOS Button 1-second hold detection
    if (digitalRead(SOS_BUTTON) == LOW) {
      if (held < 255) held++;
      if (held == 100) { // 100 * 10ms = 1 second
        sosRequested = true;
        alarmBeepAck = true;
        updateAlarmPin();
        vTaskDelay(150 / portTICK_PERIOD_MS);
        alarmBeepAck = false;
        updateAlarmPin();
      }
    } else {
      held = 0;
    }
    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

// ================= 8. Independent Sensor Task with Stall Watch (Core 1) =================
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
    lastSensorLoopTime = millis(); // Heartbeat proving I2C bus is responsive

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
          criticalLowReadingFlag = true;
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
        criticalLowReadingFlag = false;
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
  config.grab_mode = CAMERA_GRAB_LATEST;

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

// ================= 11. Reliable Alert Helper (Plain-text Fallback) =================
bool sendAlertReliable(String message) {
  if (WiFi.status() != WL_CONNECTED) return false;
  for (int attempt = 0; attempt < 3; attempt++) {
    esp_task_wdt_reset();
    // Fallback to plain text on attempt 2 in case of unescaped Markdown characters
    if (bot.sendMessage(CHAT_ID, message, attempt == 2 ? "" : "Markdown")) {
      lastTelegramOk = millis();
      return true;
    }
    delay(500);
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
        unsigned long absentSec = (millis() - lastFingerTime) / 1000;
        report += "⚠️ *لا يوجد إصبع على المستشعر* (منذ " + String(absentSec) + " ثانية).\n";
      }

      report += "📷 الكاميرا: " + String(cameraOk ? "تعمل ✅" : "معطلة ❌") + "\n";
      report += "📶 الواي فاي: " + String(WiFi.RSSI()) + " dBm\n";
      report += "🧠 الذاكرة الحرة (Heap): " + String(ESP.getFreeHeap() / 1024) + " KB\n";
      report += "⚙️ الحدود: النبض (" + String(minHR) + "-" + String(maxHR) + ") | الأكسجين (>" + String(minSpO2) + "%) | الغياب (" + String(noFingerAlertMs / 60000) + " دقيقة)";
      bot.sendMessage(CHAT_ID, report, "Markdown");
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
      String welcome = "مرحباً بك في نظام المراقبة الطبية المطور (v3) 🏥\n\n";
      welcome += "الأوامر المتاحة:\n";
      welcome += "/status - تقرير النبض والأكسجين والذاكرة\n";
      welcome += "/photo - تصوير المريض فوراً مع القراءات\n";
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

  // Start fast Button & Alarm Timer task on Core 1
  xTaskCreatePinnedToCore(buttonAndAlarmTask, "BtnAlarmTask", 2048, NULL, 3, NULL, 1);

  cameraOk = configInitCamera();

  Wire.begin(I2C_SDA, I2C_SCL);
  if (particleSensor.begin(Wire, I2C_SPEED_FAST)) {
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
    configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
    if (bot.getMe()) lastTelegramOk = millis();

    String bootMsg = "✅ *تم تشغيل نظام مراقبة المريض (v3).*\n🕒 " + getFormattedTime() + "\n";
    if (!cameraOk) bootMsg += "⚠️ *تحذير:* فشل تهيئة الكاميرا!\n";
    if (!sensorOk) bootMsg += "⚠️ *تحذير:* مستشعر النبض (MAX30102) غير متصل!\n";

    // Set fault alert flags ONLY if message delivery succeeds
    if (sendAlertReliable(bootMsg)) {
      if (!cameraOk) cameraAlertSent = true;
      if (!sensorOk) {
        sensorAlertSent = true;
        lastSensorFaultReminder = millis();
      }
      lastHeartbeatTime = millis();
    }
  } else {
    wasOffline = true;
  }
}

// ================= 14. Main Loop (Core 1) =================
void loop() {
  esp_task_wdt_reset();

  // Heap fragmentation protection (Auto-restart if free heap drops below 35 KB)
  if (ESP.getFreeHeap() < 35000) {
    sendAlertReliable("🔄 *إعادة تشغيل وقائية:* انخفاض الذاكرة الحرة لتحسين استقرار النظام.");
    delay(1000);
    ESP.restart();
  }

  // A. End-to-End Telegram Connectivity Watchdog (Detects router-up / internet-down)
  if (WiFi.status() == WL_CONNECTED && (millis() - lastTgCheck > 60000)) {
    lastTgCheck = millis();
    if (bot.getMe()) {
      lastTelegramOk = millis();
    }
  }

  bool isOnline = (WiFi.status() == WL_CONNECTED) && (millis() - lastTelegramOk < 180000);

  if (!isOnline) {
    wasOffline = true;
    alarmWifiLost = true;
    updateAlarmPin();

    if (millis() - lastWifiReconnect > 30000) {
      WiFi.reconnect();
      lastWifiReconnect = millis();
    }

    // Reboot if Telegram remains unreachable for > 10 minutes
    if (millis() - lastTelegramOk > 600000) {
      ESP.restart();
    }
  } else {
    if (wasOffline) {
      wasOffline = false;
      alarmWifiLost = false;
      updateAlarmPin();
      configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
      sendAlertReliable("🌐 *عاد الاتصال بالإنترنت وتليجرام.*\n🕒 " + getFormattedTime());
    }

    // Deferred & Hourly Sensor Fault Reminders
    if (!cameraOk && !cameraAlertSent) {
      if (sendAlertReliable("⚠️ *تنبيه عطل:* فشل تشغيل الكاميرا منذ الإقلاع.")) cameraAlertSent = true;
    }
    if (!sensorOk && (!sensorAlertSent || (millis() - lastSensorFaultReminder > 3600000))) {
      if (sendAlertReliable("⚠️ *تذكير بعطل:* مستشعر النبض (MAX30102) غير متصل!")) {
        sensorAlertSent = true;
        lastSensorFaultReminder = millis();
      }
    }

    // Hourly System Heartbeat
    if (millis() - lastHeartbeatTime > HEARTBEAT_INTERVAL_MS) {
      String hb = "💓 *نبضة حياة (Heartbeat):* النظام يعمل بشكل طبيعي.\n";
      hb += "🕒 " + getFormattedTime() + " | 🧠 الذاكرة: " + String(ESP.getFreeHeap() / 1024) + " KB";
      if (sendAlertReliable(hb)) {
        lastHeartbeatTime = millis();
      }
    }
  }

  // B. Detect I2C Sensor Stall During Runtime (> 5 seconds without loop update)
  bool sensorStalled = sensorOk && (millis() - lastSensorLoopTime > 5000);
  if (sensorStalled) {
    fingerPresent = false;
    heartRate = 0;
    spo2 = 0;
    validHeartRate = 0;
    validSPO2 = 0;
    if (!sensorStallAlertSent) {
      triggerTimedAlarm(4000, false);
      if (sendAlertReliable("❌ *عطل طارئ في المستشعر:* توقفت استجابة مستشعر النبض (انفصال سلك I2C).")) {
        sensorStallAlertSent = true;
      }
    }
  } else {
    sensorStallAlertSent = false;
  }

  // C. Reliable SOS Handling (Flag stays active until message is delivered)
  if (sosRequested) {
    if (millis() - lastSosAlert >= SOS_COOLDOWN_MS) {
      triggerTimedAlarm(4000, true);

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
        triggerTimedAlarm(8000, true); // Extend local alarm when offline
      }
    } else {
      sosRequested = false;
    }
  }

  // D. Vitals Monitoring (Independent Evaluation & Separate Critical Cooldown)
  if (sensorOk && !sensorStalled && fingerPresent) {
    lastNoFingerAlert = millis();

    // 1. Critical Low SpO2 (<= 70%) with independent 20s cooldown
    if (criticalLowReadingFlag) {
      if (millis() - lastCriticalAlert >= CRITICAL_COOLDOWN_MS) {
        criticalLowReadingFlag = false;
        triggerTimedAlarm(4000, false);
        String critMsg = "🚨 *تحذير حرج جداً!* انخفاض شديد في الأكسجين (*" + String(spo2) + "%*) أو خلل في تثبيت المستشعر!\n🕒 " + getFormattedTime();
        if (sendAlertReliable(critMsg)) {
          lastCriticalAlert = millis();
          if (cameraOk) sendPhotoTelegram();
        }
      }
    }

    // 2. Signal Loss Alert (> 60s without valid reading, 5-minute cooldown)
    if (millis() - lastValidReadingTime > 60000 && (millis() - lastSignalLossAlert >= SIGNAL_LOSS_COOLDOWN_MS)) {
      if (sendAlertReliable("⚠️ *تنبيه إشارة:* الإصبع موضوع منذ أكثر من دقيقة دون قراءة مستقرة. يرجى إعادة ضبط الإصبع.")) {
        lastSignalLossAlert = millis();
      }
    }

    // 3. Independent Evaluation of Heart Rate and SpO2 Thresholds
    bool hrBad   = validHeartRate && (heartRate > maxHR || heartRate < minHR);
    bool spo2Bad = validSPO2 && (spo2 < minSpO2);
    bool isAbnormal = hrBad || spo2Bad;

    if (isAbnormal) {
      if (abnormalStartTime == 0) {
        abnormalStartTime = millis();
      } else if (millis() - abnormalStartTime >= ABNORMAL_HOLD_MS) {
        if (millis() - lastVitalsAlert >= VITALS_COOLDOWN_MS) {
          triggerTimedAlarm(4000, false);
          String alertMsg = "⚠️ *تحذير طبي مستمر!* اضطراب في المؤشرات الحيوية:\n";
          alertMsg += "🕒 " + getFormattedTime() + "\n";
          if (validHeartRate) alertMsg += "❤️ النبض: *" + String(heartRate) + "* BPM\n";
          if (validSPO2)      alertMsg += "🫁 الأكسجين: *" + String(spo2) + "%*";

          if (sendAlertReliable(alertMsg)) {
            lastVitalsAlert = millis();
            if (cameraOk) sendPhotoTelegram();
          }
        }
      }
    } else {
      abnormalStartTime = 0; // Reset immediately if readings normalize or become invalid
    }
  } else if (sensorOk && !sensorStalled && !fingerPresent) {
    abnormalStartTime = 0;
    // 4. Sensor Removed / No Finger Alert
    if (millis() - lastFingerTime > noFingerAlertMs && (millis() - lastNoFingerAlert >= noFingerAlertMs)) {
      String absentMsg = "⚠️ *تنبيه عدم المراقبة:* لم يتم رصد إصبع المريض منذ " + String(noFingerAlertMs / 60000) + " دقائق.\n🕒 " + getFormattedTime();
      if (sendAlertReliable(absentMsg)) {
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

  delay(10); // Prevent tight CPU spin when offline or retrying
}

































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































/*
 * Author: عبدالله أحمد كامل
 * Student ID: 26030201
 * Created: 2026-11-15
 * Copyright (c) 2026. All rights reserved.
 * Unauthorized copying or submission of this code is prohibited.
 * Any use or modification—whether manual or AI-assisted—is prohibited without written permission from the owner.
 */
