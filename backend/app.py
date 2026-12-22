"""
Smart Doorbell - Flask + MQTT + Telegram bridge
================================================

  ESP32 --(ttpu/gofurov/doorbell/ring  {"event":"ring"})--> this bridge
        -> Telegram message with inline button  +  web dashboard shows "Ringing"

  Owner taps the Telegram button or the dashboard button
        -> this bridge --(ttpu/gofurov/doorbell/reply  "<text>")--> ESP32 OLED

Telegram updates are fetched by long-polling (getUpdates) in a background
thread, so everything works on localhost without ngrok or a public webhook.

Run:  python app.py      (debug and the reloader are off on purpose, so the
                          MQTT loop and the Telegram poller start exactly once)
"""

from __future__ import annotations

import json
import logging
import os
import threading
import time
import uuid
from collections import deque
from datetime import datetime

import paho.mqtt.client as mqtt
import requests
from dotenv import load_dotenv
from flask import Flask, jsonify, render_template, request

# --------------------------------------------------------------------------- #
# Configuration
# --------------------------------------------------------------------------- #
BASE_DIR = os.path.dirname(os.path.abspath(__file__))
load_dotenv(os.path.join(BASE_DIR, ".env"))

MQTT_HOST = os.getenv("MQTT_HOST", "turin.iotserver.uz")
MQTT_PORT = int(os.getenv("MQTT_PORT", "2890"))
MQTT_USERNAME = os.getenv("MQTT_USERNAME", "userTTPU")
MQTT_PASSWORD = os.getenv("MQTT_PASSWORD", "mqttpass")

TOPIC_RING = os.getenv("TOPIC_RING", "ttpu/gofurov/doorbell/ring")
TOPIC_REPLY = os.getenv("TOPIC_REPLY", "ttpu/gofurov/doorbell/reply")

TELEGRAM_BOT_TOKEN = os.getenv("TELEGRAM_BOT_TOKEN", "").strip()
TELEGRAM_CHAT_ID = os.getenv("TELEGRAM_CHAT_ID", "").strip()
if "PASTE" in TELEGRAM_CHAT_ID:  # placeholder from .env.example
    TELEGRAM_CHAT_ID = ""
TELEGRAM_ENABLED = bool(TELEGRAM_BOT_TOKEN) and "PASTE" not in TELEGRAM_BOT_TOKEN

FLASK_HOST = os.getenv("FLASK_HOST", "0.0.0.0")
FLASK_PORT = int(os.getenv("FLASK_PORT", "5000"))

# Keep equal to RING_TIMEOUT_MS / REPLY_AUTO_RESET_MS in src/main.cpp (0 = never)
RING_TIMEOUT_S = int(os.getenv("RING_TIMEOUT_S", "60"))
REPLY_AUTO_RESET_S = int(os.getenv("REPLY_AUTO_RESET_S", "15"))

WAIT_MESSAGE = "PLEASE WAIT, I WILL ANSWER IN A MOMENT."
BUSY_MESSAGE = "BUSY / NOT HOME — COME BACK LATER. COURIERS: LEAVE PACKAGE AT DOOR."
RESET_PAYLOAD = json.dumps({"action": "reset"})

CB_BUSY = "reply_busy"
CB_WAIT = "reply_wait"

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s %(levelname)-7s [%(threadName)s] %(message)s",
    datefmt="%H:%M:%S",
)
log = logging.getLogger("doorbell")


# --------------------------------------------------------------------------- #
# Shared state (read by the dashboard, written by MQTT/Telegram threads)
# --------------------------------------------------------------------------- #
class DoorbellState:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.status = "Idle"  # Idle | Ringing | Replied
        self.last_ring: float | None = None
        self.last_reply: str | None = None
        self.last_reply_at: float | None = None
        self.ring_count = 0
        self.mqtt_connected = False
        self.telegram_ok: bool | None = None if TELEGRAM_ENABLED else False
        self.events: deque[dict] = deque(maxlen=25)

    def add_event(self, kind: str, text: str) -> None:
        self.events.appendleft({"ts": time.time(), "kind": kind, "text": text})

    def on_ring(self) -> None:
        with self._lock:
            self.status = "Ringing"
            self.last_ring = time.time()
            self.ring_count += 1
            self.add_event("ring", "Doorbell rang")

    def on_reply(self, text: str, source: str) -> None:
        with self._lock:
            self.status = "Replied"
            self.last_reply = text
            self.last_reply_at = time.time()
            self.add_event("reply", f"Reply sent via {source}: {text}")

    def on_reset(self, source: str) -> None:
        with self._lock:
            self.status = "Idle"
            self.add_event("reset", f"Door screen reset via {source}")

    def set_mqtt(self, connected: bool) -> None:
        with self._lock:
            if connected != self.mqtt_connected:
                self.add_event("system", "MQTT connected" if connected else "MQTT disconnected")
            self.mqtt_connected = connected

    def set_telegram(self, ok: bool) -> None:
        with self._lock:
            self.telegram_ok = ok

    def _expire(self) -> None:
        """Mirror the firmware's auto-reset timers so the dashboard matches the OLED."""
        now = time.time()
        if self.status == "Ringing" and RING_TIMEOUT_S and self.last_ring and now - self.last_ring > RING_TIMEOUT_S:
            self.status = "Idle"
        elif self.status == "Replied" and REPLY_AUTO_RESET_S and self.last_reply_at and now - self.last_reply_at > REPLY_AUTO_RESET_S:
            self.status = "Idle"

    def snapshot(self) -> dict:
        with self._lock:
            self._expire()
            return {
                "status": self.status,
                "last_ring": self.last_ring,
                "last_reply": self.last_reply,
                "last_reply_at": self.last_reply_at,
                "ring_count": self.ring_count,
                "mqtt_connected": self.mqtt_connected,
                "telegram_enabled": TELEGRAM_ENABLED,
                "telegram_ok": self.telegram_ok,
                "events": list(self.events),
                "busy_message": BUSY_MESSAGE,
                "topics": {"ring": TOPIC_RING, "reply": TOPIC_REPLY},
                "server_time": time.time(),
            }


state = DoorbellState()


# --------------------------------------------------------------------------- #
# MQTT bridge
# --------------------------------------------------------------------------- #
def _make_mqtt_client() -> mqtt.Client:
    client_id = f"doorbell-bridge-{uuid.uuid4().hex[:8]}"
    try:  # paho-mqtt >= 2.0
        return mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=client_id)
    except AttributeError:  # paho-mqtt 1.x
        return mqtt.Client(client_id=client_id)


mqtt_client = _make_mqtt_client()


def _rc_failed(rc) -> bool:
    return rc.is_failure if hasattr(rc, "is_failure") else rc != 0


def on_connect(client, userdata, flags, rc, properties=None):
    if _rc_failed(rc):
        log.error("MQTT connect refused: %s", rc)
        state.set_mqtt(False)
        return
    log.info("MQTT connected to %s:%s", MQTT_HOST, MQTT_PORT)
    client.subscribe(TOPIC_RING, qos=1)
    log.info("Subscribed to %s", TOPIC_RING)
    state.set_mqtt(True)


def on_disconnect(client, userdata, *args):
    log.warning("MQTT disconnected (%s) - paho will reconnect automatically", args)
    state.set_mqtt(False)


def on_message(client, userdata, msg):
    raw = msg.payload.decode("utf-8", errors="replace").strip()
    log.info("MQTT <- %s : %s", msg.topic, raw)
    if msg.topic != TOPIC_RING:
        return
    try:
        data = json.loads(raw)
    except json.JSONDecodeError:
        log.warning("Ignoring non-JSON ring payload")
        return
    if isinstance(data, dict) and data.get("event") == "ring":
        state.on_ring()
        # Never block the MQTT network thread on HTTP calls
        threading.Thread(target=telegram_notify_ring, name="tg-notify", daemon=True).start()


def mqtt_publish(payload: str) -> bool:
    if not mqtt_client.is_connected():
        log.error("Cannot publish - MQTT not connected")
        return False
    info = mqtt_client.publish(TOPIC_REPLY, payload.encode("utf-8"), qos=1, retain=False)
    ok = info.rc == mqtt.MQTT_ERR_SUCCESS
    log.info("MQTT -> %s : %s (%s)", TOPIC_REPLY, payload, "ok" if ok else f"rc={info.rc}")
    return ok


def send_reply(text: str, source: str) -> bool:
    if mqtt_publish(text):
        state.on_reply(text, source)
        return True
    return False


def send_reset(source: str) -> bool:
    if mqtt_publish(RESET_PAYLOAD):
        state.on_reset(source)
        return True
    return False


def start_mqtt() -> None:
    if MQTT_USERNAME:
        mqtt_client.username_pw_set(MQTT_USERNAME, MQTT_PASSWORD or None)
    mqtt_client.on_connect = on_connect
    mqtt_client.on_disconnect = on_disconnect
    mqtt_client.on_message = on_message
    mqtt_client.reconnect_delay_set(min_delay=1, max_delay=30)
    log.info("Connecting to MQTT %s:%s ...", MQTT_HOST, MQTT_PORT)
    mqtt_client.connect_async(MQTT_HOST, MQTT_PORT, keepalive=30)
    mqtt_client.loop_start()  # runs once: debug/reloader are disabled


# --------------------------------------------------------------------------- #
# Telegram (plain HTTPS Bot API, long-polling - no webhook / ngrok needed)
# --------------------------------------------------------------------------- #
TG_API = f"https://api.telegram.org/bot{TELEGRAM_BOT_TOKEN}"


def tg_call(method: str, payload: dict | None = None, timeout: float = 15) -> dict | None:
    try:
        r = requests.post(f"{TG_API}/{method}", json=payload or {}, timeout=timeout)
        data = r.json()
        if not data.get("ok"):
            log.error("Telegram %s failed: %s", method, data.get("description"))
            return None
        return data
    except (requests.RequestException, ValueError) as exc:
        log.error("Telegram %s error: %s", method, exc)
        return None


def ring_keyboard() -> dict:
    return {
        "inline_keyboard": [
            [{"text": "Send: Busy / Leave Package", "callback_data": CB_BUSY}],
            [{"text": "Send: Will Answer in a Moment", "callback_data": CB_WAIT}],
        ]
    }


def telegram_notify_ring() -> None:
    if not TELEGRAM_ENABLED or not TELEGRAM_CHAT_ID:
        log.info("Telegram not configured - skipping notification")
        return
    when = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    result = tg_call(
        "sendMessage",
        {
            "chat_id": TELEGRAM_CHAT_ID,
            "text": f"🔔 Someone is at the door!\nThe doorbell rang at {when}.\n\nTap a button to reply on the door screen:",
            "reply_markup": ring_keyboard(),
        },
    )
    state.set_telegram(result is not None)
    if result:
        log.info("Telegram ring notification sent")


def _handle_callback(cq: dict) -> None:
    data = cq.get("data")
    message = cq.get("message") or {}
    chat_id = str((message.get("chat") or {}).get("id", ""))

    if TELEGRAM_CHAT_ID and chat_id != TELEGRAM_CHAT_ID:
        tg_call("answerCallbackQuery", {"callback_query_id": cq["id"], "text": "Not authorized."})
        log.warning("Ignored callback from unauthorized chat %s", chat_id)
        return

    if data == CB_BUSY:
        ok = send_reply(BUSY_MESSAGE, "Telegram")
        toast = "Sent to the door screen ✅" if ok else "MQTT offline - not sent ❌"
        status_line = f"✅ Replied: {BUSY_MESSAGE}" if ok else "❌ Could not reach the doorbell (MQTT offline)."
    elif data == CB_WAIT:
        ok = send_reply(WAIT_MESSAGE, "Telegram")
        toast = "Sent to the door screen ✅" if ok else "MQTT offline - not sent ❌"
        status_line = f"✅ Replied: {WAIT_MESSAGE}" if ok else "❌ Could not reach the doorbell (MQTT offline)."
    else:
        tg_call("answerCallbackQuery", {"callback_query_id": cq["id"]})
        return

    tg_call("answerCallbackQuery", {"callback_query_id": cq["id"], "text": toast})
    if message.get("message_id"):
        tg_call(
            "editMessageText",
            {
                "chat_id": chat_id,
                "message_id": message["message_id"],
                # first paragraph = "someone is at the door ... rang at <time>"
                "text": f"{(message.get('text') or '🔔 Doorbell').split(chr(10) * 2)[0]}\n\n{status_line}",
                # keep the buttons so the owner can still send the other reply
                "reply_markup": ring_keyboard(),
            },
        )


def _handle_message(msg: dict) -> None:
    chat_id = str((msg.get("chat") or {}).get("id", ""))
    text = (msg.get("text") or "").strip().lower()
    if text.startswith("/start") or text.startswith("/id"):
        tg_call(
            "sendMessage",
            {
                "chat_id": chat_id,
                "text": f"👋 Smart Doorbell bot.\nYour chat ID is: {chat_id}\n"
                "Put it in backend/.env as TELEGRAM_CHAT_ID and restart the server.",
            },
        )
    elif text.startswith("/busy") and chat_id == TELEGRAM_CHAT_ID:
        ok = send_reply(BUSY_MESSAGE, "Telegram")
        tg_call("sendMessage", {"chat_id": chat_id, "text": "✅ Sent." if ok else "❌ MQTT offline."})
    elif text.startswith("/wait") and chat_id == TELEGRAM_CHAT_ID:
        ok = send_reply(WAIT_MESSAGE, "Telegram")
        tg_call("sendMessage", {"chat_id": chat_id, "text": "✅ Sent." if ok else "❌ MQTT offline."})
    elif text.startswith("/reset") and chat_id == TELEGRAM_CHAT_ID:
        ok = send_reset("Telegram")
        tg_call("sendMessage", {"chat_id": chat_id, "text": "🧹 Reset." if ok else "❌ MQTT offline."})


def telegram_poll_loop() -> None:
    # getUpdates does not work while a webhook is set - remove any old one.
    tg_call("deleteWebhook", {"drop_pending_updates": False})
    me = tg_call("getMe")
    if me:
        log.info("Telegram bot @%s ready (long-polling)", me["result"].get("username"))
        state.set_telegram(True)
    else:
        state.set_telegram(False)

    offset = None
    while True:
        params = {"timeout": 25, "allowed_updates": ["callback_query", "message"]}
        if offset is not None:
            params["offset"] = offset
        data = tg_call("getUpdates", params, timeout=35)
        if data is None:
            time.sleep(5)
            continue
        for update in data.get("result", []):
            offset = update["update_id"] + 1
            try:
                if "callback_query" in update:
                    _handle_callback(update["callback_query"])
                elif "message" in update:
                    _handle_message(update["message"])
            except Exception:  # keep the poller alive no matter what
                log.exception("Error handling Telegram update")


def start_telegram() -> None:
    if not TELEGRAM_ENABLED:
        log.warning("TELEGRAM_BOT_TOKEN not set - Telegram features disabled (dashboard still works)")
        return
    if not TELEGRAM_CHAT_ID:
        log.warning("TELEGRAM_CHAT_ID not set - send /start to your bot to learn it")
    threading.Thread(target=telegram_poll_loop, name="tg-poll", daemon=True).start()


# --------------------------------------------------------------------------- #
# Flask web app
# --------------------------------------------------------------------------- #
app = Flask(__name__)


@app.get("/")
def index():
    return render_template("index.html", busy_message=BUSY_MESSAGE, wait_message=WAIT_MESSAGE)


@app.get("/api/status")
def api_status():
    return jsonify(state.snapshot())


@app.post("/api/reply")
def api_reply():
    body = request.get_json(silent=True) or {}
    text = (body.get("message") or BUSY_MESSAGE).strip()[:300]
    ok = send_reply(text, "dashboard")
    return jsonify(ok=ok, error=None if ok else "MQTT not connected"), (200 if ok else 503)


@app.post("/api/reset")
def api_reset():
    ok = send_reset("dashboard")
    return jsonify(ok=ok, error=None if ok else "MQTT not connected"), (200 if ok else 503)


@app.post("/api/test-ring")
def api_test_ring():
    """Publish a fake ring (handy for testing without the simulator running)."""
    if not mqtt_client.is_connected():
        return jsonify(ok=False, error="MQTT not connected"), 503
    mqtt_client.publish(TOPIC_RING, json.dumps({"event": "ring"}), qos=1)
    return jsonify(ok=True)


if __name__ == "__main__":
    start_mqtt()
    start_telegram()
    log.info("Dashboard on http://localhost:%s", FLASK_PORT)
    app.run(host=FLASK_HOST, port=FLASK_PORT, debug=False, use_reloader=False, threaded=True)
