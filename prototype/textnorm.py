"""Нормализация текста перед TTS: числа, время, градусы, проценты → слова.

Нужна для Silero: его алфавит без цифр, и цифры он молча выбрасывает
(«Таймер на 15 минут» → «Таймер на минуту»). Piper (espeak) цифры читает сам.

Падежи не согласуются (num2words даёт именительный), но единицы измерения
склоняются по числу: «1 градус / 2 градуса / 5 градусов».
"""

import re

from num2words import num2words


def _plural(n: int, one: str, few: str, many: str) -> str:
    n = abs(n) % 100
    if 11 <= n <= 14:
        return many
    return {1: one, 2: few, 3: few, 4: few}.get(n % 10, many)


def _num(s: str) -> str:
    s = s.replace(",", ".")
    return num2words(float(s) if "." in s else int(s), lang="ru")


def _time(m: re.Match) -> str:
    h, mm = int(m.group(1)), int(m.group(2))
    if mm == 0:
        return f"{_num(str(h))} {_plural(h, 'час', 'часа', 'часов')}"
    minutes = _num(str(mm)) if mm >= 10 else f"ноль {_num(str(mm))}"
    return f"{_num(str(h))} {minutes}"


def _degrees(m: re.Match) -> str:
    sign = {"+": "плюс ", "-": "минус ", "−": "минус "}.get(m.group(1) or "", "")
    n = m.group(2)
    unit = _plural(int(float(n.replace(",", "."))), "градус", "градуса", "градусов")
    return f"{sign}{_num(n)} {unit}"


def _percent(m: re.Match) -> str:
    n = m.group(1)
    unit = "процента" if "." in n or "," in n else \
        _plural(int(n), "процент", "процента", "процентов")
    return f"{_num(n)} {unit}"


# Латиница → кириллица «как читается» (грубо, но лучше тишины: Silero латиницу
# тоже выбрасывает молча — «Refrigerator.» превратился бы в пустую фразу).
_DIGRAPHS = [("sch", "ш"), ("sh", "ш"), ("ch", "ч"), ("zh", "ж"), ("kh", "х"), ("ph", "ф"),
             ("th", "т"), ("ts", "ц"), ("ck", "к"), ("qu", "кв"), ("oo", "у"), ("ee", "и"),
             ("ya", "я"), ("yu", "ю"), ("yo", "ё")]
_LETTERS = dict(zip("abdefghijklmnopqrstuvwxz",
                    ["а", "б", "д", "е", "ф", "г", "х", "и", "дж", "к", "л", "м", "н", "о", "п", "к",
                     "р", "с", "т", "у", "в", "в", "кс", "з"]))


def _translit_word(m: re.Match) -> str:
    w, out, i = m.group().lower(), [], 0
    while i < len(w):
        for lat, cyr in _DIGRAPHS:
            if w.startswith(lat, i):
                out.append(cyr)
                i += len(lat)
                break
        else:
            ch = w[i]
            if ch == "c":  # перед e/i/y — «с», иначе «к»
                out.append("с" if w[i + 1:i + 2] in ("e", "i", "y") else "к")
            elif ch == "y":  # перед гласной — «й», иначе «и»
                out.append("й" if w[i + 1:i + 2] in tuple("aeiou") else "и")
            else:
                out.append(_LETTERS.get(ch, ch))
            i += 1
    return "".join(out)


def translit(text: str) -> str:
    return re.sub(r"[A-Za-z]+", _translit_word, text)


def for_silero(text: str) -> str:
    """Всё, что нужно Silero: числа словами + латиница кириллицей."""
    return translit(normalize(text))


def normalize(text: str) -> str:
    t = re.sub(r"\b([01]?\d|2[0-3]):([0-5]\d)\b", _time, text)
    t = re.sub(r"([+\-−])?(\d+(?:[.,]\d+)?)\s*°(?:\s*[CС]\b)?", _degrees, t)  # пробел после ° — не съедать
    t = re.sub(r"(\d+(?:[.,]\d+)?)\s*%", _percent, t)
    t = re.sub(r"(?<=\d)[  ](?=\d{3}\b)", "", t)  # «60 000» → «60000»
    t = re.sub(r"(?<![\w.,])[-−](?=\d)", "минус ", t)  # «от -3 до 4», но не «5-7»
    t = re.sub(r"\bм/с\b", "метров в секунду", t)
    t = re.sub(r"\d+(?:[.,]\d+)?", lambda m: _num(m.group()), t)
    return re.sub(r"\s+", " ", t).strip()
