"""Сравнение TTS для Jarvis: Piper (разные русские голоса) против Qwen3-TTS 0.6B.

Для каждой фразы (типичные ответы Jarvis) меряет:
  до звука — сколько ждать первого звука в Jarvis:
             piper — от запуска процесса до первого байта (как в server/tts_server.py);
             qwen  — генерация всего предложения (qwen-tts отдаёт звук целиком, без стрима);
  RTF      — время синтеза / длительность звука;
  WER      — разборчивость: синтезированный звук распознаётся GigaAM и сравнивается
             с текстом (коверканье слов, ударения, акцент — всё вылезает здесь).
WAV-файлы — в out/<движок>/NN.wav: качество звучания нужно оценить на слух.

  python compare.py
  python compare.py --engines piper:dmitri qwen:Ryan
"""

import argparse
import re
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

import numpy as np
import soundfile as sf
from scipy.signal import resample_poly

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "prototype"))
sys.path.insert(0, str(ROOT / "bench" / "stt"))
OUT = Path(__file__).parent / "out"
PIPER = ROOT / "models" / "piper"

PHRASES = [
    "Свет на кухне включён.",
    "Таймер установлен на пятнадцать минут.",
    "Завтра в Париже ожидается облачная погода, температура около десяти градусов.",
    "Двести тридцать семь умножить на четыре будет девятьсот сорок восемь.",
    "Хорошо, напомню вам в семь вечера позвонить маме.",
    "В космосе нет звука, потому что в вакууме ему не через что распространяться.",
]

DEFAULT = ["piper:dmitri", "piper:irina", "piper:denis", "piper:ruslan",
           "qwen:Ryan", "qwen:Aiden", "qwen:Serena", "qwenclone:dmitri"]


class PiperEngine:
    def __init__(self, voice: str):
        self.model = str(PIPER / f"ru_RU-{voice}-medium.onnx")
        import json
        self.sr = json.load(open(self.model + ".json", encoding="utf-8"))["audio"]["sample_rate"]

    def __call__(self, text: str) -> tuple[np.ndarray, float]:
        """Как PiperTurn в сервере: новый процесс на реплику. Возвращает (звук, до звука)."""
        t0 = time.perf_counter()
        p = subprocess.Popen([str(PIPER / "piper.exe"), "-m", self.model, "--output-raw"],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL)
        chunks, first = [], []

        def pump():
            while data := p.stdout.read(4096):
                first or first.append(time.perf_counter() - t0)
                chunks.append(data)

        th = threading.Thread(target=pump)
        th.start()
        p.stdin.write((text + "\n").encode("utf-8"))
        p.stdin.close()
        th.join()
        p.wait()
        pcm = np.frombuffer(b"".join(chunks), dtype=np.int16).astype(np.float32) / 32768
        return pcm, first[0]


class QwenEngine:
    """Qwen3-TTS-12Hz-0.6B: CustomVoice (готовые голоса) или Base (клон по образцу)."""

    _models: dict = {}

    def __init__(self, kind: str, arg: str):
        import torch
        from qwen_tts import Qwen3TTSModel

        repo = {"qwen": "Qwen/Qwen3-TTS-12Hz-0.6B-CustomVoice",
                "qwenclone": "Qwen/Qwen3-TTS-12Hz-0.6B-Base"}[kind]
        if repo not in self._models:
            torch.cuda.reset_peak_memory_stats()
            self._models[repo] = Qwen3TTSModel.from_pretrained(
                repo, device_map="cuda:0", dtype=torch.bfloat16, attn_implementation="sdpa")
        self.m = self._models[repo]
        self.kind, self.arg = kind, arg
        self.torch = torch
        if kind == "qwenclone":
            # образец голоса — фраза того же Piper-голоса: русское произношение «из коробки»
            ref = "Добрый вечер. Я голосовой помощник, готов помочь с домом и делами."
            audio, _ = PiperEngine(arg)(ref)
            self.prompt = self.m.create_voice_clone_prompt(
                ref_audio=(audio, PiperEngine(arg).sr), ref_text=ref)

    def __call__(self, text: str) -> tuple[np.ndarray, float]:
        t0 = time.perf_counter()
        if self.kind == "qwen":
            wavs, self.sr = self.m.generate_custom_voice(text=text, language="Russian", speaker=self.arg)
        else:
            wavs, self.sr = self.m.generate_voice_clone(text=text, language="Russian",
                                                        voice_clone_prompt=self.prompt)
        self.torch.cuda.synchronize()
        return np.asarray(wavs[0], dtype=np.float32), time.perf_counter() - t0


class SileroEngine:
    """Silero v5_cis_base (models/silero/), в процессе: silero — CPU, silerogpu — CUDA."""

    _model = None

    def __init__(self, kind: str, speaker: str):
        import torch
        if SileroEngine._model is None:
            SileroEngine._model = torch.package.PackageImporter(
                str(ROOT / "models" / "silero" / "v5_cis_base.pt")).load_pickle("tts_models", "model")
        self.device = torch.device("cuda" if kind == "silerogpu" else "cpu")
        self.m = SileroEngine._model
        self.m.to(self.device)
        self.speaker = f"ru_{speaker}"
        self.sr = 24000
        self.torch = torch

    def __call__(self, text: str) -> tuple[np.ndarray, float]:
        t0 = time.perf_counter()
        audio = self.m.apply_tts(text=text, speaker=self.speaker, sample_rate=self.sr)
        if self.device.type == "cuda":
            self.torch.cuda.synchronize()
        return audio.cpu().numpy().astype(np.float32), time.perf_counter() - t0


def make(spec: str):
    kind, arg = spec.split(":", 1)
    if kind == "piper":
        return PiperEngine(arg)
    if kind.startswith("silero"):
        return SileroEngine(kind, arg)
    return QwenEngine(kind, arg)


def normalize(t: str) -> str:
    from compare import normalize as stt_norm  # bench/stt/compare.py: регистр, ё, цифры→слова
    return stt_norm(t)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--engines", nargs="+", default=DEFAULT)
    args = ap.parse_args()

    import jiwer
    import torch
    from stt import Stt
    asr = Stt({"provider": "gigaam", "gigaam": {"model": "e2e_rnnt", "device": "cuda"}})

    rows = []
    for spec in args.engines:
        print(f"\n=== {spec}")
        try:
            eng = make(spec)
            eng(PHRASES[0])  # прогрев
        except Exception as e:
            print(f"  ошибка: {e}")
            continue
        firsts, rtfs, refs, hyps = [], [], [], []
        for i, text in enumerate(PHRASES):
            audio, first = eng(text)
            sr = eng.sr
            dur = len(audio) / sr
            path = OUT / spec.replace(":", "_") / f"{i:02d}.wav"
            path.parent.mkdir(parents=True, exist_ok=True)
            sf.write(path, audio, sr)
            heard, _ = asr.transcribe(resample_poly(audio, 16000, sr).astype(np.float32))
            firsts.append(first)
            rtfs.append(first / dur)
            refs.append(normalize(text))
            hyps.append(normalize(heard))
            print(f"  {first * 1000:5.0f} мс до звука, {dur:4.1f}с звука | услышано: {heard}")
        wer = jiwer.wer(refs, hyps)
        vram = torch.cuda.max_memory_allocated() / 2**20 if spec.startswith("qwen") else 0
        # у piper «до звука» включает запуск процесса — RTF из него не посчитать
        rows.append((spec, statistics.median(firsts), max(firsts), wer,
                     None if spec.startswith("piper") else statistics.median(rtfs), vram))

    print("\n" + "=" * 74)
    print(f"{'движок':20s}{'до звука мед':>14s}{'макс':>8s}{'WER':>8s}{'RTF':>7s}{'VRAM пик':>11s}")
    for spec, med, mx, wer, rtf, vram in rows:
        print(f"{spec:20s}{med * 1000:11.0f} мс{mx * 1000:6.0f}мс{wer * 100:7.1f}%"
              f"{(f'{rtf:.2f}' if rtf is not None else '—'):>7s}"
              f"{(f'{vram:.0f} МБ' if vram else '—'):>11s}")
    print(f"\nWAV для прослушивания: {OUT}")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    main()
