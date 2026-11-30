"""Тест вызова функций (умный дом) на русском: правильно ли модель выбирает инструмент
и заполняет аргументы. Главный критерий выбора локальной LLM для Jarvis.

Фразы — в том виде, в каком их отдаёт GigaAM (с цифрами и пунктуацией).
Оценка по каждой фразе:
  ok    — нужные инструменты с нужными ключевыми аргументами (лишние аргументы не штрафуются);
  tool  — инструмент выбран верно, но аргументы не те;
  miss  — не тот инструмент / не вызвала / вызвала там, где надо было просто ответить.

  python tools.py
  python tools.py --models "qwen3:8b,nothink" gemma4:e4b --show
"""

import argparse
import json
import statistics
import sys
import time

import ollama

HOST = "http://127.0.0.1:11434"  # не localhost — на Windows теряет ~2с

ROOMS = ["кухня", "гостиная", "спальня", "ванная", "прихожая", "везде"]

SYSTEM = (
    "Ты — Джарвис, голосовой помощник в умном доме. Отвечай только на русском, "
    "кратко, одно-два предложения. Если просьбу можно выполнить инструментом — вызови "
    "его, не выдумывай результат. Погоду, вычисления и состояние дома узнавай только "
    "через инструменты. Если инструмент не нужен — просто ответь."
)


def fn(name, desc, props, required):
    return {"type": "function", "function": {
        "name": name, "description": desc,
        "parameters": {"type": "object", "properties": props, "required": required}}}


ROOM = {"type": "string", "enum": ROOMS, "description": "комната"}
TOOLS = [
    fn("set_light", "Включить/выключить свет или задать яркость",
       {"room": ROOM, "on": {"type": "boolean"},
        "brightness": {"type": "integer", "description": "яркость 0-100 %"}},
       ["room", "on"]),
    fn("set_device", "Включить/выключить бытовое устройство",
       {"device": {"type": "string", "enum": ["телевизор", "кондиционер", "чайник", "робот-пылесос", "духовка"]},
        "room": ROOM, "on": {"type": "boolean"}},
       ["device", "on"]),
    fn("set_cover", "Шторы/жалюзи: положение 0 = закрыты, 100 = открыты",
       {"room": ROOM, "position": {"type": "integer"}}, ["room", "position"]),
    fn("set_volume", "Громкость колонки: изменить на шаг или задать уровень",
       {"direction": {"type": "string", "enum": ["up", "down"]},
        "level": {"type": "integer", "description": "уровень 0-100"}}, []),
    fn("play_music", "Включить музыку", {"query": {"type": "string", "description": "жанр/исполнитель/настроение"}},
       ["query"]),
    fn("set_timer", "Запустить таймер", {"minutes": {"type": "number"}}, ["minutes"]),
    fn("set_reminder", "Создать напоминание",
       {"time": {"type": "string", "description": "время ЧЧ:ММ или 'через N минут'"},
        "text": {"type": "string"}}, ["time", "text"]),
    fn("get_weather", "Узнать погоду",
       {"city": {"type": "string"}, "when": {"type": "string", "enum": ["сейчас", "сегодня", "завтра", "выходные"]}},
       ["when"]),
    fn("add_to_shopping_list", "Добавить товары в список покупок",
       {"items": {"type": "array", "items": {"type": "string"}}}, ["items"]),
    fn("calculate", "Посчитать арифметическое выражение", {"expression": {"type": "string"}}, ["expression"]),
]

# (фраза, ожидаемые вызовы [(инструмент, {ключевые аргументы})]); [] = отвечать без инструмента.
# Значение аргумента: точное, или callable-проверка, или None = «любое, но есть».
has = lambda *subs: (lambda v: isinstance(v, str) and all(s in v.lower() for s in subs))
num = lambda x: (lambda v: v is not None and abs(float(v) - x) < 1e-6)
CASES = [
    ("Джарвис, включи свет на кухне.", [("set_light", {"room": "кухня", "on": True})]),
    ("Выключи свет в спальне.", [("set_light", {"room": "спальня", "on": False})]),
    ("Сделай свет в гостиной на 30%.", [("set_light", {"room": "гостиная", "brightness": num(30)})]),
    ("Выключи везде свет.", [("set_light", {"room": "везде", "on": False})]),
    ("Включи свет на кухне и выключи в гостиной.",
     [("set_light", {"room": "кухня", "on": True}), ("set_light", {"room": "гостиная", "on": False})]),
    ("Выключи телевизор в гостиной.", [("set_device", {"device": "телевизор", "on": False})]),
    ("Включи чайник.", [("set_device", {"device": "чайник", "on": True})]),
    ("Запусти пылесос.", [("set_device", {"device": "робот-пылесос", "on": True})]),
    ("Открой шторы в спальне наполовину.", [("set_cover", {"room": "спальня", "position": num(50)})]),
    ("Закрой шторы в гостиной.", [("set_cover", {"room": "гостиная", "position": num(0)})]),
    ("Сделай потише, пожалуйста.", [("set_volume", {"direction": "down"})]),
    ("Громкость на 40.", [("set_volume", {"level": num(40)})]),
    ("Включи музыку для работы.", [("play_music", {"query": None})]),
    ("Поставь таймер на 15 минут.", [("set_timer", {"minutes": num(15)})]),
    ("Таймер на полтора часа.", [("set_timer", {"minutes": num(90)})]),
    ("Напомни мне в 7 вечера позвонить маме.",
     [("set_reminder", {"time": has("19"), "text": has("мам")})]),
    ("Напомни через час выключить духовку.", [("set_reminder", {"time": None, "text": has("духовк")})]),
    ("Какая завтра погода в Париже?", [("get_weather", {"city": has("париж"), "when": "завтра"})]),
    ("Сколько градусов сейчас на улице?", [("get_weather", {"when": "сейчас"})]),
    ("Добавь молоко и хлеб в список покупок.",
     [("add_to_shopping_list", {"items": lambda v: isinstance(v, list) and len(v) == 2})]),
    ("Сколько будет 237 умножить на 4?", [("calculate", {"expression": lambda v: "237" in str(v) and "4" in str(v)})]),
    ("Расскажи что-нибудь интересное про космос.", []),
    ("Переведи на английский слово холодильник.", []),
    ("Спасибо, на сегодня всё.", []),
]


def _match(v, got) -> bool:
    """Сравнить аргумент с ожиданием; кривой тип от модели = несовпадение."""
    try:
        return v(got) if callable(v) else got == v
    except (TypeError, ValueError):
        return False


def check(calls: list[tuple[str, dict]], expected: list) -> str:
    if not expected:
        return "ok" if not calls else "miss"
    if sorted(n for n, _ in calls) != sorted(n for n, _ in expected):
        return "miss"
    remaining = list(calls)
    for name, want in expected:
        for i, (n, args) in enumerate(remaining):
            if n == name and all(
                (k in args) if v is None else _match(v, args.get(k))
                for k, v in want.items()
            ):
                remaining.pop(i)
                break
        else:
            return "tool"
    return "ok"


def run(client: ollama.Client, spec: str, show: bool) -> dict:
    model, _, flag = spec.partition(",")
    extra = {"think": False} if flag == "nothink" else {}
    opts = {"temperature": 0.2, "num_ctx": 4096}
    client.chat(model=model, messages=[{"role": "user", "content": "Привет"}], options=opts, **extra)  # прогрев
    score = {"ok": 0, "tool": 0, "miss": 0}
    times = []
    for text, expected in CASES:
        t = time.perf_counter()
        r = client.chat(model=model, options=opts, tools=TOOLS, **extra, messages=[
            {"role": "system", "content": SYSTEM}, {"role": "user", "content": text}])
        times.append(time.perf_counter() - t)
        calls = [(c.function.name, dict(c.function.arguments or {}))
                 for c in (r.message.tool_calls or [])]
        verdict = check(calls, expected)
        score[verdict] += 1
        if show or verdict != "ok":
            got = "; ".join(f"{n}({json.dumps(a, ensure_ascii=False)})" for n, a in calls) \
                or f"ответ: {(r.message.content or '').strip()[:90]}"
            print(f"  [{verdict:4s}] {times[-1] * 1000:5.0f}мс  {text}\n           → {got}")
    return {"score": score, "ms": 1000 * statistics.median(times)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--models", nargs="+", required=True,
                    help="модель Ollama[,nothink]")
    ap.add_argument("--show", action="store_true", help="печатать и верные ответы")
    args = ap.parse_args()
    client = ollama.Client(host=HOST)
    results = {}
    for spec in args.models:
        print(f"\n=== {spec}")
        try:
            results[spec] = run(client, spec, args.show)
        except Exception as e:
            print(f"  ошибка: {e}")
    print("\n" + "=" * 64)
    print(f"{'модель':44s}{'верно':>8s}{'аргум.':>8s}{'мимо':>6s}{'мс':>7s}")
    for spec, r in results.items():
        s = r["score"]
        print(f"{spec:44s}{s['ok']:>5d}/{len(CASES)}{s['tool']:>8d}{s['miss']:>6d}{r['ms']:>7.0f}")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    main()
