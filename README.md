# Smart IoT Patient Monitor (ESP32-CAM + MAX30102 + Telegram + Android app)

A prototype remote patient-monitoring system built around an AI-Thinker ESP32-CAM.
It measures heart rate and blood oxygen (SpO2) with a MAX30102 sensor, has an SOS button
with a local buzzer, and talks to caregivers through a private Telegram bot (alerts, live
photos, status reports). A companion Android app shows the readings, takes photos, and
records a short video when SOS is pressed.

> **Disclaimer:** This is an experimental educational project. It is **not a medical
> device**, has not been clinically validated, and must not replace certified medical
> equipment or human supervision. The SpO2 and heart-rate values come from a low-cost
> optical sensor and are approximate. Blood pressure is **not** measured.

## Latest version: v7.1

**Board (ESP32-CAM)**
- Heart rate and SpO2 (SparkFun MAX3010x library, Maxim algorithm) in a dedicated FreeRTOS task, with a signal-quality check and median smoothing so bad contact or movement shows no numbers instead of wrong ones
- Private Telegram bot answering only the authorized chat ID: `/start`, `/status`, `/photo`, `/pause [mins]`, `/resume`, `/set_hr [min] [max]`, `/set_spo2 [min]`, `/set_absent [mins]`, `/silence [mins]`
- Automatic alerts (with photo) when readings stay out of range, with cooldowns; critical SpO2 alert
- SOS button (1-second hold): Telegram message, photo and local buzzer; the SOS survives reboots until it is delivered; a short press mutes the buzzer; a stuck button is detected and reported
- Reliability: Telegram connectivity watchdog, two Wi-Fi networks with automatic fallback, message retries, sensor stall detection, hardware watchdog, hourly silent heartbeat, summary of events missed during an outage
- HTTP API for the app (local network, protected by a device password, lockout after 5 wrong attempts per minute):
  `/status` (JSON), `/snapshot` (JPEG), `/sos`, and a video `/stream` on port 81

**Android app (`app/`)**
- Device list with a separate password for each device (passwords are never stored in the app)
- Heart rate and SpO2 in two separate boxes, refreshed every 3 seconds; photo on demand
- SOS button that also records up to 60 seconds of video from the camera (saved as AVI on the phone, shareable)
- See `app/README.md` for building the APK

## Hardware

| Part | Notes |
|------|-------|
| ESP32-CAM (AI-Thinker) | Controller and camera |
| MAX30102 module | I2C: SDA = GPIO14, SCL = GPIO15, powered from the board's 3V3 |
| SOS push button | GPIO13 to GND (internal pull-up) |
| Buzzer + LED | GPIO2 through a 1 kΩ resistor to the base of an NPN transistor (2N2222A), 10 kΩ from base to GND, emitter to GND, buzzer (5 V active) and LED (with 330 Ω) from 5 V to the collector |
| Power | Stable 5 V, at least 2 A; a 470 to 1000 µF capacitor across the 5 V rails helps (check polarity) |

Avoid GPIO0, GPIO12 and GPIO16 for your own wiring (boot and PSRAM pins).

## Software requirements
- Arduino IDE 2.x with the ESP32 board package (core 4.0.0 was used), board "AI Thinker ESP32-CAM", partition scheme "Huge APP"
- Libraries: UniversalTelegramBot, ArduinoJson **6.x**, SparkFun MAX3010x Pulse and Proximity Sensor Library

## Setup
1. Create a Telegram bot with [@BotFather](https://t.me/BotFather) and note the token; find your chat ID with an ID bot, and send `/start` to your bot once.
2. Open a version folder (for example `v7_1_button_quality_silence`), copy `secrets.example.h` to `secrets.h`, and fill in your Wi-Fi names and passwords, bot token, chat ID, and the device password (`API_KEY_STR`: letters, digits, `-` and `_` only).
   **Never upload or paste `secrets.h`.**
3. Select the board, compile and upload. The boot message in Telegram shows the board's IP address, which you enter in the app.

## Status
Prototype, work in progress. Tested on real hardware: the ESP32-CAM, camera, Telegram bot and fresh photos (v5, on a phone hotspot), and a first powered run of the breadboard build that exposed the problems fixed in v7.1. **v6, v7, v7.1 and the Android app are not yet fully validated**; sensor accuracy has not been compared with a certified oximeter.

## Version history
Every version of the sketch is kept in its own folder, including its known bugs.
See [CHANGELOG.md](CHANGELOG.md) for what each update fixed.

| Folder | Summary |
|--------|---------|
| `v0_initial` | Heart rate only, first version |
| `v1_spo2_sensor_task` | SpO2 and independent sensor task |
| `v2_buttontask_persist` | Dedicated SOS task, persistent settings |
| `v3_connectivity` | Telegram connectivity watchdog, NTP, heartbeat |
| `v4_single_owner_alarm` | Single-owner alarm, grace period, pause |
| `v5_persistent_sos` | Persistent SOS, stale-frame and reconnect fixes |
| `v6_secrets_multiwifi_api` | Secrets file, two Wi-Fi networks, phone-app endpoints |
| `v7_sos_stream_lockout` | SOS and video stream for the app, password lockout |
| `v7_1_button_quality_silence` | Button arming, limited alarms, mute, reading-quality filter |
| `app` | Android app (Flutter) |

## Security and privacy notes
- The board speaks plain HTTP on the local network and the device password travels in the URL. Use it only on a network you trust; for access from outside the home use a VPN, never port forwarding.
- Photos and videos show a patient: keep them private and share them only with consent.
- Telegram bot chats are not end-to-end encrypted.

## License
MIT. See the `LICENSE` file. Author and copyright details are in the header of each sketch.
