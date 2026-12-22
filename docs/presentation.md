# Two-way smart doorbell: presentation companion

Slide deck: https://claude.ai/artifact/5x7UMiyrpGJbiYqYFYfVHm (full speaker notes are on each slide).
This file holds the diagram specs in text form (Mermaid + ASCII) so they can go in the report or README.

## Slide outline

| # | Slide | Key content |
|---|---|---|
| 1 | Title | Aziz Gofurov · SE1-24; broker, two topics, GPIO 25 |
| 2 | Problem | One-way bell vs two-way bell; exact busy message |
| 3 | System at a glance | Door OLED → broker + Flask → Telegram phone and web dashboard |
| 4 | Architecture | Door / network / server+phone zones |
| 5 | Physical setup | Bell with TTP223 inside, 3-wire cable, ESP32 box beside it, Wokwi mapping |
| 6 | Wiring | Pin table, INPUT_PULLUP vs INPUT_PULLDOWN, debounce, low-voltage safety |
| 7 | Data flow | Eight-step round trip |
| 8 | Backend | paho-mqtt, Telegram HTTPS, Flask routes, why reloader is off |
| 9 | Telegram snapshot | Alert + inline buttons, after-tap edit; sendMessage / callback_query / answerCallbackQuery / editMessageText |
| 10 | Dashboard snapshot | Screenshots of `templates/index.html` in Ringing and Replied states |
| 11 | Door screen | Idle, Ringing, Reply OLED layouts (60 s ring timeout, 15 s reply reset) |
| 12 | Logs | ESP32 serial and Flask console lines for one ring |
| 13–14 | Firmware code | `pollTrigger()`, `publishRing()`, `onMqttMessage()` |
| 15–16 | Backend code | `on_connect`, `on_message`, `tg_call`, `mqtt_publish`, `/api/reply` |

## Diagram 1: outdoor doorbell + touch sensor + ESP32 project box

```
   OUTSIDE WALL (front door)
  ┌──────────────────┐                        ┌───────────── weather-sealed project box ─────────────┐
  │  DOORBELL        │                        │                                                       │
  │  ┌────────────┐  │   3-wire low-voltage   │  ┌──────────────┐     ┌──────────────────────┐        │
  │  │ bell cap   │  │   cable (3.3 V logic)  │  │ ESP32 DevKit │ I²C │ SSD1306 OLED 128×64   │◄ clear │
  │  │ ┌────────┐ │  │                        │  │              ├────►│ (0x3C) door screen    │  window│
  │  │ │ TTP223 │ │  │  VCC (red)  ──────────────►│ 3V3          │21/22└──────────────────────┘        │
  │  │ │ module │ │  │  GND (black)──────────────►│ GND          │     ┌──────────────────────┐        │
  │  │ └────────┘ │  │  OUT (blue) ──────────────►│ GPIO 25 (D25)│ 27  │ passive buzzer        │        │
  │  └────────────┘  │                        │  │              ├────►│ + status LED (26)     │        │
  │  visitor taps    │                        │  └──────┬───────┘     └──────────────────────┘        │
  │  the cap         │                        │         │ 5 V        cable glands at the bottom        │
  └──────────────────┘                        └─────────┼─────────────────────────────────────────────┘
                                                        │ 5 V DC only (no AC mains outdoors)
                                              ┌─────────┴─────────┐
                                              │ USB 5 V adapter    │  (indoors)
                                              └───────────────────┘

  Wokwi (class demo) uses the same pins: wokwi-pushbutton GPIO 25 ↔ GND stands in for the TTP223;
  set TRIGGER_USE_TTP223 to 1 in src/main.cpp for the real sensor (INPUT_PULLDOWN, active HIGH).
```

## Diagram 2: system architecture

```mermaid
flowchart LR
  subgraph Door["Outside · at the door"]
    T["TTP223 touch pad<br/>inside bell cap"] -->|OUT → GPIO 25| E["ESP32 in sealed box"]
    E -->|I²C 21/22| O["SSD1306 OLED"]
    E -->|GPIO 27 / 26| B["Buzzer + LED"]
  end
  subgraph Net["Network"]
    W["Wi-Fi 2.4 GHz"] --> M[("MQTT broker<br/>turin.iotserver.uz:2890")]
  end
  subgraph Owner["Server · phone"]
    F["Flask backend app.py<br/>paho-mqtt loop_start()"]
    D["Web dashboard :5000"]
    TG["Telegram Bot API"]
    P["Owner's phone"]
  end
  E <--> W
  M <-->|ring / reply topics| F
  F <--> D
  F <-->|HTTPS sendMessage / getUpdates| TG
  TG <--> P
```

## Diagram 3: end-to-end two-way data flow

```mermaid
sequenceDiagram
  autonumber
  participant V as Visitor
  participant E as ESP32 (outdoor box)
  participant M as MQTT broker :2890
  participant F as Flask app.py
  participant T as Telegram Bot API
  participant O as Owner (phone / web UI)
  V->>E: tap bell cap (TTP223 → D25)
  E->>E: debounce 50 ms, chime, OLED "Ringing..."
  E->>M: PUBLISH ttpu/gofurov/doorbell/ring {"event":"ring"}
  M->>F: on_message() (subscribed, QoS 1)
  F->>F: state → Ringing (dashboard)
  F->>T: HTTPS POST sendMessage + inline keyboard
  T->>O: "Someone is at the door!" + buttons
  O->>T: tap "Send: Busy / Leave Package" (or dashboard POST /api/reply)
  T->>F: callback_query via getUpdates long-poll
  F->>M: PUBLISH ttpu/gofurov/doorbell/reply "BUSY / NOT HOME — COME BACK LATER. COURIERS: LEAVE PACKAGE AT DOOR." (QoS 1)
  M->>E: onMqttMessage()
  E->>V: OLED "MESSAGE FROM OWNER" + double beep + LED on
```
