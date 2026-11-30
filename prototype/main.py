"""Jarvis — PC-прототип (Этап 0).

Цепочка: микрофон → GigaAM (STT) → Ollama (LLM, стрим) → Silero/Piper (TTS, стрим).
Замеряет латентность по этапам. Push-to-talk: Enter — старт, Enter — стоп.

Запуск:  python main.py
Выход:   Ctrl+C — выгрузить модель, закрыть TTS, убить локальный Ollama и выйти.
"""

import os
import sys
import threading
import time

# Консоль Windows часто в cp1252/cp1251 — переключаем вывод в UTF-8,
# иначе кириллица и эмодзи в print падают с UnicodeEncodeError.
try:
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
except Exception:
    pass

import yaml

from audio import record_until_enter, resolve_input_device
from llm import Llm, SentenceSplitter, kill_ollama, make_keeper
from stt import Stt
from tts import Tts


def load_config(path: str = "config.yaml") -> dict:
    with open(path, "r", encoding="utf-8") as f:
        return yaml.safe_load(f)


def main():
    cfg = load_config()
    keeper = tts = None
    try:
        in_device = resolve_input_device(cfg.get("input_device"))
        stt = Stt(cfg["stt"])
        llm = Llm(cfg["llm"])
        keeper = make_keeper(cfg["llm"])  # модель в VRAM, пока прототип работает
        if keeper:
            keeper.start()
        tts = Tts(cfg["tts"])

        print("\n=== Jarvis прототип готов. Ctrl+C для выхода. ===")
        while True:
            audio = record_until_enter(cfg["sample_rate_in"], in_device)
            t_end_speech = time.time()  # пользователь договорил — точка отсчёта

            user_text, stt_dur = stt.transcribe(audio)
            t_stt_done = time.time()
            if not user_text:
                print("… ничего не распознано, повтори.")
                continue
            print(f"\n🗣️  Ты: {user_text}")

            tts.begin_turn()
            splitter = SentenceSplitter()
            t_first_token = None
            reply_parts: list[str] = []

            for delta in llm.stream_reply(user_text):
                if t_first_token is None:
                    t_first_token = time.time()
                reply_parts.append(delta)
                for sentence in splitter.push(delta):
                    tts.speak(sentence)
            tail = splitter.flush()
            if tail:
                tts.speak(tail)

            t_first_audio = tts.wait_turn_done()
            reply = "".join(reply_parts).strip()
            print(f"🤖 Джарвис: {reply}")

            # --- Тайминги (всё от момента «договорил») ---
            def ms(t):
                return f"{(t - t_end_speech) * 1000:.0f} мс" if t else "—"

            print("\n  ⏱  латентность (от конца речи):")
            print(f"     STT done       : {ms(t_stt_done)}  (синтез {stt_dur*1000:.0f} мс)")
            print(f"     LLM 1-й токен  : {ms(t_first_token)}")
            print(f"     1-й звук       : {ms(t_first_audio)}   ← ощущаемая задержка")
    except KeyboardInterrupt:
        print("\nПока!")
    finally:
        shutdown(cfg, keeper, tts)


def shutdown(cfg: dict, keeper, tts):
    """Ctrl+C: выгрузить всё из памяти и погасить процессы, ничего не дожидаясь."""
    if tts:
        tts.close()  # остановить плеер и процесс piper
    if keeper:
        # keep_alive=0; если Ollama занят генерацией — не ждём, всё равно убьём ниже
        t = threading.Thread(target=keeper.stop, daemon=True)
        t.start()
        t.join(timeout=3)
    kill_ollama(cfg["llm"])


if __name__ == "__main__":
    main()
    sys.stdout.flush()
    # Жёсткий выход: потоки TTS/плеера не держат процесс,
    # CUDA-контекст STT и остальная память освобождаются ОС сразу.
    os._exit(0)
