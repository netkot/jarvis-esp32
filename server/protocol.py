"""Бинарный протокол терминал↔сервер.

Каждый WS-кадр: 1 байт типа + payload.
Аудио (AUDIO / TTS_AUDIO) — сырой PCM 16-bit LE mono.
STATE / TEXT / HELLO — JSON в UTF-8.
"""

import json

# Терминал → сервер
HELLO = 0x01   # {"terminal_id": "...", "fw": "...", "volume": 0..100, "voice": 5..100} — volume:
#                сохранённая громкость музыки (с terminal-0.15, если её уже меняли), voice — голоса (с terminal-0.32)
AUDIO = 0x02   # PCM 16к, чанки реплики пользователя
END = 0x03     # конец реплики (кнопка отпущена)
STOP = 0x04    # остановить музыку (кнопка во время музыки до terminal-0.6; теперь кнопка = реплика)
BATTERY = 0x05  # {"present": true, "volts": 3.92, "percent": 68} или {"present": false} — заряд банок
#                (с terminal-0.33): при подключении, при изменении на 1% и раз в минуту; battery.py
TIMERS = 0x06   # {"left": [секунд, ...], "ringing": bool} — таймеры терминала (с terminal-0.38):
#                при подключении и после каждого изменения; timer.py

# Сервер → терминал
STATE = 0x10      # {"state": "listening|thinking|speaking|music|idle", "tts_rate": 22050}
#                   у "music" ещё "volume": 0..100 — терминал запомнит её в NVS
TTS_AUDIO = 0x11  # PCM-чанк ответа или музыки (на частоте tts_rate)
TTS_END = 0x12    # ответ доозвучен / музыка кончилась или остановлена
TEXT = 0x13       # {"role": "user|assistant", "text": "..."} — для отладки/экрана
OTA = 0x14        # {"version", "port", "path", "size", "iv", "hmac"} — обновись (ota.py)
LED = 0x15        # {"effect": "next"} — следующий эффект ленты под музыку (с terminal-0.13);
#                 {"brightness": 0..100} — яркость ленты (с terminal-0.14), server/led.py
VOICE = 0x16      # {"volume": 5..100} — громкость голоса, % (с terminal-0.32; музыку не трогает)
TIMER = 0x17      # {"add": секунд} — поставить таймер, {"cancel": true} — снять все (с terminal-0.38)


def frame(msg_type: int, payload: bytes = b"") -> bytes:
    return bytes([msg_type]) + payload


def jframe(msg_type: int, obj: dict) -> bytes:
    return bytes([msg_type]) + json.dumps(obj, ensure_ascii=False).encode("utf-8")


def parse(data: bytes) -> tuple[int, bytes]:
    return data[0], data[1:]


def parse_json(payload: bytes) -> dict:
    return json.loads(payload.decode("utf-8"))
