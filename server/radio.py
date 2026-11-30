"""Интернет-радио: сначала проверенный список stations.json, затем каталог Radio Browser.

find("ретро fm") → станции по порядку, Music перебирает их, пока одна не заиграет:
  - жанр («радио джаз» → тег jazz): станции списка с этим тегом, за ними каталог;
  - название («кисс фм», «включи европу плюс» → «европа плюс»): станция списка, за ней
    её соседи по жанру (для «следующая»); нет в списке — каталог по названию.
В каталоге много мёртвого: российские хосты отсюда не открываются (Европа Плюс, Ретро FM,
Маяк, Шансон — hostingradio/streamr/vgtrk), часть ссылок отдаёт страницу 404 вместо
потока. Такие хосты (BLOCKED) из каталога выбрасываются. У станции списка несколько
зеркал (urls) — Music пробует их по очереди.

Список проверяется скриптом check_stations.py; после правки stations.json — ещё
firmware/tools/gen_stations.py (тот же список в прошивке, облачный режим).

  music:
    radio:
      default: Радио Relax    # «включи радио» без названия
"""

import json
import re
import urllib.parse
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path

SERVERS = ["https://de1.api.radio-browser.info", "https://fi1.api.radio-browser.info",
           "https://de2.api.radio-browser.info"]
LIMIT = 8
GENRES = {
    "джаз": "jazz", "рок": "rock", "классика": "classical", "классическая": "classical",
    "классической музыки": "classical", "классическая музыка": "classical", "поп": "pop",
    "электронная": "electronic", "электроника": "electronic", "хаус": "house", "транс": "trance",
    "лаунж": "lounge", "чилаут": "chillout", "релакс": "relax", "спокойное": "relax",
    "спокойная музыка": "relax", "блюз": "blues", "кантри": "country", "метал": "metal",
    "рэп": "rap", "хип хоп": "hip-hop", "регги": "reggae", "диско": "disco", "шансон": "chanson",
    "новости": "news", "амбиент": "ambient", "эмбиент": "ambient", "лофай": "lofi",
    "детское": "kids", "ретро": "retro", "танцевальное": "dance", "танцевальная": "dance",
    "дэнс": "dance", "фолк": "folk",
}
# Хосты из каталога, что отсюда не играют (2026-11, check_stations.py): гео-блок РФ и
# ссылки на страницы вместо потока
BLOCKED = ("hostingradio.ru", "streamr.ru", "cdnvideo.ru", "volna.top", "rusongs.ru", "mediacdn.ru",
           "govoritmoskva.ru", "radiord.ru", "rautemusik.fm", "radioho.st", "breakz.fm",
           "cast.mediaonline.net.ua")
STATIONS_FILE = Path(__file__).with_name("stations.json")


@dataclass
class Station:
    name: str
    url: str                                          # первое зеркало
    say: str = ""                                     # как произносить; "" — из name
    urls: list[str] = field(default_factory=list)     # все зеркала по порядку

    def __post_init__(self):
        if not self.urls:
            self.urls = [self.url]


_UA = str.maketrans({"ё": "е", "і": "и", "ї": "и", "є": "е", "ґ": "г"})


def key(text: str) -> str:
    """Для сравнения: нижний регистр, украинские буквы как русские, «фм» = «fm», без знаков
    и без слова «радио». Так же (gen_stations.py) готовятся названия для прошивки."""
    t = re.sub(r"[^0-9a-zа-я]+", " ", text.lower().translate(_UA))
    words = ["fm" if w == "фм" else w for w in t.split() if w not in ("радио", "radio")]
    return " ".join(words)


def _load() -> tuple[list[dict], str]:
    data = json.loads(STATIONS_FILE.read_text(encoding="utf-8"))
    return data["stations"], data.get("default", "")


CURATED, CURATED_DEFAULT = _load()


def _station(s: dict) -> Station:
    return Station(s["name"], s["urls"][0], s.get("say", ""), list(s["urls"]))


def _by_genre(tag: str) -> list[Station]:
    return [_station(s) for s in CURATED if tag in s.get("genres", [])]


def _by_name(q: str) -> list[Station]:
    """Станция списка по названию, за ней соседи по её первому жанру; [] — нет такой."""
    k = key(q)
    for s in CURATED:
        if k and k in {key(s["name"]), *(key(a) for a in s.get("aliases", []))}:
            near = _by_genre(s["genres"][0]) if s.get("genres") else []
            return [_station(s)] + [n for n in near if n.name != s["name"]]
    return []


def _get(path: str, params: dict) -> list[dict]:
    query = urllib.parse.urlencode({"limit": LIMIT * 2, "hidebroken": "true", "order": "clickcount",
                                    "reverse": "true", **params})
    for base in SERVERS:  # зеркала каталога: первое ответившее
        try:
            req = urllib.request.Request(f"{base}{path}?{query}", headers={"User-Agent": "Jarvis/1.0"})
            with urllib.request.urlopen(req, timeout=5) as r:
                return json.load(r)
        except (OSError, ValueError):
            continue
    return []


def _stations(rows: list[dict]) -> list[Station]:
    seen, out = set(), []
    # российские станции отсюда в основном не открываются (гео-блок) — в конец, а не прочь:
    # бывают и живые (101.ru)
    for r in sorted(rows, key=lambda r: r.get("countrycode") == "RU"):
        url = r.get("url_resolved") or r.get("url")
        host = urllib.parse.urlsplit(url or "").hostname or ""
        if url and url not in seen and not any(host == b or host.endswith("." + b) for b in BLOCKED):
            seen.add(url)
            out.append(Station(r.get("name", "").strip(), url))
    return out[:LIMIT]


def _merge(*lists: list[Station]) -> list[Station]:
    seen, out = set(), []
    for st in (s for lst in lists for s in lst):
        if st.url not in seen:
            seen.add(st.url)
            out.append(st)
    return out


def find(query: str, default: str = "") -> list[Station]:
    """Станции по запросу (нормализованному: нижний регистр, «fm» латиницей); [] — не нашлось."""
    q = query.strip() or default or CURATED_DEFAULT
    core = " ".join(w for w in q.split() if w != "радио")
    if core in GENRES:
        tag = GENRES[core]
        return _merge(_by_genre(tag), _stations(_get("/json/stations/search", {"tag": tag})))
    # «включи европу плюс» — в каталоге именительный: «европа плюс»
    nominative = " ".join(re.sub(r"у$", "а", re.sub(r"ю$", "я", w)) for w in core.split())
    names = list(dict.fromkeys(n for n in (q, core, nominative) if n))   # без повторов, по порядку
    for name in names:
        found = _by_name(name)
        if found:
            return found
    for name in names:
        found = _stations(_get("/json/stations/search", {"name": name}))
        if found:
            return found
    return []


def spoken(st: Station | str) -> str:
    """Название для озвучки: say из списка; иначе без кавычек и хвостов, а латиницу Silero
    не читает — тогда пусто."""
    if isinstance(st, Station):
        if st.say:
            return st.say
        st = st.name
    n = re.split(r"\s+[-–(|]\s*|\s*\(|\s+\d", st)[0]   # без «(Radio Mayak)», «- Москва», «98.9 FM»
    n = re.sub(r"[\"«»'']", "", n)
    n = re.sub(r"\bFM\b", "эф эм", n, flags=re.I)
    n = " ".join(n.split())
    return "" if re.search(r"[A-Za-z]", n) else n
