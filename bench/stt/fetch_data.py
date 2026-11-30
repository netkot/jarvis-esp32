"""Скачать тестовые русские фразы с эталонными текстами (через HF dataset viewer).

Наборы:
  golos — Sber Golos crowd: команды голосовому ассистенту. NB: это данные самого
          Сбера, GigaAM на них обучался — результат GigaAM здесь завышен.
  sova  — SOVA RuDevices: речь, записанная на бытовые устройства. Независимый набор.

Результат: data/<набор>/NNNN.wav + data/<набор>/refs.tsv (имя файла \t эталон).

  python fetch_data.py            # по 100 фраз из каждого набора
  python fetch_data.py --n 50
"""

import argparse
import json
import random
import time
import urllib.error
import urllib.request
from pathlib import Path

API = "https://datasets-server.huggingface.co"
PAGE = 100  # максимум строк за один запрос к API
DATASETS = {
    "golos": "bond005/sberdevices_golos_10h_crowd",
    "sova": "bond005/sova_rudevices",
}
DATA_DIR = Path(__file__).parent / "data"


def retry(fn, *args, attempts: int = 6):
    """HF dataset viewer отвечает 429 при частых запросах — ждём и повторяем."""
    for i in range(attempts):
        try:
            return fn(*args)
        except urllib.error.HTTPError as e:
            if e.code != 429 or i == attempts - 1:
                raise
            time.sleep(5 * 2 ** i)


def get_json(url: str) -> dict:
    with urllib.request.urlopen(url, timeout=60) as r:
        return json.load(r)


def num_rows(ds: str) -> int:
    d = get_json(f"{API}/size?dataset={ds}")
    for s in d["size"]["splits"]:
        if s["split"] == "test":
            return s["num_rows"]
    raise RuntimeError(f"нет test-сплита у {ds}")


def fetch(name: str, ds: str, n: int, seed: int) -> None:
    out = DATA_DIR / name
    out.mkdir(parents=True, exist_ok=True)
    total = num_rows(ds)
    # случайные страницы по PAGE фраз по всему test-сплиту, воспроизводимо по seed;
    # из каждой берём n_per_page случайных — меньше запросов к API (у него лимит)
    rng = random.Random(seed)
    pages = rng.sample(range(total // PAGE), min(4, total // PAGE))
    n_per_page = -(-n // len(pages))
    refs = []
    for p in pages:
        url = (f"{API}/rows?dataset={ds}&config=default&split=test"
               f"&offset={p * PAGE}&length={PAGE}")
        rows = [r["row"] for r in retry(get_json, url)["rows"]]
        # в sova встречаются фразы без эталона
        rows = [r for r in rows if (r["transcription"] or "").strip()]
        for row in rng.sample(rows, min(n_per_page, len(rows), n - len(refs))):
            wav = out / f"{len(refs):04d}.wav"
            retry(urllib.request.urlretrieve, row["audio"][0]["src"], wav)
            refs.append(f"{wav.name}\t{' '.join(row['transcription'].split())}")
            print(f"\r[{name}] {len(refs)}/{n}", end="", flush=True)
    (out / "refs.tsv").write_text("\n".join(refs) + "\n", encoding="utf-8")
    print(f"\n[{name}] готово: {out} (из {total} фраз test)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=100, help="фраз на набор")
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--sets", nargs="+", default=list(DATASETS), choices=DATASETS)
    args = ap.parse_args()
    for name in args.sets:
        fetch(name, DATASETS[name], args.n, args.seed)


if __name__ == "__main__":
    main()
