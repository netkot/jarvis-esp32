"""Заряд батареи терминала: «Джарвис, сколько заряда?», по словам, без LLM.

Терминал меряет банки сам (делитель на GPIO1, firmware/terminal/battery.cpp) и шлёт кадр
BATTERY {"present": true, "volts": 3.92, "percent": 68} — при подключении, при изменении на 1%
и раз в минуту (с terminal-0.33). Датчика сети нет (hardware/battery-assembly.md, шаг 3.3
отменён), поэтому на зарядке напряжение и проценты завышены, пока заряд не кончится.
"""

import re

from music import _norm

# «сколько заряда», «какой заряд батареи», «как батарея», «уровень заряда», «сколько осталось батареи»
_ASK = re.compile(r"\b(?:сколько|какой|какая|каков\w*|как|уровень|много\s+ли|осталось|проверь|скажи)\b"
                  r".*\b(?:заряд\w*|батаре\w*|аккумулятор\w*)")
_ALONE = re.compile(r"^(?:заряд\w*|батаре\w*|аккумулятор\w*)(?:\s+\w+)?$")   # «заряд», «заряд батареи»
_VOLTS = re.compile(r"\b(?:напряжени\w*|вольт\w*)\b")                    # «напряжение батарей»
_NOT = re.compile(r"\b(?:зарядк\w*|заряди\w*)\b")                         # «поставь на зарядку» и т. п.
# чужая батарея — вопрос к LLM: «сколько стоит аккумулятор для машины», «как батарея у телефона»
_OTHER = re.compile(r"\b(?:стоит|стоимост\w*|цен\w*|купить|для|телефон\w*|машин\w*|авто\w*|ноутбук\w*"
                    r"|смартфон\w*|часов|пульт\w*|литиев\w*|солнечн\w*)\b")


def command(text: str) -> bool:
    """True — реплика целиком вопрос о заряде."""
    t = _norm(text)
    if _OTHER.search(t):
        return False
    if _NOT.search(t) and not re.search(r"\bзаряд(?:а|ом|е)?\b", t):
        return False
    if _VOLTS.search(t) and re.search(r"\b(?:батаре\w*|аккумулятор\w*|банк\w*)", t):
        return True
    return bool(_ASK.search(t) or _ALONE.match(t))


def asks_volts(text: str) -> bool:
    return bool(_VOLTS.search(_norm(text)))


def _percent_word(n: int) -> str:
    if n % 10 == 1 and n % 100 != 11:
        return "процент"
    if 2 <= n % 10 <= 4 and not 12 <= n % 100 <= 14:
        return "процента"
    return "процентов"


def reply(state: dict | None, volts: bool = False) -> str:
    """Ответ по последнему кадру BATTERY (None — терминал его не присылал); volts — спросили напряжение."""
    if not state:
        return "Не знаю: эта прошивка не сообщает заряд."
    if not state.get("present"):
        return "Батарея не подключена."
    pct = int(state.get("percent", 0))
    said = f"Заряд примерно {pct} {_percent_word(pct)}."
    if volts and state.get("volts"):
        v = round(float(state["volts"]), 2)
        whole, frac = int(v), round((v - int(v)) * 100)
        said = f"Напряжение {whole} и {frac} сотых вольта, это примерно {pct} {_percent_word(pct)}."
    if pct <= 15:
        said += " Пора на зарядку."
    return said
