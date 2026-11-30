"""Латентность LLM для голоса: локальная Ollama против облачных моделей.

Для каждой модели гоняет фразы через тот же Llm/SentenceSplitter, что и Jarvis
(системный промпт из config.yaml, без истории), и меряет:
  TTFT     — время до первого токена;
  1-е пр.  — время до первого целого предложения (с него Piper начинает говорить);
  всего    — время до конца ответа.
Печатает медиану и худший случай (p90) — для голоса важны оба.

  python latency.py                                    # модели по умолчанию
  python latency.py --models ollama:qwen2.5:7b-instruct openai:gpt-4.1-mini
  python latency.py --models ollama:qwen3:8b,nothink --system prompt.txt --show   # другой промпт
"""

import argparse
import copy
import statistics
import sys
import time
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "prototype"))
from llm import Llm, SentenceSplitter  # noqa: E402

DEFAULT_MODELS = [
    "ollama:qwen2.5:7b-instruct",
    "openai:gpt-4o-mini",
    "openai:gpt-4.1-mini",
    "openai:gpt-4.1-nano",
    "openai:gpt-5.4-mini",
    "openai:gpt-5.4-nano",
]

# те же команды, что в bench/stt/record.py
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


def make_llm(spec: str, base: dict) -> Llm:
    """spec: провайдер:модель[,nothink] — nothink выключает рассуждения (Ollama think=false)."""
    spec, _, flag = spec.partition(",")
    provider, model = spec.split(":", 1)
    cfg = copy.deepcopy(base)
    cfg["provider"] = provider
    cfg["keep_history"] = False  # каждая фраза — независимый запрос
    cfg.setdefault(provider, {})["model"] = model
    if flag == "nothink":
        cfg[provider]["think"] = False
    return Llm(cfg)


def one(llm: Llm, text: str) -> tuple[float, float, float, str, str]:
    t0 = time.perf_counter()
    ttft = first = None
    first_sentence = ""
    splitter = SentenceSplitter()
    reply = ""
    for delta in llm.stream_reply(text):
        now = time.perf_counter() - t0
        ttft = ttft if ttft is not None else now
        if first is None and (done := splitter.push(delta)):
            first, first_sentence = now, done[0]
        reply += delta
    total = time.perf_counter() - t0
    if first is None:  # ответ из одного предложения без точки — уйдёт по flush
        first, first_sentence = total, reply.strip()
    return ttft or total, first, total, reply.strip(), first_sentence


def p90(xs: list[float]) -> float:
    return sorted(xs)[max(0, int(round(0.9 * len(xs))) - 1)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--models", nargs="+", default=DEFAULT_MODELS)
    ap.add_argument("--show", action="store_true", help="печатать ответы")
    ap.add_argument("--system", help="файл с системным промптом вместо llm.system из config.yaml")
    args = ap.parse_args()

    base = yaml.safe_load((ROOT / "prototype" / "config.yaml").read_text(encoding="utf-8"))["llm"]
    if args.system:
        base["system"] = Path(args.system).read_text(encoding="utf-8").strip()
    rows = []
    for spec in args.models:
        print(f"\n=== {spec}")
        try:
            llm = make_llm(spec, base)
            one(llm, "Привет")  # прогрев: соединение/TLS, загрузка модели в VRAM
        except Exception as e:
            print(f"  ошибка: {e}")
            continue
        ttfts, firsts, totals, lens = [], [], [], []
        for text in PHRASES:
            try:
                ttft, first, total, reply, first_sentence = one(llm, text)
            except Exception as e:
                print(f"  ошибка на «{text}»: {e}")
                break
            ttfts.append(ttft)
            firsts.append(first)
            totals.append(total)
            lens.append(len(first_sentence.split()))
            line = f"  {ttft * 1000:5.0f} / {first * 1000:5.0f} / {total * 1000:5.0f} мс"
            print(line + (f"  {reply}" if args.show else ""))
        if ttfts:
            rows.append((spec, ttfts, firsts, totals, lens))

    print("\n" + "=" * 78)
    print(f"{'модель':30s}{'TTFT мед/p90':>16s}{'1-е пр. мед/p90':>18s}{'всего мед':>12s}{'слов в 1-м':>12s}")
    for spec, ttfts, firsts, totals, lens in rows:
        ms = lambda xs: f"{statistics.median(xs) * 1000:5.0f}/{p90(xs) * 1000:5.0f}"
        print(f"{spec:30s}{ms(ttfts):>16s}{ms(firsts):>18s}"
              f"{statistics.median(totals) * 1000:12.0f}{statistics.median(lens):12.0f}")


if __name__ == "__main__":
    main()
