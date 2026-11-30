"""Записать свои тестовые фразы с микрофона Jarvis (input_device из config.yaml).

Самый честный тест: ваш голос, ваш микрофон, ваша комната, типичные команды.
Показывает фразу -> обратный отсчёт -> пишет SECONDS секунд. Без Enter, поэтому
можно запускать прямо из Claude Code: ! python bench/stt/record.py

Результат: data/mine/NNNN.wav + data/mine/refs.tsv
"""

import argparse
import sys
import time
import wave
from pathlib import Path

import numpy as np
import sounddevice as sd
import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "prototype"))
from audio import resolve_input_device  # noqa: E402

PHRASES = [
    "Джарвис, включи свет на кухне",
    "Какая завтра погода в Париже?",
    "Поставь таймер на пятнадцать минут",
    "Выключи телевизор в гостиной",
    "Сколько будет двести тридцать семь умножить на четыре?",
    "Напомни мне в семь вечера позвонить маме",
    "Сделай потише, пожалуйста",
    "Расскажи что-нибудь интересное про космос",
    "Какой сегодня день недели?",
    "Открой шторы в спальне наполовину",
    "Включи музыку для работы",
    "Сколько градусов сейчас на улице?",
    "Добавь молоко и хлеб в список покупок",
    "Переведи на английский слово холодильник",
    "Спасибо, на сегодня всё",
]

OUT = Path(__file__).parent / "data" / "mine"


def save_wav(path: Path, audio: np.ndarray, sr: int) -> None:
    pcm = (np.clip(audio, -1, 1) * 32767).astype(np.int16)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(sr)
        w.writeframes(pcm.tobytes())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=float, default=5.0)
    args = ap.parse_args()

    cfg = yaml.safe_load((ROOT / "prototype" / "config.yaml").read_text(encoding="utf-8"))
    sr = cfg["sample_rate_in"]
    dev = resolve_input_device(cfg.get("input_device"))
    print(f"[mic] {sd.query_devices(dev)['name'] if dev is not None else 'по умолчанию'}")
    OUT.mkdir(parents=True, exist_ok=True)

    refs = []
    for i, text in enumerate(PHRASES):
        print(f"\n[{i + 1}/{len(PHRASES)}] Скажите:  «{text}»")
        for c in (3, 2, 1):
            print(f"  {c}...", end="", flush=True)
            time.sleep(0.7)
        print(f"  🔴 говорите ({args.seconds:.0f}с)")
        audio = sd.rec(int(args.seconds * sr), samplerate=sr, channels=1,
                       dtype="float32", device=dev)
        sd.wait()
        name = f"{i:04d}.wav"
        save_wav(OUT / name, audio.reshape(-1), sr)
        refs.append(f"{name}\t{text}")
        time.sleep(0.5)

    (OUT / "refs.tsv").write_text("\n".join(refs) + "\n", encoding="utf-8")
    print(f"\nГотово: {OUT}")


if __name__ == "__main__":
    main()
