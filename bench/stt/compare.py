"""Сравнение STT: faster-whisper (как в Jarvis) против GigaAM v3 (Сбер, с HuggingFace).

Для каждого набора в data/ (golos, sova, mine — какие есть) считает:
  WER  — доля ошибок в словах (после нормализации: регистр, ё→е, пунктуация,
         цифры → слова), меньше = лучше;
  мс   — среднее время распознавания одной фразы (тёплый прогон, GPU);
  RTF  — время распознавания / длительность звука.

  python compare.py                                  # все модели, все наборы
  python compare.py --models whisper:small gigaam:e2e_rnnt
  python compare.py --show 10                        # + 10 примеров расхождений

Веса GigaAM качаются с HuggingFace (ai-sage/GigaAM-v3), а не с CDN Сбера — тот
с этой машины не отвечает. Дальше работает офлайн из кэша HF.
"""

import argparse
import re
import sys
import time
import wave
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "prototype"))
DATA_DIR = Path(__file__).parent / "data"

DEFAULT_MODELS = [
    "whisper:small",           # текущий Jarvis
    "whisper:large-v3-turbo",  # честный апгрейд внутри Whisper
    "gigaam:e2e_rnnt",         # с пунктуацией и цифрами (как отдаёт в LLM)
    "gigaam:rnnt",             # без пунктуации, числа словами
]


# --- данные ---

def read_wav(path: Path) -> np.ndarray:
    with wave.open(str(path), "rb") as w:
        assert w.getframerate() == 16000, f"{path}: нужен 16 кГц"
        assert w.getsampwidth() == 2, f"{path}: нужен 16-bit PCM"
        pcm = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16)
        if w.getnchannels() > 1:
            pcm = pcm.reshape(-1, w.getnchannels()).mean(axis=1)
    return (pcm.astype(np.float32) / 32768.0)


def load_set(d: Path) -> list[tuple[str, np.ndarray, str]]:
    items = []
    for line in (d / "refs.tsv").read_text(encoding="utf-8").splitlines():
        if line.strip():
            name, ref = line.split("\t", 1)
            items.append((name, read_wav(d / name), ref))
    return items


# --- нормализация для WER ---

def _num_to_words(m: re.Match) -> str:
    from num2words import num2words
    return " " + num2words(int(m.group().replace(" ", "")), lang="ru") + " "


def normalize(text: str) -> str:
    t = text.lower().replace("ё", "е")
    t = re.sub(r"(?<=\d)[  ](?=\d{3}\b)", "", t)  # "60 000" -> "60000"
    t = t.replace("%", " процентов ")
    t = re.sub(r"\d+", _num_to_words, t)
    t = re.sub(r"[^\w\s]|_", " ", t)
    return " ".join(t.split())


# --- модели ---

class WhisperStt:
    def __init__(self, size: str):
        from stt import Stt  # тот же класс, что в Jarvis (с CUDA-DLL в PATH)
        self.stt = Stt({"provider": "whisper", "whisper": {
            "model": size, "device": "cuda", "compute_type": "float16",
            "language": "ru", "beam_size": 1}})

    def __call__(self, audio: np.ndarray) -> str:
        return self.stt.transcribe(audio)[0]


class GigaAmStt:
    def __init__(self, revision: str):
        import torch
        from transformers import AutoModel, dynamic_module_utils as dmu
        self.torch = torch
        # modeling_gigaam.py упоминает pyannote (только для transcribe_longform),
        # и transformers отказывается грузить без него — нам он не нужен
        dmu.check_imports = dmu.get_relative_imports
        print(f"[STT] загрузка GigaAM-v3 '{revision}' с HuggingFace...")
        t = time.time()
        m = AutoModel.from_pretrained("ai-sage/GigaAM-v3", revision=revision,
                                      trust_remote_code=True)
        self.m = m.model.to("cuda").eval()  # GigaAMASR
        print(f"[STT] готово за {time.time() - t:.1f}с")

    def __call__(self, audio: np.ndarray) -> str:
        # то же, что GigaAMASR.transcribe, но из массива, а не из файла через ffmpeg
        torch = self.torch
        with torch.inference_mode():
            wav = torch.from_numpy(audio).to("cuda").unsqueeze(0)
            length = torch.full([1], wav.shape[-1], device="cuda")
            enc, enc_len = self.m.forward(wav, length)
            text = self.m.decoding.decode(self.m.head, enc, enc_len)[0]
        torch.cuda.synchronize()
        return text


def make_model(spec: str):
    kind, arg = spec.split(":", 1)
    if kind == "whisper":
        return WhisperStt(arg)
    if kind == "gigaam":
        return GigaAmStt(arg)
    raise ValueError(f"неизвестная модель {spec}")


def vram_used_mb() -> int | None:
    import subprocess
    try:
        out = subprocess.run(
            ["nvidia-smi", "--query-gpu=memory.used", "--format=csv,noheader,nounits"],
            capture_output=True, text=True, check=True).stdout
        return int(out.split()[0])
    except Exception:
        return None


# --- прогон ---

def run(spec: str, sets: dict, show: int) -> dict:
    import gc
    import jiwer
    import torch

    before = vram_used_mb()
    model = make_model(spec)
    after = vram_used_mb()
    first = next(iter(sets.values()))
    model(first[0][1])  # прогрев: первые вызовы CUDA медленные

    res = {"vram": (after - before) if before is not None and after else None}
    for set_name, items in sets.items():
        refs, hyps, raw, times, dur = [], [], [], [], 0.0
        for _name, audio, ref in items:
            t = time.perf_counter()
            hyp = model(audio)
            times.append(time.perf_counter() - t)
            dur += len(audio) / 16000
            refs.append(normalize(ref))
            hyps.append(normalize(hyp))
            raw.append((ref, hyp))
        # пустые эталоны jiwer не любит — пропускаем такие пары
        pairs = [(r, h) for r, h in zip(refs, hyps) if r]
        wer = jiwer.wer([r for r, _ in pairs], [h for _, h in pairs])
        res[set_name] = {"wer": wer, "ms": 1000 * np.mean(times),
                         "rtf": sum(times) / dur}
        print(f"  {set_name:6s} WER {wer * 100:5.1f}%  "
              f"{1000 * np.mean(times):6.0f} мс/фраза  RTF {sum(times) / dur:.3f}")
        if show:
            bad = [(r, h, rr) for r, h, rr in zip(refs, hyps, raw) if r != h][:show]
            for _r, _h, (rr, hh) in bad:
                print(f"     эталон: {rr}\n     модель: {hh}")

    del model
    gc.collect()
    torch.cuda.empty_cache()
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--models", nargs="+", default=DEFAULT_MODELS)
    ap.add_argument("--sets", nargs="+", default=None,
                    help="какие наборы из data/ (по умолчанию все)")
    ap.add_argument("--show", type=int, default=0, help="примеров расхождений")
    args = ap.parse_args()

    names = args.sets or sorted(p.name for p in DATA_DIR.iterdir()
                                if (p / "refs.tsv").exists())
    if not names:
        sys.exit("нет данных: сначала python fetch_data.py (и/или record.py)")
    sets = {n: load_set(DATA_DIR / n) for n in names}
    for n, items in sets.items():
        print(f"[data] {n}: {len(items)} фраз, "
              f"{sum(len(a) for _, a, _ in items) / 16000 / 60:.1f} мин")

    results = {}
    for spec in args.models:
        print(f"\n=== {spec}")
        results[spec] = run(spec, sets, args.show)

    print("\n" + "=" * 72)
    head = f"{'модель':24s}" + "".join(f"{n + ' WER':>12s}" for n in names)
    print(head + f"{'мс/фраза':>10s}{'VRAM МБ':>9s}")
    for spec, r in results.items():
        ms = np.mean([r[n]["ms"] for n in names])
        vram = f"{r['vram']:>9d}" if r["vram"] is not None else f"{'?':>9s}"
        print(f"{spec:24s}" + "".join(f"{r[n]['wer'] * 100:11.1f}%" for n in names)
              + f"{ms:10.0f}" + vram)


if __name__ == "__main__":
    main()
