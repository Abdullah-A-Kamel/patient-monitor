/*
 *IoT-based remote patient monitoring prototype (ESP32-CAM): heart rate & SpO2 sensing, SOS button, and Telegram alerts with live photos. Educational prototype, not a medical device.
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Preferences.h>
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

// ================= 4. Hardware Health & Alarm State =================
bool cameraOk = false;
bool sensorOk = false;
bool cameraAlertSent = false;
bool sensorAlertSent = false;

// Unified Buzzer Control Flags (Prevents conflicting digitalWrite calls)
volatile bool alarmBeepAck = false;
bool alarmSosActive = false;
bool alarmVitalsActive = false;
bool alarmWifiLost = false;
unsigned long alarmTimerEnd = 0;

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
volatile bool criticalLowReadingFlag = false;

// Persistent Dynamic Thresholds (Loaded from Flash via Preferences)
int maxHR = 120;
int minHR = 50;
int minSpO2 = 92;
unsigned long noFingerAlertMs = 300000; // Default 5 minutes (300,000 ms)

// SOS Task Flags
volatile bool sosRequested = false;
bool sendPhotoFlag = false;

// Cooldown & Persistence Timers (Initialized to allow immediate boot alerts)
unsigned long abnormalStartTime = 0;
unsigned long lastVitalsAlert = 0 - 60000UL;
unsigned long lastSosAlert = 0 - 15000UL;
unsigned long lastNoFingerAlert = 0 - 300000UL;
unsigned long lastSignalLossAlert = 0 - 60000UL;

unsigned long lastWifiReconnect = 0;
unsigned long wifiLostTime = 0;
const unsigned long VITALS_COOLDOWN_MS = 60000;
const unsigned long SOS_COOLDOWN_MS = 15000;
const unsigned long ABNORMAL_HOLD_MS = 15000;

// ================= 6. Unified Alarm State Manager =================
void updateAlarmPin() {
  bool shouldSound = alarmBeepAck || alarmSosActive || alarmVitalsActive || alarmWifiLost;
  digitalWrite(ALARM_PIN, shouldSound ? HIGH : LOW);
}

// ================= 7. Independent SOS Button Task (Core 1) =================
void buttonTask(void *pvParameters) {
  uint8_t held = 0;
  for (;;) {
    if (digitalRead(SOS_BUTTON) == LOW) {
      if (held < 255) held++;
      if (held == 100) { // 100 * 10ms = 1 full second press
        sosRequested = true;
        // Immediate short tactile beep to confirm button press registered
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

// ================= 8. Independent Sensor Task (Core 1) =================
void sensorTask(void *pvParameters) {
  if (!sensorOk) {
    vTaskDelete(NULL);
    return;
  }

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

    if (irBuffer[99] > 50000) {
      if (!fingerPresent) {
        lastValidReadingTime = millis(); // Reset valid timer upon finger placement
      }
      fingerPresent = true;
      lastFingerTime = millis();

      maxim_heart_rate_and_oxygen_saturation(irBuffer, BUFFER_LENGTH, redBuffer, &tempSpo2, &tempValidSpo2, &tempHR, &tempValidHR);

      // Update Heart Rate (Allow critically low values > 10 instead of hiding them)
      if (tempValidHR && tempHR > 10 && tempHR < 240) {
        heartRate = tempHR;
        validHeartRate = 1;
        lastValidReadingTime = millis();
      } else {
        validHeartRate = 0;
      }

      // Update SpO2 (Treat <= 70% as critical alert instead of discarding)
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

  esp_camera_fb_return(fb);
  return success;
}

// ================= 11. Reliable Alert Helper =================
bool sendAlertReliable(String message) {
  if (WiFi.status() != WL_CONNECTED) return false;
  for (int attempt = 0; attempt < 3; attempt++) {
    esp_task_wdt_reset();
    if (bot.sendMessage(CHAT_ID, message, "Markdown")) {
      return true;
    }
    delay(500);
  }
  return false;
}

// ================= 12. Telegram Command Handler =================
void handleNewMessages(int numNewMessages) {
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
      String report = "🏥 *تقرير حالة المريض:*\n";
      if (!sensorOk) {
        report += "❌ *خطأ:* مستشعر النبض غير متصل!\n";
      } else if (fingerPresent) {
        unsigned long ageSec = (millis() - lastValidReadingTime) / 1000;
        if (heartRate > 0 || spo2 > 0) {
          report += "❤️ النبض: *" + String(heartRate) + "* BPM\n";
          report += "🫁 الأكسجين (SpO2): *" + String(spo2) + "%*\n";
          report += "⏱️ عمر القراءة: قبل " + String(ageSec) + " ثانية\n";
        } else {
          report += "⏳ جاري تحليل الإشارة (الإصبع موضوع منذ " + String(ageSec) + " ثانية)...\n";
        }
      } else {
        unsigned long absentSec = (millis() - lastFingerTime) / 1000;
        report += "⚠️ *لا يوجد إصبع على المستشعر* (منذ " + String(absentSec) + " ثانية).\n";
      }
      report += "📷 الكاميرا: " + String(cameraOk ? "تعمل ✅" : "معطلة ❌") + "\n";
      report += "📶 الواي فاي: " + String(WiFi.RSSI()) + " dBm\n";
      report += "⚙️ الحدود: النبض (" + String(minHR) + "-" + String(maxHR) + ") | الأكسجين (>" + String(minSpO2) + "%) | تنبيه الغياب (" + String(noFingerAlertMs / 60000) + " دقيقة)";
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
          bot.sendMessage(CHAT_ID, "✅ تم حفظ حدود النبض الجديدة: من " + String(minHR) + " إلى " + String(maxHR), "");
        } else {
          bot.sendMessage(CHAT_ID, "❌ قيم غير صالحة! يجب أن يكون الحد الأدنى >= 30 والأعلى <= 220.", "");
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
      String welcome = "مرحباً بك في نظام المراقبة الطبية المطور 🏥\n\n";
      welcome += "الأوامر المتاحة:\n";
      welcome += "/status - تقرير النبض والأكسجين وعمر القراءة\n";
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

  // Load saved thresholds from Flash
  preferences.begin("patient_mon", false);
  minHR = preferences.getInt("minHR", 50);
  maxHR = preferences.getInt("maxHR", 120);
  minSpO2 = preferences.getInt("minSpO2", 92);
  noFingerAlertMs = preferences.getULong("absentMs", 300000);

  // Configure Watchdog Timer (ESP32 Arduino Core 3.x compatible)
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = 60000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_reconfigure(&wdt_config);
  esp_task_wdt_add(NULL);

  // Start SOS Button Task IMMEDIATELY (Independent of camera/sensor failures)
  xTaskCreatePinnedToCore(buttonTask, "ButtonTask", 2048, NULL, 3, NULL, 1);

  // Graceful Hardware Initialization (No infinite reboot loops)
  cameraOk = configInitCamera();

  Wire.begin(I2C_SDA, I2C_SCL);
  if (particleSensor.begin(Wire, I2C_SPEED_FAST)) {
    sensorOk = true;
    particleSensor.setup(60, 4, 2, 100, 411, 4096);
    // Allocated 8192 bytes stack for Maxim algorithm arrays
    xTaskCreatePinnedToCore(sensorTask, "SensorTask", 8192, NULL, 2, NULL, 1);
  } else {
    Serial.println("Warning: MAX30102 not found! Continuing with SOS & Camera.");
  }

  // Wi-Fi Setup with Auto-Reconnect
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);
  clientTCP.setCACert(TELEGRAM_CERTIFICATE_ROOT);
  clientTCP.setTimeout(10); // Prevent long TLS hangs

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 15000) {
    delay(500);
    esp_task_wdt_reset();
  }

  if (WiFi.status() == WL_CONNECTED) {
    String bootMsg = "✅ *تم تشغيل نظام مراقبة المريض.*\n";
    if (!cameraOk) {
      bootMsg += "⚠️ *تحذير:* فشل تهيئة الكاميرا!\n";
      cameraAlertSent = true;
    }
    if (!sensorOk) {
      bootMsg += "⚠️ *تحذير:* مستشعر النبض (MAX30102) غير متصل!\n";
      sensorAlertSent = true;
    }
    bot.sendMessage(CHAT_ID, bootMsg, "Markdown");
  } else {
    wifiLostTime = millis();
  }
}

// ================= 14. Main Loop (Runs on Core 1 by default) =================
void loop() {
  esp_task_wdt_reset();

  // Turn off temporary local alarm timers when expired
  if (alarmTimerEnd > 0 && millis() > alarmTimerEnd) {
    alarmTimerEnd = 0;
    alarmSosActive = false;
    alarmVitalsActive = false;
    updateAlarmPin();
  }

  // A. Wi-Fi Connection Management & Offline Fallback
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiLostTime == 0) wifiLostTime = millis();
    
    // Sound local alarm if Wi-Fi is down for > 2 minutes
    if (millis() - wifiLostTime > 120000) {
      alarmWifiLost = true;
      updateAlarmPin();
    }
    
    // Non-destructive reconnect every 30 seconds
    if (millis() - lastWifiReconnect > 30000) {
      WiFi.reconnect();
      lastWifiReconnect = millis();
    }

    // Reboot if completely disconnected for > 10 minutes
    if (millis() - wifiLostTime > 600000) {
      ESP.restart();
    }
  } else {
    if (wifiLostTime != 0) {
      wifiLostTime = 0;
      alarmWifiLost = false;
      updateAlarmPin();
      
      // Report deferred hardware faults once Wi-Fi connects
      if (!cameraOk && !cameraAlertSent) {
        if (sendAlertReliable("⚠️ *تنبيه عطل:* فشل تشغيل الكاميرا منذ الإقلاع.")) cameraAlertSent = true;
      }
      if (!sensorOk && !sensorAlertSent) {
        if (sendAlertReliable("⚠️ *تنبيه عطل:* مستشعر النبض غير متصل منذ الإقلاع.")) sensorAlertSent = true;
      }
    }
  }

  // B. Reliable SOS Handling (Flag stays active until message is delivered)
  if (sosRequested) {
    if (millis() - lastSosAlert >= SOS_COOLDOWN_MS) {
      alarmSosActive = true;
      alarmTimerEnd = millis() + 4000; // 4-second local alarm
      updateAlarmPin();

      String msg = "🚨 *استغاثة عاجلة (SOS)!* المريض يطلب المساعدة الآن.\n";
      if (sensorOk && fingerPresent && (heartRate > 0 || spo2 > 0)) {
        msg += "❤️ النبض: " + String(heartRate) + " | 🫁 الأكسجين: " + String(spo2) + "%";
      } else {
        msg += "⚠️ لا تتوفر قراءة إصبع حالياً.";
      }

      if (sendAlertReliable(msg)) {
        sosRequested = false; // Clear flag ONLY after confirmed Telegram delivery
        lastSosAlert = millis();
        if (cameraOk) sendPhotoTelegram();
      } else {
        // Keep local alarm longer if offline so nearby caregivers hear it
        alarmTimerEnd = millis() + 8000;
      }
    } else {
      // Clear duplicate press within 15s cooldown
      sosRequested = false;
    }
  }

  // C. Vitals Monitoring, Critical Low Alert, and Signal Loss Detection
  if (sensorOk && fingerPresent) {
    lastNoFingerAlert = millis(); // Reset absence timer

    // 1. Critical Low SpO2 (<= 70%) immediate alert
    if (criticalLowReadingFlag) {
      criticalLowReadingFlag = false;
      if (millis() - lastVitalsAlert >= VITALS_COOLDOWN_MS) {
        alarmVitalsActive = true;
        alarmTimerEnd = millis() + 4000;
        updateAlarmPin();
        String critMsg = "🚨 *تحذير حرج جداً!* انخفاض شديد في الأكسجين (*" + String(spo2) + "%*) أو خلل في تثبيت المستشعر. يرجى فحص المريض فوراً!";
        if (sendAlertReliable(critMsg)) {
          lastVitalsAlert = millis();
          if (cameraOk) sendPhotoTelegram();
        }
      }
    }

    // 2. Finger present for > 60s without any valid reading
    if (millis() - lastValidReadingTime > 60000 && (millis() - lastSignalLossAlert >= VITALS_COOLDOWN_MS)) {
      if (sendAlertReliable("⚠️ *تنبيه إشارة:* الإصبع موضوع على المستشعر منذ أكثر من دقيقة دون قراءة مستقرة. يرجى إعادة ضبط وضع الإصبع.")) {
        lastSignalLossAlert = millis();
      }
    }

    // 3. Persistent Abnormal Thresholds (Held for 15 seconds)
    if (validHeartRate && validSPO2) {
      bool isAbnormal = (heartRate > maxHR || heartRate < minHR || spo2 < minSpO2);
      if (isAbnormal) {
        if (abnormalStartTime == 0) {
          abnormalStartTime = millis();
        } else if (millis() - abnormalStartTime >= ABNORMAL_HOLD_MS) {
          if (millis() - lastVitalsAlert >= VITALS_COOLDOWN_MS) {
            alarmVitalsActive = true;
            alarmTimerEnd = millis() + 4000;
            updateAlarmPin();

            String alertMsg = "⚠️ *تحذير طبي مستمر!* اضطراب في المؤشرات الحيوية:\n";
            alertMsg += "❤️ النبض: *" + String(heartRate) + "* BPM\n";
            alertMsg += "🫁 الأكسجين: *" + String(spo2) + "%*";

            if (sendAlertReliable(alertMsg)) {
              lastVitalsAlert = millis();
              if (cameraOk) sendPhotoTelegram();
            }
          }
        }
      } else {
        abnormalStartTime = 0;
      }
    }
  } else if (sensorOk && !fingerPresent) {
    abnormalStartTime = 0;
    // 4. Sensor Removed / No Finger Alert (Default 5 minutes)
    if (millis() - lastFingerTime > noFingerAlertMs && (millis() - lastNoFingerAlert >= noFingerAlertMs)) {
      String absentMsg = "⚠️ *تنبيه عدم المراقبة:* لم يتم رصد إصبع المريض على المستشعر منذ " + String(noFingerAlertMs / 60000) + " دقائق.";
      if (sendAlertReliable(absentMsg)) {
        lastNoFingerAlert = millis();
      }
    }
  }

  // D. Manual Photo Command (/photo)
  if (sendPhotoFlag && WiFi.status() == WL_CONNECTED) {
    sendPhotoFlag = false;
    if (sendPhotoTelegram()) {
      String caption = (sensorOk && fingerPresent) ? ("❤️ النبض: " + String(heartRate) + " BPM | 🫁 الأكسجين: " + String(spo2) + "%") : "⚠️ لا يوجد إصبع على المستشعر حالياً.";
      bot.sendMessage(CHAT_ID, caption, "");
    } else {
      bot.sendMessage(CHAT_ID, "❌ تعذر إرسال الصورة، يرجى المحاولة مرة أخرى.", "");
    }
  }

  // E. Poll Incoming Telegram Commands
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

// This is for informational purposes only. For medical advice or diagnosis, consult a professional. AI responses may include mistakes.






















































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































































/*
 * Author: عبدالله أحمد كامل
 * Student ID: 26030201
 * Created: 2026-11-15
 * Copyright (c) 2026. All rights reserved.
 * Unauthorized copying or submission of this code is prohibited.
 * Any use or modification—whether manual or AI-assisted—is prohibited without written permission from the owner.
 */
