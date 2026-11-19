# Smart IoT Patient Monitor (ESP32-CAM + MAX30102 + Telegram)

A prototype remote patient-monitoring system built around an AI-Thinker ESP32-CAM.
It reads heart rate and blood oxygen (SpO2) from a MAX30102 sensor, provides an SOS
button with a local buzzer, and talks to caregivers through a private Telegram bot:
alerts, live photos, and on-demand status reports.

> **Disclaimer:** This is an experimental hobby/educational project. It is **not a
> medical device**, has not been clinically validated, and must not replace certified
> medical equipment or human supervision.

## Features (latest version: v5)

- Heart rate and SpO2 measurement (SparkFun MAX3010x library, Maxim algorithm) in a
  dedicated FreeRTOS task
- Private Telegram bot, answering only the authorized chat ID:
  - `/start` – list of commands
  - `/status` – readings, reading age, camera and Wi-Fi state, free memory
  - `/photo` – capture and send a live photo
  - `/set_hr [min] [max]`, `/set_spo2 [min]`, `/set_absent [mins]` – alert limits (saved in flash)
  - `/pause [mins]`, `/resume` – temporarily pause the "no finger" alert
- Automatic alerts (with photo) when readings stay out of range, with cooldowns
- SOS button (1-second hold): urgent message, photo, and local buzzer; a pending SOS
  survives reboots until it is delivered
- Reliability: Wi-Fi/Telegram connectivity watchdog, message retries, sensor stall
  detection, hardware watchdog, hourly heartbeat, summary of events missed during outages

## Hardware

| Part | Notes |
|------|-------|
| ESP32-CAM (AI-Thinker) | Main controller and camera |
| MAX30102 module | I2C: SDA = GPIO14, SCL = GPIO15, powered from 3.3 V |
| SOS push button | GPIO13 to GND (internal pull-up) |
| Buzzer / LED | GPIO2 through an NPN transistor (e.g. 2N2222, 1 kΩ base resistor, 10 kΩ pull-down) |
| Power supply | Stable 5 V, at least 2 A (camera + Wi-Fi draw high current) |

## Software requirements

- Arduino IDE with the ESP32 board package (core 3.x)
- Libraries: UniversalTelegramBot, ArduinoJson (6.x),
  SparkFun MAX3010x Pulse and Proximity Sensor Library

## Setup

1. Create a Telegram bot with [@BotFather](https://t.me/BotFather) and note the token.
2. Get your chat ID (for example from an "ID bot" on Telegram).
3. Open the sketch and replace the placeholders (`YOUR_WIFI_SSID`,
   `YOUR_WIFI_PASSWORD`, `YOUR_TELEGRAM_BOT_TOKEN`, `YOUR_CHAT_ID`).
   **Never commit real credentials.**
4. The timezone rule in the sketch is set for Egypt; change `egyptTzRule` for other regions.
5. Select the board "AI Thinker ESP32-CAM", then compile and upload.

## Status

Prototype / work in progress. **Not yet tested on real hardware.**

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

## Notes

Developed with the help of AI-assisted code review and iteration.

## Author

Abdullah-A-Kamel

## License

MIT – see the `LICENSE` file.
