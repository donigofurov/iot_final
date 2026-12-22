# IoT Smart Doorbell: ESP32 (Wokwi) + Flask + MQTT + Telegram

A visitor taps the doorbell. The ESP32 chimes, shows **"Ringing... Waiting for reply"** on the OLED and
publishes `{"event": "ring"}` over MQTT. The Flask bridge receives the ring, sends you a Telegram message
with an inline button, and updates a web dashboard. When you tap **"Send: Busy / Leave Package"** (in
Telegram or on the dashboard), the door screen shows:

```
BUSY / NOT HOME — COME BACK LATER. COURIERS: LEAVE PACKAGE AT DOOR.
```

```
 ┌──────────── ESP32 (Wokwi) ────────────┐        MQTT  turin.iotserver.uz:2890        ┌──── backend/app.py ────┐
 │ Button/TTP223 (GPIO25) ─► ring        │ ─ ttpu/gofurov/doorbell/ring  {"event":"ring"} ─►│ Flask dashboard :5000 │──► Telegram sendMessage
 │ OLED SSD1306 (21/22) ◄─ reply text    │ ◄─ ttpu/gofurov/doorbell/reply  "<text>" ───────│ MQTT bridge           │◄── Telegram button (getUpdates)
 │ LED GPIO26, buzzer GPIO27             │                                                 └───────────────────────┘
 └───────────────────────────────────────┘
```

## Project layout

```
final project/
├── platformio.ini            ESP32 build (esp32dev, PubSubClient, SSD1306, GFX, ArduinoJson)
├── wokwi.toml                Tells the Wokwi VS Code extension which firmware to run
├── diagram.json              Wokwi circuit: ESP32 + OLED + pushbutton + LED + buzzer
├── src/main.cpp              Firmware
└── backend/
    ├── app.py                Flask + paho-mqtt + Telegram long-polling bridge
    ├── templates/index.html  Dashboard
    ├── requirements.txt
    └── .env.example          Copy to .env and fill in the Telegram token and chat ID
```

## Wiring

| Part | Pin | ESP32 |
|---|---|---|
| Doorbell (Wokwi pushbutton) | leg 1 / leg 2 | **GPIO 25** / GND (`INPUT_PULLUP`, active LOW) |
| SSD1306 OLED 128×64 (0x3C) | SDA / SCL / VCC / GND | **GPIO 21** / **GPIO 22** / 3V3 / GND |
| Status LED (via 220 Ω) | anode | GPIO 26 |
| Passive buzzer | + / − | GPIO 27 / GND |

**Using a real TTP223 touch sensor:** wire `VCC → 3V3`, `GND → GND`, `OUT → D25` (the same signal pin as the
button). In `src/main.cpp`, change `#define TRIGGER_USE_TTP223 0` to `1`. That switches the pin to
`INPUT_PULLDOWN` and active-HIGH. No other pins change.

## Step 1: Create the Telegram bot

1. In Telegram, open **@BotFather**, send `/newbot` and follow the prompts. Copy the **token**
   (`123456789:AA...`).
2. Open your new bot and press **Start**. You'll get your chat ID in step 2.4.

## Step 2: Start the Flask backend

Windows (PowerShell):

```powershell
cd "D:\fILES\project\iot\final project\backend"
python -m venv .venv
.\.venv\Scripts\Activate.ps1
pip install -r requirements.txt
copy .env.example .env
notepad .env          # paste TELEGRAM_BOT_TOKEN (leave TELEGRAM_CHAT_ID for now)
python app.py
```

macOS/Linux: run `python3 -m venv .venv && source .venv/bin/activate`, then the same commands, using
`cp` instead of `copy`.

1. The console should print `MQTT connected to turin.iotserver.uz:2890` and `Telegram bot @yourbot ready`.
2. Open **http://localhost:5000**. The MQTT chip should be green.
3. If you haven't set `TELEGRAM_CHAT_ID` yet, send `/start` to your bot. It replies with
   `Your chat ID is: 123456789`.
4. Put that number in `.env` as `TELEGRAM_CHAT_ID`, then stop the server (Ctrl+C) and run `python app.py`
   again.

> The server runs with `debug=False, use_reloader=False` so that the MQTT `loop_start()` and the Telegram
> poller start only once. Telegram uses long-polling (`getUpdates`), so you don't need ngrok or a public URL.
> At startup the server removes any old webhook.

## Step 3: Build and run the Wokwi simulation

Requirements: VS Code with the **PlatformIO IDE** extension and the **Wokwi Simulator** extension. The
Wokwi extension needs a free license: press F1, run `Wokwi: Request a New License`, and follow the prompts.

1. In VS Code, use **File → Open Folder** to open `D:\fILES\project\iot\final project`.
2. Build the firmware with the PlatformIO **✓ Build** button, or from a terminal:
   ```
   pio run
   ```
   This produces `.pio/build/esp32dev/firmware.bin` and `firmware.elf`, which `wokwi.toml` points to.
3. Press **F1 → `Wokwi: Start Simulator`**. You can also open `diagram.json` and press ▶.
4. In the serial monitor (115200), you should see:
   ```
   [WiFi] connecting to Wokwi-GUEST.... OK, IP 10.10.0.2
   [MQTT] connecting to turin.iotserver.uz:2890 as doorbell-esp32-... connected
   [MQTT] subscribed to ttpu/gofurov/doorbell/reply
   ```
   The OLED shows **SMART DOORBELL / Ready - Tap to Ring** with `WiFi:OK MQTT:OK`.

## Step 4: Test the full two-way loop

| # | Action | Expected result |
|---|---|---|
| 1 | Click the green **DOORBELL** button in Wokwi (a short click) | Ding-dong chime. The LED blinks and the OLED shows **Ringing... Waiting for reply**. Serial prints `publish ttpu/gofurov/doorbell/ring {"event":"ring"} -> ok` |
| 2 | Look at the Flask console and the dashboard | `MQTT <- ttpu/gofurov/doorbell/ring`. The dashboard status changes to **Ringing** and shows the last-ring time |
| 3 | Look at your phone | Telegram message: "🔔 Someone is at the door!" with two buttons |
| 4 | Tap **Send: Busy / Leave Package** in Telegram | Telegram shows "Sent to the door screen ✅". The OLED shows **MESSAGE FROM OWNER / BUSY / NOT HOME - COME BACK LATER. COURIERS: LEAVE PACKAGE AT DOOR.** with a double beep and a solid LED |
| 5 | Ring again, then click the big button on the dashboard instead | Same reply appears on the OLED |
| 6 | Ring again, then tap **Send: Will Answer in a Moment** (Telegram) or the matching dashboard button | The OLED shows **MESSAGE FROM OWNER / PLEASE WAIT, I WILL ANSWER IN A MOMENT.** |
| 7 | Wait 15 s after a reply | The message disappears and the OLED returns to the idle screen |

The OLED shows the em dash (—) as `-` because the built-in OLED font is ASCII-only. The message itself is
sent unchanged.

### Testing without one side

- **No simulator running:** on the dashboard, click **Simulate a ring (test)**. It publishes a real ring
  message, so the Telegram notification and the dashboard both work.
- **No backend running:** use any MQTT client, for example MQTT Explorer or `mosquitto_pub`:
  ```
  mosquitto_pub -h turin.iotserver.uz -p 2890 -u userTTPU -P mqttpass -t ttpu/gofurov/doorbell/reply -m "BUSY / NOT HOME — COME BACK LATER. COURIERS: LEAVE PACKAGE AT DOOR."
  mosquitto_pub -h turin.iotserver.uz -p 2890 -u userTTPU -P mqttpass -t ttpu/gofurov/doorbell/reply -m RESET
  ```

## Reply topic payloads the ESP32 understands

| Payload on `ttpu/gofurov/doorbell/reply` | Effect |
|---|---|
| any plain text | Shown on the OLED (word-wrapped; short text uses a large font) |
| `{"message": "text"}` | Same as plain text |
| `RESET`, `CLEAR`, or `{"action": "reset"}` | Back to the idle screen |

## Settings

The firmware settings are at the top of `src/main.cpp`:

| Constant | Default | Meaning |
|---|---|---|
| `MQTT_HOST` / `MQTT_PORT` | `turin.iotserver.uz` / `2890` | Broker address |
| `MQTT_USE_AUTH`, `MQTT_USER`, `MQTT_PASS` | `true`, `userTTPU`, `mqttpass` | Login. Set `MQTT_USE_AUTH` to `false` if the broker is anonymous |
| `DEBOUNCE_MS` | 50 | Debounce time, so one press counts as one ring |
| `RING_COOLDOWN_MS` | 3000 | Rings within this window are ignored (stops spam) |
| `RING_TIMEOUT_MS` | 60000 | Return to idle if nobody replies (0 = never) |
| `LONG_PRESS_MS` | 1500 | Hold the doorbell this long to clear the screen (no ring is sent) |
| `REPLY_AUTO_RESET_MS` | 15000 | How long the reply stays on screen (0 = until reset) |
| `TRIGGER_USE_TTP223` | 0 | Set to 1 for a physical TTP223 touch sensor |

The backend reads its settings from `backend/.env`. `RING_TIMEOUT_S` and `REPLY_AUTO_RESET_S` keep the
dashboard status in step with the firmware timers.

## Troubleshooting

| Symptom | Fix |
|---|---|
| `MQTT:--` on the OLED, or `rc=5` in serial | Wrong broker login. Check `MQTT_USER`/`MQTT_PASS` (`rc=4`/`5` means bad credentials or not authorized) |
| `rc=-2` repeating | The broker can't be reached. Check that `turin.iotserver.uz:2890` is up and that your network allows outbound port 2890 |
| Wokwi says firmware not found | Run `pio run` first. The paths in `wokwi.toml` must exist |
| Telegram: `Conflict: terminated by other getUpdates request` | Two copies of `app.py` are running, or another program uses the same bot. Keep only one |
| Telegram: `Not authorized` toast | `TELEGRAM_CHAT_ID` doesn't match the chat that tapped the button |
| Dashboard buttons greyed out | The backend isn't connected to MQTT. Check the console |
#   i o t _ f i n a l  
 