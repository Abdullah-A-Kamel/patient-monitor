# Changelog

Each version lives in its own folder and is kept **as it was written, including its
known bugs**. Every entry lists what that update fixed compared with the previous
version, and the issues that were found in it afterwards (fixed in the next version).

> All versions were improved through iterative code review (AI-assisted, by reading
> the code). **None has been tested on real hardware yet.** This is an experimental
> prototype, not a medical device.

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

**Known issues / limitations:**
- A recovered SOS is not marked as old after a reboot
- Missed-event log is kept in RAM only
- Offline buzzer is continuous
- `sendPostMessage` call may need adjusting for the installed library version
- Not tested on hardware
