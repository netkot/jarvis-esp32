"""Таймер: «Джарвис, поставь таймер на 5 минут» — по словам, без LLM.

Таймеры живут на терминале (firmware/terminal/timer.cpp): он звенит и без ПК, и в облачном
режиме. Сервер только разбирает фразу и шлёт кадр TIMER {"add": секунд} / {"cancel": true};
терминал после каждого изменения (и при подключении) присылает TIMERS {"left": [сек, ...],
"ringing": bool} — по нему сервер отвечает «сколько осталось».

  «поставь таймер на 5 минут», «таймер на полчаса», «засеки полторы минуты»,
  «таймер на 1 час 20 минут», «поставь таймер на две с половиной минуты», «таймер 30 секунд»
  «сколько осталось (на таймере)?», «отмени таймер», «выключи все таймеры»
Звон гасят кнопка или «Джарвис»; «стоп / хватит / понял» сразу после звона — «Выключил».
"""

import re
import time

from music import _TENS, _UNITS, _norm

MAX_S = 24 * 3600
RANG_S = 120                     # «стоп» столько секунд после звона — про таймер, не про музыку

_SET = r"(?:поставь|поставить|заведи|установи|включи|запусти|сделай|выстави|давай|нужен|сделать)"
_ADD = re.compile(rf"^(?:{_SET}\s+)?(?:мне\s+)?(?:еще\s+)?(?:один\s+)?таймер\w*\s+(?:на\s+)?(?P<d>.+)$"
                  rf"|^засеки\s+(?:мне\s+)?(?:на\s+)?(?P<d2>.+)$")
_CANCEL = re.compile(r"^(?:отмени|отменить|выключи|убери|сбрось|останови|удали|отключи|сними)\s+"
                     r"(?:все\s+)?таймер\w*$|^отмена\s+таймер\w*$|^таймер\w*\s+(?:отмени|отменить|выключи|не\s+нужен)$")
_LEFT = re.compile(r"\b(?:сколько|когда|осталось|скоро|как\s+там)\b")
_LEFT_ALONE = re.compile(r"^(?:а\s+)?(?:сколько\s+(?:еще\s+)?осталось(?:\s+времени)?|сколько\s+еще|когда\s+сработает)$")
_STOP = {"стоп", "хватит", "выключи", "выключай", "понял", "поняла", "спасибо", "ок", "окей", "хорошо",
         "все", "тихо", "замолчи", "достаточно", "отключи", "слышу"}
_STOP_EXTRA = {"таймер", "его", "звонок", "звон", "да", "уже", "ладно", "все"}

_UNIT = [(re.compile(r"^час\w*$"), 3600), (re.compile(r"^(?:минут\w*|минуточк\w*|мин)$"), 60),
         (re.compile(r"^(?:секунд\w*|сек)$"), 1)]
_HALF = {"полчаса": 1800, "полминуты": 30, "полчасика": 1800, "полторы": None, "полтора": None}
_EXTRA_NUM = {"одну": 1, "пару": 2, "пара": 2}


def _num(tokens: list[str], i: int) -> tuple[float | None, int]:
    """Число с позиции i: «5», «двадцать пять», «полторы» → (значение, следующая позиция)."""
    w = tokens[i]
    if w.isdigit():
        return float(w), i + 1
    if w in ("полторы", "полтора"):
        return 1.5, i + 1
    if w in _TENS:
        n = _TENS[w]
        u = _UNITS.get(tokens[i + 1], _EXTRA_NUM.get(tokens[i + 1], 0)) if i + 1 < len(tokens) else 0
        if 1 <= u <= 9 and w != "сто":
            return float(n + u), i + 2
        return float(n), i + 1
    if w in _UNITS:
        return float(_UNITS[w]), i + 1
    if w in _EXTRA_NUM:
        return float(_EXTRA_NUM[w]), i + 1
    return None, i


def duration(words: str) -> int | None:
    """«5 минут», «полчаса», «1 час 20 минут», «две с половиной минуты», «10» (минуты) → секунды."""
    t = words.replace("пол часа", "полчаса").replace("пол минуты", "полминуты").split()
    total, i, last_unit, pending = 0.0, 0, 60, None
    if not t:
        return None
    while i < len(t):
        w = t[i]
        if w in ("и", "на", "ровно", "где", "то", "примерно"):
            i += 1
            continue
        if w in ("полчаса", "полчасика", "полминуты"):
            total += _HALF[w]
            i += 1
            continue
        if w == "с" and i + 1 < len(t) and t[i + 1].startswith("половин"):
            if pending is not None:          # «две с половиной минуты»
                pending += 0.5
            else:                            # «минута с половиной»
                total += last_unit / 2
            i += 2
            continue
        unit = next((s for rx, s in _UNIT if rx.match(w)), None)
        if unit:
            total += (1 if pending is None else pending) * unit
            pending, last_unit = None, unit
            i += 1
            continue
        if pending is not None:
            return None
        pending, j = _num(t, i)
        if pending is None:
            return None
        i = j
    if pending is not None:                  # «таймер на 10» — минуты, «1 час 20» — минуты после часа
        total += pending * (60 if last_unit >= 60 else 1)
    s = round(total)
    return s if 0 < s <= MAX_S else None


def _words(n: int, female: bool) -> str:
    """Число прописью в винительном падеже: «одну», «две», «двадцать одну», «один», «два»."""
    if n == 0:
        return "ноль"
    names = {v: k for k, v in _UNITS.items() if k not in ("одна", "две", "один", "два")}
    names.update({v: k for k, v in _TENS.items()})
    one, two = ("одну", "две") if female else ("один", "два")

    def small(k: int) -> str:
        return one if k == 1 else two if k == 2 else names[k]
    if n < 20:
        return small(n)
    if n < 100:
        tens, u = n // 10 * 10, n % 10
        return names[tens] + (" " + small(u) if u else "")
    return str(n)


def _plural(n: int, forms: tuple[str, str, str]) -> str:
    if n % 10 == 1 and n % 100 != 11:
        return forms[0]
    if 2 <= n % 10 <= 4 and not 12 <= n % 100 <= 14:
        return forms[1]
    return forms[2]


_H = ("час", "часа", "часов")
_M = ("минуту", "минуты", "минут")
_S = ("секунду", "секунды", "секунд")


def spoken(sec: int) -> str:
    """Секунды → «пять минут», «один час двадцать минут», «полторы минуты», «тридцать секунд»."""
    if sec == 90:
        return "полторы минуты"
    if sec == 1800:
        return "полчаса"
    if sec == 5400:
        return "полтора часа"
    if sec in (60, 3600):
        return "минуту" if sec == 60 else "час"
    h, rest = divmod(sec, 3600)
    m, s = divmod(rest, 60)
    parts = []
    if h:
        parts.append(f"{_words(h, False)} {_plural(h, _H)}")
    if m:
        parts.append(f"{_words(m, True)} {_plural(m, _M)}")
    if s and not h:
        parts.append(f"{_words(s, True)} {_plural(s, _S)}")
    return " ".join(parts) or "меньше секунды"


def _left_now(state: dict) -> list[int]:
    """Сколько осталось по последнему кадру TIMERS, с поправкой на прошедшее время."""
    gone = time.monotonic() - state.get("at", time.monotonic())
    return [max(0, round(s - gone)) for s in state.get("left", [])]


def command(text: str, state: dict | None) -> tuple[str, int | None] | None:
    """('add', секунд) / ('cancel', None) / ('left', None) / ('stop', None) или None — не про таймер.
    state — последний кадр TIMERS терминала (пусто — прошивка без таймера)."""
    t = _norm(text)
    state = state or {}
    words = set(t.split())
    if (state.get("rang_at") and time.monotonic() - state["rang_at"] < RANG_S
            and words & _STOP and words <= _STOP | _STOP_EXTRA):
        return "stop", None
    m = _ADD.match(t)
    if m:
        sec = duration(m.group("d") or m.group("d2"))
        if sec is not None:
            return "add", sec
        if "таймер" in t:
            return "add", None               # «поставь таймер» без времени — спросить
    if _CANCEL.match(t):
        return "cancel", None
    if "таймер" in t and _LEFT.search(t):
        return "left", None
    if t in ("таймер", "поставь таймер", "таймер поставь"):
        return "add", None
    if _LEFT_ALONE.match(t) and state.get("left"):
        return "left", None
    return None


def reply(cmd: str, sec: int | None, state: dict | None) -> str:
    """Что сказать на команду (терминалу кадр TIMER шлёт server.py)."""
    state = state or {}
    if cmd == "stop":
        return "Выключил."
    if cmd == "add":
        if sec is None:
            return "На сколько поставить таймер?"
        return f"Поставил таймер на {spoken(sec)}."
    left = _left_now(state)
    if cmd == "cancel":
        if not left:
            return "Таймеров нет."
        return "Отменил таймер." if len(left) == 1 else "Отменил все таймеры."
    if not left:
        return "Таймер не запущен."
    if len(left) == 1:
        return f"Осталось {spoken(left[0])}." if left[0] else "Сейчас сработает."
    return "Таймеры: " + ", ".join(f"через {spoken(s)}" for s in left) + "."
