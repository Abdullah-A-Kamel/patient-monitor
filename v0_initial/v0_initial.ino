#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include "MAX30105.h"
#include "heartRate.h"
#include "esp_camera.h"

// ================= 1. إعدادات الشبكة وتليجرام =================
const char* ssid = "YOUR_WIFI_SSID";          // اسم شبكة الواي فاي
const char* password = "YOUR_WIFI_PASSWORD";  // كلمة مرور الواي فاي
String BOTtoken = "YOUR_TELEGRAM_BOT_TOKEN";  // توكن البوت من BotFather
String CHAT_ID = "YOUR_CHAT_ID";              // رقم حسابك من IDBot

WiFiClientSecure clientTCP;
UniversalTelegramBot bot(BOTtoken, clientTCP);

// ================= 2. تعريف الدبابيس (Pins) =================
#define I2C_SDA 14        // توصيل طرف SDA لمستشعر النبض
#define I2C_SCL 15        // توصيل طرف SCL لمستشعر النبض
#define SOS_BUTTON 13     // توصيل زر الاستغاثة
#define ALARM_PIN 12      // توصيل الجرس واللمبة الحمراء

// ================= 3. إعدادات كاميرا ESP32-CAM (AI-Thinker) =================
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

MAX30105 particleSensor;
const byte RATE_SIZE = 4;
byte rates[RATE_SIZE];
byte rateSpot = 0;
long lastBeat = 0;
float beatsPerMinute;
int beatAvg = 0;

unsigned long lastTimeBotRan = 0;
const int botRequestDelay = 1000; // فحص رسائل تليجرام كل ثانية
bool sendPhotoFlag = false;

// ================= 4. دالة تهيئة الكاميرا =================
void configInitCamera() {
    camera_config_t config;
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
    config.pin_sscb_sda = SIOD_GPIO_NUM;
    config.pin_sscb_scl = SIOC_GPIO_NUM;
    config.pin_pwdn = PWDN_GPIO_NUM;
    config.pin_reset = RESET_GPIO_NUM;
    config.xclk_freq_hz = 20000000;
    config.pixel_format = PIXFORMAT_JPEG;

    // تقليل جودة الصورة قليلاً لضمان سرعة الإرسال عبر الواي فاي
    config.frame_size = FRAMESIZE_SVGA;
    config.jpeg_quality = 12;
    config.fb_count = 1;

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        Serial.printf("فشل تشغيل الكاميرا، كود الخطأ: 0x%x", err);
        return;
    }
}

// ================= 5. دالة التقاط وإرسال الصورة لتليجرام =================
String sendPhotoTelegram() {
    const char* myDomain = "api.telegram.org";
    String getAll = "";
    String getBody = "";

    camera_fb_t* fb = NULL;
    fb = esp_camera_fb_get();
    if (!fb) {
        Serial.println("فشل التقاط الصورة");
        return "Camera capture failed";
    }

    if (clientTCP.connect(myDomain, 443)) {
        String head = "--RandomNerdTutorials\r\nContent-Disposition: form-data; name=\"chat_id\"; \r\n\r\n" + CHAT_ID + "\r\n--RandomNerdTutorials\r\nContent-Disposition: form-data; name=\"photo\"; filename=\"patient.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n";
        String tail = "\r\n--RandomNerdTutorials--\r\n";

        uint16_t imageLen = fb->len;
        uint16_t extraLen = head.length() + tail.length();
        uint16_t totalLen = imageLen + extraLen;

        clientTCP.println("POST /bot" + BOTtoken + "/sendPhoto HTTP/1.1");
        clientTCP.println("Host: " + String(myDomain));
        clientTCP.println("Content-Length: " + String(totalLen));
        clientTCP.println("Content-Type: multipart/form-data; boundary=RandomNerdTutorials");
        clientTCP.println();
        clientTCP.print(head);

        uint8_t* fbBuf = fb->buf;
        size_t fbLen = fb->len;
        for (size_t n = 0; n < fbLen; n = n + 1024) {
            if (n + 1024 < fbLen) {
                clientTCP.write(fbBuf, 1024);
                fbBuf += 1024;
            }
            else if (fbLen % 1024 > 0) {
                size_t remainder = fbLen % 1024;
                clientTCP.write(fbBuf, remainder);
            }
        }
        clientTCP.print(tail);
        esp_camera_fb_return(fb);

        int waitTime = 10000;
        long startTimer = millis();
        boolean state = false;

        while ((startTimer + waitTime) > millis()) {
            delay(100);
            while (clientTCP.available()) {
                char c = clientTCP.read();
                if (state == true) getBody += String(c);
                if (c == '\n') {
                    if (getAll.length() == 0) state = true;
                    getAll = "";
                }
                else if (c != '\r') {
                    getAll += String(c);
                }
                startTimer = millis();
            }
            if (getBody.length() > 0) break;
        }
        clientTCP.stop();
    }
    return getBody;
}

// ================= 6. معالجة الأوامر الواردة من تليجرام =================
void handleNewMessages(int numNewMessages) {
    for (int i = 0; i < numNewMessages; i++) {
        String chat_id = String(bot.messages[i].chat_id);
        if (chat_id != CHAT_ID) continue; // تجاهل أي رسائل من غرباء

        String text = bot.messages[i].text;

        if (text == "/photo") {
            bot.sendMessage(CHAT_ID, "جاري التقاط صورة حية للمريض مع القراءات...", "");
            sendPhotoFlag = true;
        }
        else if (text == "/status") {
            String report = "📊 *تقرير حالة المريض الحالي:*\n";
            report += "❤️ معدل النبض: " + String(beatAvg) + " نبضة/دقيقة\n";
            bot.sendMessage(CHAT_ID, report, "Markdown");
        }
        else if (text == "/start") {
            String welcome = "مرحباً بك في نظام الرعاية الطبية الذكي 🏥\n";
            welcome += "الأوامر المتاحة:\n";
            welcome += "/photo - لتصوير المريض فوراً وإرسال حالته\n";
            welcome += "/status - لمعرفة معدل النبض الحالي\n";
            bot.sendMessage(CHAT_ID, welcome, "");
        }
    }
}

// ================= 7. الإعداد الرئيسي (Setup) =================
void setup() {
    Serial.begin(115200);
    pinMode(SOS_BUTTON, INPUT_PULLUP); // تفعيل المقاومة الداخلية للزر
    pinMode(ALARM_PIN, OUTPUT);
    digitalWrite(ALARM_PIN, LOW);

    configInitCamera(); // تشغيل الكاميرا

    // تشغيل مستشعر النبض على الدبابيس المخصصة
    Wire.begin(I2C_SDA, I2C_SCL);
    if (!particleSensor.begin(Wire, I2C_SPEED_FAST)) {
        Serial.println("لم يتم العثور على مستشعر النبض MAX30102!");
    }
    particleSensor.setup();
    particleSensor.setPulseAmplitudeRed(0x0A);

    // الاتصال بالواي فاي
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid, password);
    clientTCP.setCACert(TELEGRAM_CERTIFICATE_ROOT);

    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
    }
    Serial.println("\nتم الاتصال بالواي فاي بنجاح!");
    bot.sendMessage(CHAT_ID, "✅ تم تشغيل نظام مراقبة المريض بنجاح وجاهز للعمل.", "");
}

// ================= 8. الحلقة المستمرة (Loop) =================
void loop() {
    // أ. قراءة مستشعر النبض باستمرار
    long irValue = particleSensor.getIR();
    if (checkForBeat(irValue) == true) {
        long delta = millis() - lastBeat;
        lastBeat = millis();
        beatsPerMinute = 60 / (delta / 1000.0);

        if (beatsPerMinute < 255 && beatsPerMinute > 20) {
            rates[rateSpot++] = (byte)beatsPerMinute;
            rateSpot %= RATE_SIZE;
            beatAvg = 0;
            for (byte x = 0; x < RATE_SIZE; x++) beatAvg += rates[x];
            beatAvg /= RATE_SIZE;
        }
    }

    // ب. فحص زر الاستغاثة (SOS)
    if (digitalRead(SOS_BUTTON) == LOW) {
        digitalWrite(ALARM_PIN, HIGH); // تشغيل الجرس واللمبة
        bot.sendMessage(CHAT_ID, "🚨 *تنبيه طوارئ عاجل!* المريض ضغط على زر الاستغاثة (SOS)!\n❤️ النبض الحالي: " + String(beatAvg), "Markdown");
        sendPhotoTelegram(); // إرسال صورة فورية للمريض
        delay(3000);
        digitalWrite(ALARM_PIN, LOW);
    }

    // ج. فحص حالة الخطر التلقائية (إذا وضع الإصبع والنبض مرتفع جداً أو منخفض)
    if (irValue > 50000 && (beatAvg > 120 || (beatAvg > 0 && beatAvg < 50))) {
        digitalWrite(ALARM_PIN, HIGH);
        bot.sendMessage(CHAT_ID, "⚠️ *تحذير طبي!* اضطراب في معدل ضربات القلب: " + String(beatAvg) + " BPM", "Markdown");
        sendPhotoTelegram();
        delay(5000);
        digitalWrite(ALARM_PIN, LOW);
    }

    // د. تنفيذ طلب التصوير اليدوي (/photo)
    if (sendPhotoFlag) {
        sendPhotoTelegram();
        bot.sendMessage(CHAT_ID, "❤️ معدل النبض المرافق للصورة: " + String(beatAvg) + " BPM", "");
        sendPhotoFlag = false;
    }

    // هـ. التحقق من رسائل تليجرام الجديدة
    if (millis() > lastTimeBotRan + botRequestDelay) {
        int numNewMessages = bot.getUpdates(bot.last_message_received + 1);
        while (numNewMessages) {
            handleNewMessages(numNewMessages);
            numNewMessages = bot.getUpdates(bot.last_message_received + 1);
        }
        lastTimeBotRan = millis();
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
