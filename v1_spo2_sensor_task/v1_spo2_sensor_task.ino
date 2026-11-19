/*
IoT-based remote patient monitoring prototype (ESP32-CAM): heart rate & SpO2 sensing, SOS button, and Telegram alerts with live photos. Educational prototype, not a medical device.
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include "MAX30105.h"
#include "spo2_algorithm.h"
#include "esp_camera.h"
#include "esp_task_wdt.h"

// ================= 1. Wi-Fi & Telegram Settings =================
const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";
String BOTtoken = "YOUR_TELEGRAM_BOT_TOKEN";
String CHAT_ID = "YOUR_CHAT_ID";

WiFiClientSecure clientTCP;
UniversalTelegramBot bot(BOTtoken, clientTCP);

// ================= 2. Safe Pin Definitions =================
#define I2C_SDA 14
#define I2C_SCL 15
#define SOS_BUTTON 13
#define ALARM_PIN 2       // Safe alternative to GPIO12 (connect via NPN transistor)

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

// ================= 4. Shared Sensor Variables (Volatile) =================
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

// Dynamic Thresholds (Configurable via Telegram)
int maxHR = 120;
int minHR = 50;
int minSpO2 = 92;

// Interrupt & Emergency Flags
volatile unsigned long sosPressStart = 0;
bool sendPhotoFlag = false;

// Cooldown & Persistence Timers
unsigned long abnormalStartTime = 0;
unsigned long lastVitalsAlert = 0;
unsigned long lastSosAlert = 0;
unsigned long lastWifiCheck = 0;
unsigned long wifiLostTime = 0;
const unsigned long COOLDOWN_MS = 60000;      // 1-minute cooldown per alert type
const unsigned long ABNORMAL_HOLD_MS = 15000; // Must persist for 15 seconds

// ================= 5. SOS Button Interrupt (ISR) =================
void IRAM_ATTR handleSosInterrupt() {
  if (digitalRead(SOS_BUTTON) == LOW) {
    if (sosPressStart == 0) sosPressStart = millis();
  } else {
    sosPressStart = 0;
  }
}

// ================= 6. Independent Sensor Task (Core 1) =================
void sensorTask(void *pvParameters) {
  for (byte i = 0; i < BUFFER_LENGTH; i++) {
    while (particleSensor.available() == false) {
      particleSensor.check();
      vTaskDelay(1 / portTICK_PERIOD_MS);
    }
    redBuffer[i] = particleSensor.getRed();
    irBuffer[i] = particleSensor.getIR();
    particleSensor.nextSample();
  }

  int32_t tempSpo2, tempHR;
  int8_t tempValidSpo2, tempValidHR;
  maxim_heart_rate_and_oxygen_saturation(irBuffer, BUFFER_LENGTH, redBuffer, &tempSpo2, &tempValidSpo2, &tempHR, &tempValidHR);

  for (;;) {
    for (byte i = 25; i < 100; i++) {
      redBuffer[i - 25] = redBuffer[i];
      irBuffer[i - 25] = irBuffer[i];
    }

    for (byte i = 75; i < 100; i++) {
      while (particleSensor.available() == false) {
        particleSensor.check();
        vTaskDelay(1 / portTICK_PERIOD_MS);
      }
      redBuffer[i] = particleSensor.getRed();
      irBuffer[i] = particleSensor.getIR();
      particleSensor.nextSample();
    }

    // Check latest sample (irBuffer[99]) for finger presence
    if (irBuffer[99] > 50000) {
      fingerPresent = true;
      lastFingerTime = millis();
      maxim_heart_rate_and_oxygen_saturation(irBuffer, BUFFER_LENGTH, redBuffer, &tempSpo2, &tempValidSpo2, &tempHR, &tempValidHR);
      
      if (tempValidHR && tempHR > 30 && tempHR < 220) {
        heartRate = tempHR;
        validHeartRate = 1;
      }
      if (tempValidSpo2 && tempSpo2 > 70 && tempSpo2 <= 100) {
        spo2 = tempSpo2;
        validSPO2 = 1;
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

// ================= 7. Safe Camera Initialization =================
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

// ================= 8. Memory-Safe Photo Upload =================
bool sendPhotoTelegram() {
  const char* myDomain = "api.telegram.org";
  bool success = false;

  // Discard stale frame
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
        if (response.indexOf("200 OK") != -1) success = true;
        break;
      }
      delay(50);
    }
    clientTCP.stop();
  }

  // Always return frame buffer to prevent memory leaks
  esp_camera_fb_return(fb);
  return success;
}

// ================= 9. Reliable Alert Helper =================
void sendAlertReliable(String message) {
  for (int attempt = 0; attempt < 3; attempt++) {
    if (bot.sendMessage(CHAT_ID, message, "Markdown")) {
      return;
    }
    delay(1000);
  }
}

// ================= 10. Telegram Command Handler =================
void handleNewMessages(int numNewMessages) {
  for (int i = 0; i < numNewMessages; i++) {
    String chat_id = String(bot.messages[i].chat_id);
    if (chat_id != CHAT_ID) continue;

    String text = bot.messages[i].text;

    if (text == "/photo") {
      bot.sendMessage(CHAT_ID, "جاري التقاط صورة حية للمريض...", "");
      sendPhotoFlag = true;
    }
    else if (text == "/status") {
      String report = "*تقرير حالة المريض:*\n";
      if (fingerPresent) {
        report += "النبض: *" + String(heartRate) + "* BPM\n";
        report += "الأكسجين (SpO2): *" + String(spo2) + "%*\n";
      } else {
        report += "تنبيه: لا يوجد إصبع على المستشعر حالياً.\n";
      }
      report += "قوة الواي فاي: " + String(WiFi.RSSI()) + " dBm\n";
      report += "الحدود الحالية: النبض (" + String(minHR) + "-" + String(maxHR) + ") | الأكسجين (>" + String(minSpO2) + "%)";
      bot.sendMessage(CHAT_ID, report, "Markdown");
    }
    else if (text.startsWith("/set_hr ")) {
      int firstSpace = text.indexOf(' ');
      int secondSpace = text.indexOf(' ', firstSpace + 1);
      if (secondSpace > 0) {
        minHR = text.substring(firstSpace + 1, secondSpace).toInt();
        maxHR = text.substring(secondSpace + 1).toInt();
        bot.sendMessage(CHAT_ID, "تم تحديث حدود النبض: من " + String(minHR) + " إلى " + String(maxHR), "");
      }
    }
    else if (text.startsWith("/set_spo2 ")) {
      minSpO2 = text.substring(10).toInt();
      bot.sendMessage(CHAT_ID, "تم تحديث الحد الأدنى للأكسجين إلى: " + String(minSpO2) + "%", "");
    }
    else if (text == "/start") {
      String welcome = "مرحباً بك في نظام المراقبة الطبية المطور\n\n";
      welcome += "الأوامر المتاحة:\n";
      welcome += "/status - قراءة النبض والأكسجين وحالة الشبكة\n";
      welcome += "/photo - تصوير المريض فوراً مع القراءات\n";
      welcome += "/set_hr [min] [max] - تعديل حدود النبض\n";
      welcome += "/set_spo2 [min] - تعديل حد الأكسجين";
      bot.sendMessage(CHAT_ID, welcome, "");
    }
  }
}

// ================= 11. Main Setup =================
void setup() {
  Serial.begin(115200);
  pinMode(SOS_BUTTON, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(SOS_BUTTON), handleSosInterrupt, CHANGE);
  
  pinMode(ALARM_PIN, OUTPUT);
  digitalWrite(ALARM_PIN, LOW);

  esp_task_wdt_init(30, true);
  esp_task_wdt_add(NULL);

  if (!configInitCamera()) {
    delay(3000);
    ESP.restart();
  }

  Wire.begin(I2C_SDA, I2C_SCL);
  if (!particleSensor.begin(Wire, I2C_SPEED_FAST)) {
    Serial.println("MAX30102 was not found!");
    digitalWrite(ALARM_PIN, HIGH);
    delay(3000);
    ESP.restart();
  }

  particleSensor.setup(60, 4, 2, 100, 411, 4096);

  xTaskCreatePinnedToCore(sensorTask, "SensorTask", 4096, NULL, 2, NULL, 1);

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  clientTCP.setCACert(TELEGRAM_CERTIFICATE_ROOT);

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 15000) {
    delay(500);
    esp_task_wdt_reset();
  }

  if (WiFi.status() == WL_CONNECTED) {
    bot.sendMessage(CHAT_ID, "تم تشغيل نظام مراقبة المريض بنجاح.", "");
  } else {
    wifiLostTime = millis();
  }
}

// ================= 12. Main Loop (Core 0) =================
void loop() {
  esp_task_wdt_reset();

  if (WiFi.status() != WL_CONNECTED) {
    if (wifiLostTime == 0) wifiLostTime = millis();
    if (millis() - wifiLostTime > 120000) {
      digitalWrite(ALARM_PIN, HIGH);
    }
    if (millis() - lastWifiCheck > 10000) {
      WiFi.disconnect();
      WiFi.reconnect();
      lastWifiCheck = millis();
    }
  } else {
    if (wifiLostTime != 0) {
      wifiLostTime = 0;
      digitalWrite(ALARM_PIN, LOW);
    }
  }

  if (sosPressStart > 0 && (millis() - sosPressStart >= 1000)) {
    sosPressStart = 0;
    if (millis() - lastSosAlert > COOLDOWN_MS) {
      lastSosAlert = millis();
      digitalWrite(ALARM_PIN, HIGH);
      
      String msg = "*استغاثة عاجلة (SOS)!* المريض يطلب المساعدة الآن.\n";
      msg += fingerPresent ? ("النبض: " + String(heartRate) + " | الأكسجين: " + String(spo2) + "%") : "تنبيه: الإصبع غير موضوع على المستشعر.";
      
      if (WiFi.status() == WL_CONNECTED) {
        sendAlertReliable(msg);
        sendPhotoTelegram();
      }
      delay(2000);
      digitalWrite(ALARM_PIN, LOW);
    }
  }

  if (fingerPresent && validHeartRate && validSPO2) {
    bool isAbnormal = (heartRate > maxHR || heartRate < minHR || spo2 < minSpO2);
    if (isAbnormal) {
      if (abnormalStartTime == 0) {
        abnormalStartTime = millis();
      } else if (millis() - abnormalStartTime >= ABNORMAL_HOLD_MS) {
        if (millis() - lastVitalsAlert > COOLDOWN_MS) {
          lastVitalsAlert = millis();
          digitalWrite(ALARM_PIN, HIGH);
          
          String alertMsg = "*تحذير طبي مستمر!* اضطراب في المؤشرات الحيوية:\n";
          alertMsg += "النبض: *" + String(heartRate) + "* BPM\n";
          alertMsg += "الأكسجين: *" + String(spo2) + "%*";
          
          if (WiFi.status() == WL_CONNECTED) {
            sendAlertReliable(alertMsg);
            sendPhotoTelegram();
          }
          delay(2000);
          digitalWrite(ALARM_PIN, LOW);
        }
      }
    } else {
      abnormalStartTime = 0;
    }
  } else {
    abnormalStartTime = 0;
  }

  if (sendPhotoFlag && WiFi.status() == WL_CONNECTED) {
    sendPhotoFlag = false;
    if (sendPhotoTelegram()) {
      String caption = fingerPresent ? ("النبض: " + String(heartRate) + " BPM | الأكسجين: " + String(spo2) + "%") : "لا يوجد إصبع على المستشعر حالياً.";
      bot.sendMessage(CHAT_ID, caption, "");
    } else {
      bot.sendMessage(CHAT_ID, "تعذر إرسال الصورة، يرجى المحاولة مرة أخرى.", "");
    }
  }

  static unsigned long lastBotCheck = 0;
  if (WiFi.status() == WL_CONNECTED && (millis() - lastBotCheck > 1500)) {
    int numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    while (numNewMessages) {
      handleNewMessages(numNewMessages);
      numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    }
    lastBotCheck = millis();
  }
}
































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































/*
 * Author: عبدالله أحمد كامل
 * Student ID: 26030201
 * Created: 2026-11-15
 * Copyright (c) 2026. All rights reserved.
 * Unauthorized copying or submission of this code is prohibited.
 * Any use or modification—whether manual or AI-assisted—is prohibited without written permission from the owner.
 */
