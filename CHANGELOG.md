# Changelog

Each version lives in its own folder and is kept **as it was written, including its
known bugs**. Every entry lists what that update fixed compared with the previous
version, and the issues that were found in it afterwards (fixed in the next version).

> All versions were improved through iterative code review (AI-assisted). Versions
> v0 to v5 were reviewed by reading the code; v5 was later compiled and ran on a real
> ESP32-CAM. v6, v7 and v7.1 were written after that and are **not yet fully
> validated on hardware**. This is an experimental prototype, not a medical device.

## v0 – initial version
Heart rate only (MAX30102), Telegram photo on demand, SOS button, buzzer on GPIO12.

**Known issues (found in review):**
- No SpO2 measurement
- Sensor reading blocked by network calls (polling, long delays), so beats/SOS could be missed
- Alerts sent on a single reading with no cooldown (message/photo flooding)
- Photo upload bugs: `uint16_t` length overflow, frame buffer leaked on failed connect, last chunk lost for some sizes
- Camera config struct not initialised
- Buzzer on GPIO12 (boot strapping pin)
- No Wi-Fi timeout/reconnect, no send-result checks, no watchdog
- Heart-rate value stayed stale after the finger was removed

## v1 – SpO2 and independent sensor task
**Fixes over v0:**
- Added SpO2 using the Maxim algorithm
- Sensor reading moved to its own FreeRTOS task
- Alerts require 15 s persistence and a cooldown
- SOS needs a 1-second hold
- Photo upload fixed (`size_t`, frame always returned, correct chunk loop)
- Camera config zero-initialised, PSRAM-aware, stale-frame discard
- Buzzer moved to GPIO2 (via transistor)
- Wi-Fi timeout and reconnect, alert retries, watchdog
- Added `/set_hr` and `/set_spo2`

**Known issues:**
- Alarms ignored during the first 60 s after boot (cooldown initialised to 0)
- SOS could be lost (press timing, cooldown, dropped when offline)
- Very low SpO2/HR readings were discarded and stale values kept
- No alert when the sensor was removed
- Reboot loop if camera or sensor failed
- Thresholds not validated or persisted

## v2 – robust SOS, persistence, graceful failures
**Fixes over v1:**
- SOS detection in a dedicated task; pending flag cleared only after confirmed delivery; confirmation beep
- Cooldowns initialised so boot-time alerts work
- Critical SpO2 (<= 70%) alert instead of discarding low readings
- Signal-loss and finger-absent alerts
- Thresholds validated and saved in flash (`Preferences`), `/set_absent`
- Camera/sensor failure no longer causes a reboot loop (degraded mode + fault reports)
- Unified alarm manager, 60 s watchdog, non-destructive Wi-Fi reconnect

**Known issues:**
- Alert logic required both HR and SpO2 to be valid
- Connectivity judged by Wi-Fi status only (router up / internet down undetected)
- Alarm timing depended on the blocking main loop
- Frozen I2C sensor not detected
- A Markdown formatting error could block an alert

## v3 – connectivity, timestamps, sensor stall detection
**Fixes over v2:**
- HR and SpO2 evaluated independently
- End-to-end Telegram check (`getMe`) instead of Wi-Fi status
- Alarm timer in a fast task (rollover-safe)
- I2C sensor stall detection
- Separate cooldown for critical alerts; plain-text fallback for failed Markdown
- NTP timestamps, heap monitoring, hourly heartbeat, fault reminders

**Known issues:**
- Buzzer sounded on any short Wi-Fi blip
- Restart every 10 min during internet outage lost a pending SOS
- Heartbeat message notified every hour
- Heap restart threshold could cause a reboot loop
- Stale critical flag could fire a late alert
- Race between tasks on the alarm pin

## v4 – single-owner alarm, grace period, pause
**Fixes over v3:**
- Alarm pin owned by one task (no race)
- 2-minute grace before the offline alarm; restart only on prolonged Wi-Fi loss
- Missed-events summary after an outage
- Silent hourly heartbeat (optional separate chat)
- Egypt DST timezone rule, wait for NTP sync
- Critical alert needs a fresh reading, duplicate alert suppressed
- `/pause` and `/resume`, real absence duration
- I2C at standard speed, auto-restart after 60 s stall

**Known issues:**
- `/pause` was cancelled immediately while the finger was on the sensor
- Possibly stale camera frames (`WHEN_EMPTY` with two buffers)
- Events lost during the first 3 minutes of an outage
- A single failed `getMe` forced a Wi-Fi reconnect
- No self-recovery when Telegram was down but Wi-Fi up

## v5 – persistent SOS and fixes
**Fixes over v4:**
- `/pause` cleared only when the finger returns
- Two stale frames discarded before each photo
- Any failed send is logged as a missed event
- Wi-Fi reconnect only after 2 min of continuous Telegram failure
- Pending SOS saved in flash and restored after reboot; restart after 30 min offline

**Hardware results:** compiled in Arduino IDE (after changing the `sendPostMessage` call, which returns a bool in the installed library) and ran on a real ESP32-CAM: boot, camera, Telegram commands and fresh photos worked on a phone hotspot.

**Known issues / limitations:**
- A recovered SOS is not marked as old after a reboot
- Missed-event log is kept in RAM only
- Offline buzzer is continuous
- On the home router the Telegram connection was unstable (works on a phone hotspot)

## v6 – secrets file, two Wi-Fi networks, phone-app endpoints
**Fixes and additions over v5:**
- Wi-Fi names/passwords, bot token and chat ID moved out of the sketch into `secrets.h` (a template `secrets.example.h` is included; the real file is never uploaded)
- Two Wi-Fi networks: tried in turn at boot, and the board switches to the next one after 2 minutes without Telegram access
- HTTP endpoints for the phone app: `/status` (JSON) and `/snapshot` (JPEG), protected by a key; a clearly labelled DEMO mode when the sensor is missing
- An alarm request can no longer cut a longer alarm; the offline buzzer beeps 2 s every 30 s instead of sounding continuously
- The boot message shows the IP address and the reset reason as text; a recovered SOS is marked as old
- Commands without a value reply with a usage message; the first 40 s after boot no longer suppress normal alerts

**Known issues:**
- Not validated on hardware
- No protection against password guessing; no SOS from the app

## v7 – SOS and video stream for the phone app, password lockout
**Additions over v6:**
- `/sos` endpoint: an SOS sent from the app follows the same path as the physical button (Telegram alert, photo, buzzer)
- Video `/stream` server on port 81 (its own `esp_http_server` task on core 0): one client at a time, 65 s maximum
- Lockout after 5 wrong passwords in a minute (60 s), also for the stream
- `/status` adds the alert limits, `sos_pending`, firmware version and device name

**Known issues (found at the first powered test on the breadboard):**
- The buzzer could sound without stopping: when an SOS could not be delivered the alarm was re-requested on every loop pass, and the pending SOS is restored from flash after a reboot
- A stuck-closed button (a 4-leg switch mounted rotated by 90 degrees) was treated as a held SOS press
- Heart rate and SpO2 jumped to implausible values (about 250 BPM, about 67% SpO2) with poor finger contact or movement, which produced false alarms

## v7.1 – button arming, limited alarms, mute, reading-quality filter
**Fixes over v7:**
- The SOS button counts only after it was seen released once since boot; a button still pressed 5 s after boot is reported on Telegram as stuck and ignored
- SOS delivery is retried every 10 s; the local alarm sounds at most 4 s every 30 s while delivery keeps failing
- Mute: `/silence [minutes]` (0 cancels) and a short button press (under 1 s) silence the buzzer
- Signal-quality gate on every 4-second window (average IR level and pulsatility); a bad window shows no numbers instead of wrong ones
- Heart rate accepted between 30 and 200; a value is shown after 3 accepted windows and is the median of the last 5; the critical SpO2 alert needs the median to be 70 or lower
- `/status` shows the signal quality (IR level and PI)

**Known issues / limitations:**
- Not yet re-tested on hardware; the quality thresholds are first guesses and may need tuning
- SpO2 and heart rate from the Maxim algorithm are approximate and not validated against a certified oximeter

## Android app v1.0 (`app/`)
- Device list: every board has its own address and its own password (the board's `API_KEY_STR`); the app stores only names and addresses, never passwords
- Device page: heart rate and SpO2 in two separate boxes, refreshed every 3 s; DEMO banner when the board sends demo values; photo on demand
- SOS button (with confirmation): notifies the board and records up to 60 s of the camera stream, saved on the phone as a Motion-JPEG AVI that can be shared
- Calm dark theme, no animations, Arabic right-to-left
- Built as an APK (GitHub Actions workflow included, or build locally with Flutter)
- Limits: Android only; same network as the board; plain HTTP (password in the URL), so use it on a trusted network and use a VPN for remote access; AVI plays in VLC / MX Player / on a PC
