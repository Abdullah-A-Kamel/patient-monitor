/*
 * Author: عبدالله أحمد كامل
 * Student ID: 26030201
 * Created: 2026-11-15
 * Copyright (c) 2026. All rights reserved.
 * Unauthorized copying or submission of this code is prohibited.
 * Any use or modification—whether manual or AI-assisted—is prohibited without written permission from the owner.
 *
 * IoT-based remote patient monitoring prototype (ESP32-CAM): heart rate & SpO2 sensing,
 * SOS button, and Telegram alerts with live photos.
 * Educational prototype, not a medical device.
 * Version: v7.1 (v7 plus: SOS button arming, alarm limiter and /silence, reading quality filter)
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Preferences.h>
#include <time.h>
#include "esp_system.h"
#include "MAX30105.h"
#include "spo2_algorithm.h"
#include "esp_camera.h"
#include "esp_task_wdt.h"
#include "esp_http_server.h"   // video stream server (port 81)
#include "secrets.h"   // private values (Wi-Fi, bot token, chat ID, app key)

// ================= 1. Wi-Fi, Telegram, NTP & App Settings =================
// Networks are tried in order. If the current one loses internet for 2 minutes,
// the board switches to the next one automatically.
const char* WIFI_NETWORKS[][2] = {
  { WIFI1_SSID, WIFI1_PASS },
  { WIFI2_SSID, WIFI2_PASS },
};
const int WIFI_COUNT = sizeof(WIFI_NETWORKS) / sizeof(WIFI_NETWORKS[0]);
int wifiIndex = 0;
unsigned long lastWifiSwitch = 0 - 180000UL;

String BOTtoken = BOT_TOKEN_STR;
String CHAT_ID = CHAT_ID_STR;
String HEARTBEAT_CHAT_ID = "";
const char* API_KEY = API_KEY_STR;   // the device password; use letters, digits, - and _ only

// Optional: add  #define DEVICE_NAME_STR "Room-1"  to secrets.h to give this board a name.
#ifndef DEVICE_NAME_STR
#define DEVICE_NAME_STR "ESP32-CAM"
#endif
#define FW_VERSION "v7.1"

// When true and the real sensor is missing, the phone app receives clearly
// labeled DEMO values ("demo":true). Telegram never receives demo values.
#define DEMO_MODE true

const char* ntpServer = "pool.ntp.org";
const char* egyptTzRule = "EET-2EEST,M4.5.5/0,M10.5.4/24";

WiFiClientSecure clientTCP;
UniversalTelegramBot bot(BOTtoken, clientTCP);
Preferences preferences;
WebServer server(80);

// ================= 2. Safe Pin Definitions =================
#define I2C_SDA 14
#define I2C_SCL 15
#define SOS_BUTTON 13
#define ALARM_PIN 2

// ================= 3. AI-Thinker ESP32-CAM Pinout =================
#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27
#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22

// ================= 4. Hardware Health & Single-Owner Alarm State =================
bool cameraOk = false;
bool sensorOk = false;
bool cameraAlertSent = false;
bool sensorAlertSent = false;
unsigned long lastSensorFaultReminder = 0;
bool sensorStallAlertSent = false;
unsigned long sensorStalledSince = 0;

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
volatile uint32_t lastIrMean = 0;          // average IR level of the last 4-second window
volatile float lastPi = 0;                 // pulsatility of the last window, in percent
volatile bool signalGood = false;          // true when the last window passed the quality check
volatile bool buttonArmed = false;         // the SOS button counts only after it was seen released once
volatile bool buttonStuck = false;         // pressed since boot and never released (wiring problem)
volatile unsigned long silenceUntil = 0;   // buzzer muted until this time (/silence or a short button press)

int maxHR = 120;
int minHR = 50;
int minSpO2 = 92;
unsigned long noFingerAlertMs = 300000;
unsigned long pauseAbsentUntil = 0;

volatile bool sosRequested = false;
bool sosRecovered = false;   // true when an SOS saved before a reboot is being re-sent
bool sendPhotoFlag = false;
int missedEventsCount = 0;
String lastMissedEventSummary = "";

unsigned long abnormalStartTime = 0;
unsigned long lastVitalsAlert = 0 - 60000UL;
unsigned long lastCriticalAlert = 0 - 60000UL;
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
void buttonAndAlarmTask(void* pvParameters) {
  uint8_t held = 0;
  bool beepAck = false;
  bool sosActive = false;
  bool vitalsActive = false;
  unsigned long timerEnd = 0;
  unsigned long beepEnd = 0;

  for (;;) {
    unsigned long now = millis();

    unsigned long reqDur = alarmRequestDurationMs;
    if (reqDur > 0) {
      bool isSos = alarmRequestIsSos;
      alarmRequestDurationMs = 0;
      if (isSos) sosActive = true;
      else vitalsActive = true;
      // Extend only: a short request must never cut a longer alarm
      if (timerEnd == 0 || (long)(now + reqDur - timerEnd) > 0) {
        timerEnd = now + reqDur;
      }
    }

    if (timerEnd != 0 && (long)(now - timerEnd) >= 0) {
      timerEnd = 0;
      sosActive = false;
      vitalsActive = false;
    }
    if (beepEnd != 0 && (long)(now - beepEnd) >= 0) {
      beepEnd = 0;
      beepAck = false;
    }

    if (digitalRead(SOS_BUTTON) == LOW) {
      if (buttonArmed) {
        if (held < 255) held++;
        if (held == 100) {  // 100 x 10 ms = 1 second hold
          sosRequested = true;
          beepAck = true;
          beepEnd = now + 150;
        }
      } else if (now > 5000) {
        buttonStuck = true;  // still pressed 5 s after boot and never released
      }
    } else {
      if (buttonArmed && held >= 3 && held < 100) {
        silenceUntil = now + 120000UL;  // short press: mute the buzzer for 2 minutes
      }
      held = 0;
      buttonArmed = true;  // the button was seen released: presses count from now on
      buttonStuck = false;
    }

    // Offline alarm beeps 2 seconds every 30 seconds instead of sounding continuously
    bool offlinePattern = alarmWifiLost && ((now / 1000) % 30 < 2);
    bool silenced = silenceUntil != 0 && (long)(silenceUntil - now) > 0;
    bool shouldSound = beepAck || ((sosActive || vitalsActive || offlinePattern) && !silenced);
    digitalWrite(ALARM_PIN, shouldSound ? HIGH : LOW);

    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

// Median of up to 5 values (used to smooth heart rate and SpO2)
static int medianOf(const int* a, int n) {
  int t[5];
  for (int i = 0; i < n; i++) t[i] = a[i];
  for (int i = 1; i < n; i++) {
    int k = t[i];
    int j = i - 1;
    while (j >= 0 && t[j] > k) {
      t[j + 1] = t[j];
      j--;
    }
    t[j + 1] = k;
  }
  return t[n / 2];
}

// ================= 8. Independent Sensor Task (Core 1) =================
void sensorTask(void* pvParameters) {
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

  int hrHist[5];
  int spHist[5];
  int hrCount = 0;
  int spCount = 0;
  int hrPos = 0;
  int spPos = 0;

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
        hrCount = 0;
        spCount = 0;
        hrPos = 0;
        spPos = 0;  // new finger: start fresh
      }
      fingerPresent = true;
      lastFingerTime = millis();

      // Signal quality of this 4-second window: average IR level and pulsatility
      uint32_t irMin = 0xFFFFFFFF;
      uint32_t irMax = 0;
      uint64_t irSum = 0;
      for (byte k = 0; k < BUFFER_LENGTH; k++) {
        uint32_t v = irBuffer[k];
        if (v < irMin) irMin = v;
        if (v > irMax) irMax = v;
        irSum += v;
      }
      uint32_t irMean = (uint32_t)(irSum / BUFFER_LENGTH);
      float pi = irMean > 0 ? ((float)(irMax - irMin) * 100.0f / (float)irMean) : 0.0f;
      lastIrMean = irMean;
      lastPi = pi;
      bool good = (irMean >= 30000 && irMean <= 240000 && pi >= 0.1f && pi <= 12.0f);
      signalGood = good;

      if (!good) {
        // Bad contact, movement or too much pressure: show nothing instead of wrong numbers
        hrCount = 0;
        spCount = 0;
        hrPos = 0;
        spPos = 0;
        validHeartRate = 0;
        validSPO2 = 0;
      } else {
        maxim_heart_rate_and_oxygen_saturation(irBuffer, BUFFER_LENGTH, redBuffer, &tempSpo2, &tempValidSpo2, &tempHR, &tempValidHR);

        if (tempValidHR && tempHR >= 30 && tempHR <= 200) {
          hrHist[hrPos] = (int)tempHR;
          hrPos = (hrPos + 1) % 5;
          if (hrCount < 5) hrCount++;
        }
        if (tempValidSpo2 && tempSpo2 >= 40 && tempSpo2 <= 100) {
          spHist[spPos] = (int)tempSpo2;
          spPos = (spPos + 1) % 5;
          if (spCount < 5) spCount++;
        }

        // A value is shown only after 3 accepted windows; the median of the last 5 is used
        if (hrCount >= 3) {
          heartRate = medianOf(hrHist, hrCount);
          validHeartRate = 1;
          lastValidReadingTime = millis();
        } else {
          validHeartRate = 0;
        }
        if (spCount >= 3) {
          spo2 = medianOf(spHist, spCount);
          validSPO2 = 1;
          lastValidReadingTime = millis();
          if (spo2 <= 70) {
            lastCriticalReadingTime = millis();
          }
        } else {
          validSPO2 = 0;
        }
      }
    } else {
      signalGood = false;
      if (millis() - lastFingerTime > 3000) {
        fingerPresent = false;
        heartRate = 0;
        spo2 = 0;
        validHeartRate = 0;
        validSPO2 = 0;
        hrCount = 0;
        spCount = 0;
        hrPos = 0;
        spPos = 0;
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
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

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

  // Discard up to 2 buffered stale frames
  for (int i = 0; i < 2; i++) {
    camera_fb_t* t = esp_camera_fb_get();
    if (t) esp_camera_fb_return(t);
  }

  camera_fb_t* fb = esp_camera_fb_get();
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
      esp_task_wdt_reset();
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

  bool ok = bot.sendPostMessage(payload.as<JsonObject>(), false);
  if (ok) {
    lastTelegramOk = millis();
    return true;
  }
  return false;
}

// ================= 12. Telegram Command Handler =================
void handleNewMessages(int numNewMessages) {
  lastTelegramOk = millis();
  for (int i = 0; i < numNewMessages; i++) {
    esp_task_wdt_reset();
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
    } else if (text == "/status") {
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

      if (sensorOk && fingerPresent) {
        report += "📈 جودة الإشارة: " + String(signalGood ? "جيدة" : "ضعيفة (ثبّت الإصبع وخفّف الضغط)") + " (IR=" + String((unsigned long)lastIrMean) + "، PI=" + String(lastPi, 2) + "%)\n";
      }
      report += "📷 الكاميرا: " + String(cameraOk ? "تعمل ✅" : "معطلة ❌") + "\n";
      report += "📶 الواي فاي: " + String(WiFi.RSSI()) + " dBm\n";
      report += "🌐 IP: " + WiFi.localIP().toString() + "\n";
      report += "🧠 الذاكرة الحرة (Heap): " + String(ESP.getFreeHeap() / 1024) + " KB\n";
      report += "⚙️ الحدود: النبض (" + String(minHR) + "-" + String(maxHR) + ") | الأكسجين (>" + String(minSpO2) + "%) | الغياب (" + String(noFingerAlertMs / 60000) + " دقيقة)";
      bot.sendMessage(CHAT_ID, report, "Markdown");
    } else if (text.startsWith("/pause ")) {
      int mins = text.substring(7).toInt();
      if (mins >= 1 && mins <= 180) {
        pauseAbsentUntil = millis() + ((unsigned long)mins * 60000UL);
        bot.sendMessage(CHAT_ID, "⏸️ تم إيقاف تنبيه عدم المراقبة مؤقتاً لمدة " + String(mins) + " دقيقة (للوجبات أو الاستحمام).", "");
      } else {
        bot.sendMessage(CHAT_ID, "❌ أدخل مدة صحيحة بالدقائق (من 1 إلى 180).", "");
      }
    } else if (text == "/resume") {
      pauseAbsentUntil = 0;
      bot.sendMessage(CHAT_ID, "▶️ تم استئناف تنبيهات عدم المراقبة فوراً.", "");
    } else if (text == "/silence" || text.startsWith("/silence ")) {
      int mins = 10;
      if (text.length() > 9) mins = text.substring(9).toInt();
      if (mins < 0 || mins > 120) mins = 10;
      silenceUntil = (mins == 0) ? 0 : (millis() + (unsigned long)mins * 60000UL);
      if (mins == 0) {
        bot.sendMessage(CHAT_ID, "🔔 تم إلغاء كتم الجرس.", "");
      } else {
        bot.sendMessage(CHAT_ID, "🔕 تم كتم الجرس لمدة " + String(mins) + " دقيقة.", "");
      }
    } else if (text.startsWith("/set_hr ")) {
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
      } else {
        bot.sendMessage(CHAT_ID, "ℹ️ الاستخدام: /set_hr 50 120", "");
      }
    } else if (text.startsWith("/set_spo2 ")) {
      int val = text.substring(10).toInt();
      if (val >= 80 && val <= 98) {
        minSpO2 = val;
        preferences.putInt("minSpO2", minSpO2);
        bot.sendMessage(CHAT_ID, "✅ تم حفظ الحد الأدنى للأكسجين: " + String(minSpO2) + "%", "");
      } else {
        bot.sendMessage(CHAT_ID, "❌ قيمة غير صالحة! أدخل رقماً بين 80 و 98.", "");
      }
    } else if (text.startsWith("/set_absent ")) {
      int mins = text.substring(12).toInt();
      if (mins >= 1 && mins <= 60) {
        noFingerAlertMs = (unsigned long)mins * 60000UL;
        preferences.putULong("absentMs", noFingerAlertMs);
        bot.sendMessage(CHAT_ID, "✅ تم ضبط تنبيه إزالة الإصبع بعد: " + String(mins) + " دقيقة.", "");
      } else {
        bot.sendMessage(CHAT_ID, "❌ أدخل مدة صحيحة بالدقائق (من 1 إلى 60).", "");
      }
    } else if (text == "/pause" || text == "/set_spo2" || text == "/set_absent" || text == "/set_hr") {
      bot.sendMessage(CHAT_ID, "ℹ️ الأمر يحتاج قيمة، مثال: /pause 30 أو /set_hr 50 120 أو /set_spo2 92 أو /set_absent 5", "");
    } else if (text == "/start") {
      String welcome = "مرحباً بك في نظام المراقبة الطبية المطور (v7.1) 🏥\n\n";
      welcome += "الأوامر المتاحة:\n";
      welcome += "/status - تقرير النبض والأكسجين والذاكرة\n";
      welcome += "/photo - تصوير المريض فوراً مع القراءات\n";
      welcome += "/pause [mins] - إيقاف تنبيه غياب الإصبع مؤقتاً\n";
      welcome += "/resume - استئناف تنبيه غياب الإصبع\n";
      welcome += "/set_hr [min] [max] - تعديل وحفظ حدود النبض\n";
      welcome += "/set_spo2 [min] - تعديل وحفظ حد الأكسجين\n";
      welcome += "/set_absent [mins] - تعديل مهلة تنبيه غياب الإصبع\n";
      welcome += "/silence [mins] - كتم الجرس (0 لإلغاء الكتم)";
      bot.sendMessage(CHAT_ID, welcome, "");
    }
  }
}

// ================= 13. Phone-App Web Endpoints (/status and /snapshot) =================
// Wrong-password protection: 5 wrong attempts within a minute lock access for 60 seconds.
unsigned long authLockUntil = 0;
unsigned long authWindowStart = 0;
int authFailures = 0;

bool isAuthLocked() {
  return authLockUntil != 0 && (long)(authLockUntil - millis()) > 0;
}

// Returns true when the provided key is correct. Counts failures and applies the lockout.
bool checkKey(const String& provided) {
  unsigned long now = millis();
  if (isAuthLocked()) return false;
  if (provided == API_KEY) {
    authFailures = 0;
    return true;
  }
  if (authFailures == 0 || now - authWindowStart > 60000) {
    authFailures = 0;
    authWindowStart = now;
  }
  authFailures++;
  if (authFailures >= 5) {
    authLockUntil = now + 60000;
    authFailures = 0;
  }
  return false;
}

bool authorized() {
  if (isAuthLocked()) {
    server.send(429, "text/plain", "too many attempts, wait one minute");
    return false;
  }
  if (!checkKey(server.arg("key"))) {
    server.send(401, "text/plain", "unauthorized");
    return false;
  }
  return true;
}

void handleStatus() {
  if (!authorized()) return;
  bool demo = DEMO_MODE && !sensorOk;
  int hr = heartRate;
  int ox = spo2;
  bool finger = fingerPresent;
  bool vhr = validHeartRate;
  bool vox = validSPO2;
  if (demo) {
    hr = 72 + random(-3, 4);
    ox = 97 + random(-1, 2);
    finger = true;
    vhr = true;
    vox = true;
  }
  String json = "{";
  json += "\"demo\":" + String(demo ? "true" : "false") + ",";
  json += "\"sensor_ok\":" + String(sensorOk ? "true" : "false") + ",";
  json += "\"finger\":" + String(finger ? "true" : "false") + ",";
  json += "\"hr\":" + String(hr) + ",";
  json += "\"hr_valid\":" + String(vhr ? "true" : "false") + ",";
  json += "\"spo2\":" + String(ox) + ",";
  json += "\"spo2_valid\":" + String(vox ? "true" : "false") + ",";
  json += "\"age_s\":" + String((millis() - lastValidReadingTime) / 1000) + ",";
  json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  json += "\"camera\":" + String(cameraOk ? "true" : "false") + ",";
  json += "\"min_hr\":" + String(minHR) + ",";
  json += "\"max_hr\":" + String(maxHR) + ",";
  json += "\"min_spo2\":" + String(minSpO2) + ",";
  json += "\"sos_pending\":" + String(sosRequested ? "true" : "false") + ",";
  json += "\"fw\":\"" FW_VERSION "\",";
  json += "\"name\":\"" DEVICE_NAME_STR "\"";
  json += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", json);
}

void handleSnapshot() {
  if (!authorized()) return;
  if (!cameraOk) {
    server.send(503, "text/plain", "camera off");
    return;
  }
  for (int i = 0; i < 2; i++) {
    camera_fb_t* t = esp_camera_fb_get();
    if (t) esp_camera_fb_return(t);
  }
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    server.send(500, "text/plain", "capture failed");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "image/jpeg", (const char*)fb->buf, fb->len);
  esp_camera_fb_return(fb);
}

// SOS pressed inside the phone app: handled exactly like the physical button
// (Telegram alert + photo + local buzzer).
void handleSos() {
  if (!authorized()) return;
  sosRequested = true;
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", "{\"ok\":true,\"queued\":true}");
}

// ----- Live video stream on port 81 (used by the app to record the SOS clip) -----
#define PART_BOUNDARY "frame7MA4YWxkTrZu0gW"
static const char* STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char* STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";
const unsigned long STREAM_MAX_MS = 65000;   // one stream never lasts more than 65 seconds
httpd_handle_t streamHttpd = NULL;
volatile bool streamBusy = false;

static bool streamKeyOk(httpd_req_t* req) {
  if (isAuthLocked()) return false;
  char query[160];
  char value[64];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return checkKey("");
  if (httpd_query_key_value(query, "key", value, sizeof(value)) != ESP_OK) return checkKey("");
  return checkKey(String(value));
}

static esp_err_t streamHandler(httpd_req_t* req) {
  if (!streamKeyOk(req)) {
    httpd_resp_set_status(req, isAuthLocked() ? "429 Too Many Requests" : "401 Unauthorized");
    httpd_resp_send(req, "unauthorized", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  if (!cameraOk) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_send(req, "camera off", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  if (streamBusy) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_send(req, "stream busy", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  streamBusy = true;
  esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  unsigned long startMs = millis();
  char partBuf[80];
  while (res == ESP_OK && millis() - startMs < STREAM_MAX_MS) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) {
      res = ESP_FAIL;
      break;
    }
    size_t hlen = snprintf(partBuf, sizeof(partBuf), STREAM_PART, (unsigned)fb->len);
    res = httpd_resp_send_chunk(req, partBuf, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char*)fb->buf, fb->len);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    esp_camera_fb_return(fb);
    vTaskDelay(1);   // let other tasks run
  }
  httpd_resp_send_chunk(req, NULL, 0);
  streamBusy = false;
  return res;
}

void startStreamServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 81;
  config.core_id = 0;   // keep the video task away from the sensor and button tasks on core 1
  httpd_uri_t streamUri = {};
  streamUri.uri = "/stream";
  streamUri.method = HTTP_GET;
  streamUri.handler = streamHandler;
  streamUri.user_ctx = NULL;
  if (httpd_start(&streamHttpd, &config) == ESP_OK) {
    httpd_register_uri_handler(streamHttpd, &streamUri);
    Serial.println("Stream server started on port 81");
  } else {
    Serial.println("Stream server failed to start");
  }
}

// ================= 14. Network Diagnostics & Wi-Fi Helpers =================
void netDiag() {
  IPAddress ip;
  bool dns = WiFi.hostByName("api.telegram.org", ip);
  Serial.printf("DNS telegram=%d ip=%s\n", dns, ip.toString().c_str());
  WiFiClient c;
  bool t1 = dns && c.connect(ip, 443, 5000);
  Serial.printf("TCP telegram:443=%d\n", t1);
  c.stop();
  bool t2 = c.connect("1.1.1.1", 443, 5000);
  Serial.printf("TCP 1.1.1.1:443=%d\n", t2);
  c.stop();
}

// Non-blocking switch to a given network (used by the loop when internet is lost)
void connectToNetwork(int idx) {
  Serial.printf("Switching to Wi-Fi network #%d (%s)\n", idx, WIFI_NETWORKS[idx][0]);
  WiFi.disconnect();
  WiFi.begin(WIFI_NETWORKS[idx][0], WIFI_NETWORKS[idx][1]);
}

// Blocking: tries every known network in turn (used at boot)
bool connectAnyNetwork(unsigned long perNetworkMs) {
  for (int k = 0; k < WIFI_COUNT; k++) {
    int idx = (wifiIndex + k) % WIFI_COUNT;
    Serial.printf("Trying Wi-Fi network #%d (%s)\n", idx, WIFI_NETWORKS[idx][0]);
    WiFi.disconnect();
    WiFi.begin(WIFI_NETWORKS[idx][0], WIFI_NETWORKS[idx][1]);
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < perNetworkMs) {
      delay(250);
      esp_task_wdt_reset();
    }
    if (WiFi.status() == WL_CONNECTED) {
      wifiIndex = idx;
      return true;
    }
  }
  return false;
}

String resetReasonText(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "تشغيل عادي (وصول الكهرباء)";
    case ESP_RST_EXT: return "ضغط زر RST";
    case ESP_RST_SW: return "إعادة تشغيل برمجية";
    case ESP_RST_PANIC: return "انهيار برمجي (panic)";
    case ESP_RST_INT_WDT: return "مؤقّت الحراسة (Watchdog)";
    case ESP_RST_TASK_WDT: return "مؤقّت الحراسة (Watchdog)";
    case ESP_RST_WDT: return "مؤقّت الحراسة (Watchdog)";
    case ESP_RST_BROWNOUT: return "هبوط جهد (Brownout)";
    default: return "غير معروف (" + String((int)r) + ")";
  }
}

// ================= 15. Main Setup =================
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
  sosRequested = preferences.getBool("sosPend", false);
  sosRecovered = sosRequested;

  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = 60000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_err_t e1 = esp_task_wdt_reconfigure(&wdt_config);
  esp_err_t e2 = esp_task_wdt_add(NULL);
  Serial.printf("WDT reconfigure=%d add=%d\n", (int)e1, (int)e2);
  xTaskCreatePinnedToCore(buttonAndAlarmTask, "BtnAlarmTask", 2048, NULL, 3, NULL, 1);

  cameraOk = configInitCamera();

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
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  clientTCP.setCACert(TELEGRAM_CERTIFICATE_ROOT);
  clientTCP.setTimeout(10);
  clientTCP.setHandshakeTimeout(15);

  bool wifiOk = connectAnyNetwork(12000);

  if (wifiOk) {
    configTzTime(egyptTzRule, ntpServer);
    struct tm timeinfo;
    getLocalTime(&timeinfo, 5000);

    Serial.println("WiFi connected, IP: " + WiFi.localIP().toString());
    bool me = bot.getMe();
    Serial.println(me ? "Telegram getMe OK" : "Telegram getMe FAILED");
    if (me) lastTelegramOk = millis();
    // Flush old pending commands so they are not replayed after a reboot
    for (int i = 0; i < 30; i++) {
      int n = bot.getUpdates(bot.last_message_received + 1);
      if (n == 0) break;
      esp_task_wdt_reset();
    }
    String bootMsg = "✅ *تم تشغيل نظام مراقبة المريض (v7.1).*\n🕒 " + getFormattedTime() + "\n";
    bootMsg += "🌐 IP: " + WiFi.localIP().toString() + "\n";
    bootMsg += "🧠 الذاكرة الحرة: " + String(ESP.getFreeHeap() / 1024) + " KB\n";
    esp_reset_reason_t r = esp_reset_reason();
    Serial.printf("Reset reason: %d\n", (int)r);
    bootMsg += "↻ سبب الإقلاع: " + resetReasonText(r) + "\n";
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
    Serial.println("WiFi FAILED on all known networks");
    offlineSince = millis();
    wifiDownSince = millis();
  }

  // Phone-app endpoints (work on the local network)
  server.on("/status", handleStatus);
  server.on("/snapshot", handleSnapshot);
  server.on("/sos", handleSos);
  server.begin();
  startStreamServer();
}

// ================= 16. Main Loop (Core 1) =================
void loop() {
  esp_task_wdt_reset();

  // Persist pending SOS state across reboots
  static bool sosSaved = false;
  if (sosRequested && !sosSaved) {
    preferences.putBool("sosPend", true);
    sosSaved = true;
  }
  if (!sosRequested && sosSaved) {
    preferences.putBool("sosPend", false);
    sosSaved = false;
  }

  // Safe Heap Protection: Check after 10 minutes uptime, threshold 16KB
  if (millis() > 600000 && ESP.getFreeHeap() < 16384) {
    sendAlertReliable("🔄 *إعادة تشغيل وقائية:* انخفاض الذاكرة الحرة لتحسين استقرار النظام.");
    delay(1000);
    ESP.restart();
  }

  // A. End-to-End Connectivity & Wi-Fi Watchdog
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiDownSince == 0) wifiDownSince = millis();
    if (millis() - lastWifiReconnect > 30000) {
      Serial.printf("WiFi not connected (status=%d), retrying\n", (int)WiFi.status());
      WiFi.reconnect();
      lastWifiReconnect = millis();
    }
    if (millis() - wifiDownSince > 600000) {
      ESP.restart();
    }
  } else {
    wifiDownSince = 0;
    if (millis() - lastTgCheck > 60000) {
      lastTgCheck = millis();
      bool ok = bot.getMe();
      Serial.printf("getMe=%d RSSI=%d heap=%u uptime=%lus\n", ok, WiFi.RSSI(), ESP.getFreeHeap(), millis() / 1000);
      if (!ok) {
        char e[100];
        int code = clientTCP.lastError(e, sizeof(e));
        Serial.printf("TLS lastError=%d (%s)\n", code, e);
        netDiag();
      }
      if (ok) {
        lastTelegramOk = millis();
      }
    }
  }

  bool isOnline = (WiFi.status() == WL_CONNECTED) && (millis() - lastTelegramOk < 180000);

  if (!isOnline) {
    if (offlineSince == 0) offlineSince = millis();
    if (millis() - offlineSince > 120000) {
      alarmWifiLost = true;
    }
    // Switch to the next known network after 2 minutes without Telegram access
    if (WIFI_COUNT > 1 && millis() - offlineSince > 120000 && millis() - lastWifiSwitch > 180000) {
      wifiIndex = (wifiIndex + 1) % WIFI_COUNT;
      lastWifiSwitch = millis();
      connectToNetwork(wifiIndex);
    }
    // Self-recover if TLS/Telegram remains unreachable for 30 minutes
    if (millis() - offlineSince > 1800000) {
      ESP.restart();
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

    if (!cameraOk && !cameraAlertSent) {
      if (sendAlertReliable("⚠️ *تنبيه عطل:* فشل تشغيل الكاميرا منذ الإقلاع.")) cameraAlertSent = true;
    }
    if (!sensorOk && (!sensorAlertSent || (millis() - lastSensorFaultReminder > 3600000))) {
      if (sendAlertReliable("⚠️ *تذكير بعطل:* مستشعر النبض (MAX30102) غير متصل!")) {
        sensorAlertSent = true;
        lastSensorFaultReminder = millis();
      }
    }

    if (millis() - lastHeartbeatTime > HEARTBEAT_INTERVAL_MS) {
      String hb = "💓 نبضة حياة (Heartbeat): النظام يعمل بشكل طبيعي.\n🕒 " + getFormattedTime() + " | الذاكرة: " + String(ESP.getFreeHeap() / 1024) + " KB";
      if (sendSilentHeartbeat(hb)) {
        lastHeartbeatTime = millis();
      }
    }
  }

  // Button stuck (wired wrongly or always closed): SOS stays disabled until it is released
  static bool stuckReported = false;
  if (buttonStuck && !stuckReported && isOnline) {
    if (sendAlertReliable("⚠️ *زر الاستغاثة مضغوط باستمرار منذ الإقلاع* (غالباً موصول أو مركّب بشكل خاطئ). تم تعطيله إلى أن يُترك.")) {
      stuckReported = true;
    }
  }
  if (!buttonStuck) stuckReported = false;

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
      bool sent = isOnline && sendAlertReliable(stallMsg);
      if (sent) {
        sensorStallAlertSent = true;
      } else {
        logMissedEvent("توقف استجابة مستشعر النبض (I2C Stall)");
        sensorStallAlertSent = true;
      }
    }

    if (millis() - sensorStalledSince > 60000) {
      ESP.restart();
    }
  } else {
    sensorStalledSince = 0;
    sensorStallAlertSent = false;
  }

  // C. Reliable SOS Handling
  if (sosRequested) {
    if (millis() - lastSosAlert >= SOS_COOLDOWN_MS) {
      // Delivery is tried at most every 10 s; the local alarm sounds 4 s at most once every 30 s
      static unsigned long lastSosTry = 0 - 10000UL;
      static unsigned long lastSosBeep = 0 - 30000UL;
      if (millis() - lastSosTry >= 10000) {
        lastSosTry = millis();
        if (millis() - lastSosBeep >= 30000) {
          lastSosBeep = millis();
          requestTimedAlarm(4000, true);
        }

        String msg = "🚨 *استغاثة عاجلة (SOS)!* المريض يطلب المساعدة الآن.\n";
        msg += "🕒 الوقت: " + getFormattedTime() + "\n";
        if (sensorOk && !sensorStalled && fingerPresent && (heartRate > 0 || spo2 > 0)) {
          msg += "❤️ النبض: " + String(heartRate) + " | 🫁 الأكسجين: " + String(spo2) + "%";
        } else {
          msg += "⚠️ لا تتوفر قراءة إصبع حالياً.";
        }
        if (sosRecovered) {
          msg += "\n↻ استغاثة مسجّلة قبل إعادة تشغيل الجهاز ولم تصل وقتها.";
        }

        if (sendAlertReliable(msg)) {
          sosRequested = false;
          sosRecovered = false;
          lastSosAlert = millis();
          if (cameraOk) sendPhotoTelegram();
        }
      }
    } else {
      sosRequested = false;
    }
  }

  // Clear temporary pause ONLY when finger newly returns
  static bool prevFinger = false;
  if (fingerPresent && !prevFinger) {
    pauseAbsentUntil = 0;
  }
  prevFinger = fingerPresent;

  // D. Vitals Monitoring
  if (sensorOk && !sensorStalled && fingerPresent) {
    lastNoFingerAlert = millis();

    // 1. Critical Low SpO2 (<= 70%) within last 5 seconds
    if (lastCriticalReadingTime > 0 && (millis() - lastCriticalReadingTime < 5000)) {
      if (millis() - lastCriticalAlert >= CRITICAL_COOLDOWN_MS) {
        lastCriticalReadingTime = 0;
        requestTimedAlarm(4000, false);
        String critMsg = "🚨 *تحذير حرج جداً!* انخفاض شديد في الأكسجين (*" + String(spo2) + "%*) أو خلل في تثبيت المستشعر!\n🕒 " + getFormattedTime();
        bool sent = isOnline && sendAlertReliable(critMsg);
        if (sent) {
          lastCriticalAlert = millis();
          if (cameraOk) sendPhotoTelegram();
        } else {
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

    // 3. Persistent Abnormal Thresholds
    bool hrBad = validHeartRate && (heartRate > maxHR || heartRate < minHR);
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
          if (validSPO2) alertMsg += "🫁 الأكسجين: *" + String(spo2) + "%*";

          bool sent = isOnline && sendAlertReliable(alertMsg);
          if (sent) {
            lastVitalsAlert = millis();
            if (cameraOk) sendPhotoTelegram();
          } else {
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
      bool sent = isOnline && sendAlertReliable(absentMsg);
      if (sent) {
        lastNoFingerAlert = millis();
      } else {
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
  if (WiFi.status() == WL_CONNECTED && (millis() - lastBotCheck > 5000)) {
    int numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    int handled = 0;
    while (numNewMessages && handled < 3) {
      handleNewMessages(numNewMessages);
      handled++;
      esp_task_wdt_reset();
      numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    }
    lastBotCheck = millis();
  }

  // G. Serve the phone app (/status and /snapshot)
  server.handleClient();

  delay(10);
}
