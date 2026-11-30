"""Команды ленте терминала (кадр LED, с terminal-0.13), по словам, без LLM.

«переключи эффект», «следующий эффект» → {"effect": "next"} — эффект под музыку по кругу;
«яркость эффектов 50%», «яркость подсветки на семьдесят процентов», «яркость на максимум»
→ {"brightness": 0..100} — яркость всей ленты (терминал помнит её в NVS, с terminal-0.14).
"""

import re

from music import _norm, _percent

DEFAULT_BRIGHTNESS = 25   # так лента светит из коробки (BRIGHTNESS_DEFAULT в прошивке)

_FX = re.compile(r"^(?:(?:переключи|смени|поменяй|включи)\s+)?(?:следующ\w*\s+|друг\w*\s+)?"
                 r"эффект\w*(?:\s+(?:подсветки|ленты|света))?$")
_BRIGHT = re.compile(r"^(?:(?:поставь|установи|выставь|сделай)\s+)?яркость"
                     r"(?:\s+(?:эффект\w*|подсветки|ленты|светодиодов))?\s+(?:на\s+)?(?P<v>.+)$")


def command(text: str) -> dict | None:
    t = _norm(text)
    if _FX.match(t):
        return {"effect": "next"}
    m = _BRIGHT.match(t)
    if not m:
        return None
    v = m.group("v")
    if re.match(r"^(?:максимум|максимальн\w*|полную)$", v):
        return {"brightness": 100}
    if re.match(r"^(?:минимум|минимальн\w*)$", v):
        return {"brightness": 5}
    if re.match(r"^(?:обычн\w*|по\s+умолчанию|нормальн\w*|как\s+было)$", v):
        return {"brightness": DEFAULT_BRIGHTNESS}
    p = _percent(v)
    return None if p is None else {"brightness": p}
