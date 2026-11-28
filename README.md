# Smart Electricity Usage and Fault Monitor

An ESP32-based energy meter and protection system. It measures voltage, current, power and energy, detects electrical faults, trips a relay to disconnect the load, and streams everything over MQTT to a live web dashboard. The whole system runs in the Wokwi simulator, so no hardware is needed.

| | |
|---|---|
| Simulation | https://wokwi.com/projects/481913448128272385 |
| Live dashboard | https://smart-usage-n-fault-monitor-dashboard.netlify.app |

## Contents
- [Features](#features)
- [Architecture](#architecture)
- [Hardware](#hardware)
- [Protection logic](#protection-logic)
- [MQTT interface](#mqtt-interface)
- [Running the project](#running-the-project)
- [Test scenarios](#test-scenarios)
- [Design decisions](#design-decisions)
- [Limitations](#limitations)
- [Future work](#future-work)

## Features

**Metering**
- Voltage, current, real power, apparent power and cumulative energy (kWh)
- Slab-based electricity bill, projected monthly bill and CO2 estimate
- Peak power and peak current tracking
- 16-sample ADC averaging plus an exponential moving average filter

**Protection**
- Detects undervoltage, overvoltage, overcurrent and overpower
- A fault must persist for 3 consecutive samples (1.5 s) before it trips, so short spikes are ignored
- Trip relay disconnects the load, and the metered load current drops to zero
- Voltage faults auto-reclose after 5 s of healthy voltage; current and power faults stay latched until reset
- A reset is refused while the fault condition is still present

**Connectivity**
- MQTT telemetry every second, a separate event stream, and retained device status
- Last Will message so the dashboard shows when the device drops offline
- Remote commands: open/close relay, reset fault, reset energy, mute alarm, change thresholds
- Automatic WiFi and broker reconnection; the control loop never blocks on the network

**Local interface**
- 128x64 OLED with three pages (live, billing, system) and a blinking fault bar
- Green/red status LEDs, pulsing buzzer alarm
- Two push buttons for reset, energy clear, page change and mute

**Persistence**
- Energy, trip count and thresholds are stored in flash (NVS) and survive a reboot

## Architecture

```mermaid
flowchart LR
  subgraph ESP32
    S[Sampling + filter] --> P[Protection logic]
    P --> R[Relay / LEDs / Buzzer]
    S --> E[Energy + billing]
    P --> M[MQTT client]
    E --> M
    S --> O[OLED]
  end
  M <-->|data, event, status, config, cmd| B[(MQTT broker)]
  B <-->|WebSocket| D[Web dashboard]
```

## Hardware

Voltage and current are supplied by two potentiometers in the simulation: the voltage pot maps to 180-270 V and the current pot to 0-15 A.

| Component | ESP32 pin |
|---|---|
| Voltage input (potentiometer) | GPIO 34 |
| Current input (potentiometer) | GPIO 35 |
| OLED SSD1306 SDA / SCL | GPIO 21 / 22 |
| Green LED (normal) | GPIO 18 |
| Red LED (fault) | GPIO 19 |
| Buzzer | GPIO 23 |
| Trip relay | GPIO 27 |
| Reset button | GPIO 25 |
| Page button | GPIO 26 |

<img width="801" height="680" alt="Screenshot 2026-11-28 120203" src="https://github.com/user-attachments/assets/6c780a5a-e25b-490e-be6c-00719bd31982" />

Buttons: reset short press clears a fault, long press (3 s) clears energy; page short press changes the OLED page, long press (1.5 s) mutes the alarm.

## Protection logic

| Fault | Condition (default) | Recovery |
|---|---|---|
| Undervoltage | V < 207 V | Auto-reclose after 5 s in range |
| Overvoltage | V > 253 V | Auto-reclose after 5 s in range |
| Overcurrent | I > 10 A | Manual reset, only when cleared |
| Overpower | P > 2200 W | Manual reset, only when cleared |

Thresholds can be changed from the dashboard and are saved to flash. Evaluation order is undervoltage, overvoltage, overcurrent, overpower. The first match is reported.

## MQTT interface

All topics sit under a base path set in the firmware (`BASE`) and the dashboard.

| Topic | Direction | Retained | Content |
|---|---|---|---|
| `<base>/data` | device to cloud | no | Telemetry, once per second |
| `<base>/event` | device to cloud | no | TRIP, RESET, RESET_DENIED, AUTO_RECLOSE, MANUAL_OFF, CONFIG, MUTE, ENERGY_RESET, BOOT |
| `<base>/status` | device to cloud | yes | `online`, or `offline` via Last Will |
| `<base>/config` | device to cloud | yes | Active thresholds |
| `<base>/cmd` | cloud to device | no | Commands |

Telemetry example:
```json
{"ts":1790000000,"voltage":229.8,"current":4.12,"power":899.4,"apparent":946.8,"pf":0.95,
 "energy":0.0132,"bill":50.07,"projKwh":12.4,"projBill":135.0,"co2":0.011,
 "peakPower":1204.5,"peakCurrent":5.6,"relay":true,"fault":false,"status":"NORMAL",
 "trips":0,"muted":false,"rssi":-60,"uptime":182,"simScale":60}
```

Commands:
```json
{"cmd":"relay","state":"off"}
{"cmd":"relay","state":"on"}
{"cmd":"reset_fault"}
{"cmd":"reset_energy"}
{"cmd":"mute","value":true}
{"cmd":"config","vMin":207,"vMax":253,"iMax":10,"pMax":2200}
```
<img width="1877" height="848" alt="image" src="https://github.com/user-attachments/assets/cef7f390-313e-47d2-b28b-874b3f267365" />

## Running the project

1. Open the Wokwi project (link above), or create a new ESP32 project and replace `sketch.ino`, `diagram.json` and `libraries.txt` with the files in this repository.
2. Press Play. The OLED shows readings and the serial monitor prints a line every 500 ms.
3. Open `dashboard.html` (or the hosted link). The simulation must be running for data to appear.
4. The broker is public. Replace the `suryansh-7f3a` part of `BASE` in `sketch.ino` with your own unique string and enter the same value in the dashboard's "Topic base" box.

Libraries: PubSubClient, ArduinoJson (v7), Adafruit GFX, Adafruit SSD1306.

## Test scenarios

| Action | Expected result |
|---|---|
| Raise the current pot above about 10 A and hold | After 1.5 s: OVERCURRENT trip, relay opens, red LED and buzzer on, current reads 0 A, event logged |
| Press reset with the pot still high | Reset refused, `RESET_DENIED` event |
| Lower the pot, press reset | Relay closes, green LED on, `RESET` event |
| Move the voltage pot below about 207 V | UNDERVOLTAGE trip; 5 s after voltage recovers, the relay recloses by itself |
| Click "Open relay" on the dashboard | Load disconnected, status MANUAL_OFF |
| Change Max current in the dashboard and apply | Limit marker moves; the new value persists after restarting the sim |
| Stop the simulation | Dashboard device status changes to offline (Last Will) |

## Design decisions

- **Debounced trips.** Real mains readings are noisy, so a single bad sample should not disconnect a load.
- **Latching for current faults, auto-reclose for voltage faults.** A brownout usually clears by itself. An overcurrent may indicate a short circuit, so a person must confirm before power is restored.
- **Load current is zeroed when the relay is open.** The metered values reflect what the load is actually drawing, while the fault check keeps using the requested load so a reset can be validated.
- **Non-blocking network code.** Protection and display keep running when WiFi or the broker is down.
- **Simulation clock.** Energy accumulates at 60 simulated seconds per real second (`SIM_SCALE`), so billing figures are visible during a short demo. Set it to 1 for real time.
- **Separate event stream.** Events are discrete and need a history, while telemetry only needs the latest value, so they use different topics.

## Limitations

- Voltage and current are simulated with potentiometers; the power factor is a fixed 0.95.
- The tariff slabs and CO2 factor are illustrative values, not a specific utility's rates.
- The public MQTT broker has no authentication or encryption on the device side (port 1883).
- Energy is saved to flash every 60 s, so a sudden power loss can lose up to a minute of readings.

## Future work

- Real sensing with a ZMPT101B voltage sensor and an SCT-013 current clamp, using true RMS sampling and measured power factor
- MQTT over TLS with per-device credentials
- Long-term storage and graphs (InfluxDB and Grafana)
- OTA firmware updates
- Multi-device support with per-room metering

## Repository layout

```
sketch.ino       ESP32 firmware
diagram.json     Wokwi circuit
libraries.txt    Wokwi library list
dashboard.html   Live web dashboard (MQTT over WebSocket)
README.md
```
