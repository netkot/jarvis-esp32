"""Тест-клиент — эмулятор терминала ESP32 (Этап B).

Шлёт реплику на сервер и проигрывает ответ. По умолчанию пишет с микрофона
(push-to-talk на Enter, как в прототипе). С аргументом-WAV — отправляет файл
(удобно для автотестов без микрофона).

  python client.py            # микрофон, диалог в цикле
  python client.py phrase.wav # отправить wav один раз
"""

import asyncio
import os
import sys
import time
import wave

import numpy as np
import yaml
import websockets

# Переиспользуем запись и воспроизведение из прототипа
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "prototype"))
from audio import Player, record_until_enter, resolve_input_device  # noqa: E402

import protocol as P  # noqa: E402

CONFIG = os.path.join(os.path.dirname(__file__), "..", "prototype", "config.yaml")
CHUNK = 3200  # ~100мс PCM16 @16к на кадр AUDIO


def _load_wav_16k(path: str) -> bytes:
    """Читает WAV, сводит в моно 16к int16, возвращает PCM-байты."""
    with wave.open(path, "rb") as w:
        sr, n, ch = w.getframerate(), w.getnframes(), w.getnchannels()
        raw = w.readframes(n)
    a = np.frombuffer(raw, dtype=np.int16).astype(np.float32)
    if ch > 1:
        a = a.reshape(-1, ch).mean(axis=1)
    if sr != 16000:  # линейный ресемпл — для STT достаточно
        idx = np.linspace(0, len(a) - 1, int(len(a) * 16000 / sr))
        a = np.interp(idx, np.arange(len(a)), a)
    return a.astype(np.int16).tobytes()


def _capture_mic(cfg) -> bytes:
    dev = resolve_input_device(cfg.get("input_device"))
    audio = record_until_enter(cfg["sample_rate_in"], dev)  # float32 [-1,1]
    return (np.clip(audio, -1, 1) * 32767).astype(np.int16).tobytes()


async def _send_pcm(ws, pcm: bytes):
    for i in range(0, len(pcm), CHUNK):
        await ws.send(P.frame(P.AUDIO, pcm[i:i + CHUNK]))
    await ws.send(P.frame(P.END))


async def _play_response(ws) -> float | None:
    """Принимает кадры до TTS_END, играет звук. Возвращает латентность 1-го звука."""
    player: Player | None = None
    t_sent = time.time()
    first_audio = None
    while True:
        msg = await ws.recv()
        mtype, payload = P.parse(msg)
        if mtype == P.STATE:
            st = P.parse_json(payload)
            if st.get("tts_rate") and player is None:
                player = Player(int(st["tts_rate"]))
        elif mtype == P.TEXT:
            t = P.parse_json(payload)
            who = "🗣️  Ты" if t["role"] == "user" else "🤖 Джарвис"
            print(f"{who}: {t['text']}")
        elif mtype == P.TTS_AUDIO:
            if first_audio is None:
                first_audio = time.time()
            if player:
                player.feed(payload)
        elif mtype == P.TTS_END:
            break
    if player:
        while not player.queue_empty():
            await asyncio.sleep(0.05)
        await asyncio.sleep(0.3)  # дать доиграть последний буфер
        player.close()
    return (first_audio - t_sent) if first_audio else None


async def main():
    sys.stdout.reconfigure(encoding="utf-8")
    with open(CONFIG, "r", encoding="utf-8") as f:
        cfg = yaml.safe_load(f)
    url = cfg["server"]["url"]
    wav = sys.argv[1] if len(sys.argv) > 1 else None

    async with websockets.connect(url, max_size=None) as ws:
        await ws.send(P.jframe(P.HELLO, {"terminal_id": "test-client", "fw": "0.1"}))
        print(f"Подключён к {url}")
        while True:
            pcm = _load_wav_16k(wav) if wav else _capture_mic(cfg)
            await _send_pcm(ws, pcm)
            lat = await _play_response(ws)
            if lat is not None:
                print(f"  ⏱  1-й звук (от отправки): {lat*1000:.0f} мс\n")
            if wav:
                break  # один прогон для файла


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print("\nПока!")
