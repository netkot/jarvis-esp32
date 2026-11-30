"""Актуальные данные для Jarvis: то, чего модель сама знать не может.

Справка (`Context.notes`) подставляется в каждый запрос перед вопросом:
- всегда — текущие дата и время ПК;
- если вопрос про погоду или восход/закат (по ключевым словам) — прогноз Open-Meteo
  (бесплатно, без ключа); короткое уточнение сразу после такого вопроса («А завтра?») — тоже;
- если просят поискать в интернете или спрашивают то, что меняется (новости, курсы, цены,
  счёт матча, «кто такой») — короткий ответ и сниппеты Tavily (ключ TAVILY_API_KEY в .env).

Почему не вызов функций моделью: qwen3:8b с нашим промптом «первая фраза — до пяти
слов» на «Какая погода?» отвечала «Сейчас в городе.» без вызова (лучший вариант
промпта — 7/9), а иногда начинала говорить до вызова. Распознать вопрос о погоде
по словам надёжнее, второй проход LLM не нужен, и работает у любого провайдера.
"""

import json
import re
import time
import urllib.parse
import urllib.request
from datetime import date, datetime, timedelta

_WEEKDAYS = ["понедельник", "вторник", "среда", "четверг", "пятница", "суббота", "воскресенье"]
_MONTHS = ["января", "февраля", "марта", "апреля", "мая", "июня", "июля", "августа",
           "сентября", "октября", "ноября", "декабря"]

# WMO weather code → описание (https://open-meteo.com/en/docs, Weather variable documentation)
_WMO = {
    0: "ясно", 1: "преимущественно ясно", 2: "переменная облачность", 3: "пасмурно",
    45: "туман", 48: "туман с изморозью",
    51: "лёгкая морось", 53: "морось", 55: "сильная морось",
    56: "ледяная морось", 57: "сильная ледяная морось",
    61: "небольшой дождь", 63: "дождь", 65: "сильный дождь",
    66: "ледяной дождь", 67: "сильный ледяной дождь",
    71: "небольшой снег", 73: "снег", 75: "сильный снег", 77: "снежная крупа",
    80: "кратковременный дождь", 81: "ливень", 82: "сильный ливень",
    85: "снегопад", 86: "сильный снегопад",
    95: "гроза", 96: "гроза с градом", 99: "сильная гроза с градом",
}

_WEATHER_WORDS = re.compile(
    r"погод|градус|температур|дожд|ливн|снег|ветер|ветр|зонт|холодн|жарк|мороз|осадк|прогноз|"
    r"одеть|надеть|солнечн|гроз|туман|на улице|(?:будет|ли|там)\s+тепл|тепл\w*\s+ли\b",
    re.IGNORECASE)  # просто «тепло» — нет: «включи тепло в спальне»
_SUN_WORDS = re.compile(r"восход|закат|рассвет|солнц\w*\s+(?:вста|сад|сяд|зайд)|(?:вста|сад|сяд|зайд)\w*\s+солнц|"
                        r"темнеет|стемнеет|светает|световой день",
                        re.IGNORECASE)
# Уточнение к прошлому вопросу о погоде: «Завтра.», «А в Берлине?», «А в выходные?»
_FOLLOW_WORDS = re.compile(r"^\s*а\b|завтра|сегодня|выходн|суббот|воскресен|вечер|утр|ночь|днём|\bв[о]?\s+[А-ЯЁ]",
                           re.IGNORECASE)
FOLLOW_S = 120          # столько секунд уточнение ещё относится к погоде
_NOT_FOLLOW = re.compile(r"котор|\bчас|врем|число|день недели", re.IGNORECASE)  # «который сейчас» — о времени
MAX_DAYS = 10           # «прогноз на 10 дней»; дальше Open-Meteo уже неточен
_N_DAYS = re.compile(r"на\s+(\d+|неделю|две недели)\s*(?:дн|день|дня|$)?", re.IGNORECASE)
# «в/во <Город>»; слова после «в», которые городом не бывают
_CITY = re.compile(r"\bв[о]?\s+([А-ЯЁа-яё][а-яё-]{2,})")
_NOT_CITY = {"выходные", "субботу", "воскресенье", "понедельник", "вторник", "среду", "четверг",
             "пятницу", "течение", "ближайшие", "городе", "общем", "целом", "итоге", "обед",
             "полдень", "полночь", "час", "часов", "минут", "куртке", "пальто"}


def _day(d: date) -> str:
    return f"{_WEEKDAYS[d.weekday()]}, {d.day} {_MONTHS[d.month - 1]}"


# «завтра — понедельник» даём, только когда речь о днях: иначе модель вставляла его
# в болтовню («Как дела?» — «…Вечером наступит понедельник»)
_DAY_WORDS = re.compile(r"завтра|вчера|день|дня|дней|число|дат[аеу]|недел|месяц", re.IGNORECASE)


def now_text(user_text: str = "") -> str:
    n = datetime.now()
    s = f"{_day(n)} {n.year} года, {n.hour:02d}:{n.minute:02d}"
    if _DAY_WORDS.search(user_text):  # готовым текстом: сама модель сдвигала день недели неверно
        s += f"; завтра — {_day(n + timedelta(days=1))}"
    return s


def _get(url: str, timeout: float = 4.0) -> dict:
    with urllib.request.urlopen(url, timeout=timeout) as r:
        return json.load(r)


def _deg(t: float) -> str:
    # «12°» / «-3°»: textnorm прочитает с правильной формой («двенадцать градусов»),
    # а «12 градусов» модель переписывала как «12 градуса»
    return f"{round(t)}°"


def _nominatives(word: str) -> list[str]:
    """«Берлине» → «Берлин», «Москве» → «Москва», «Вене» → «Вена» (грубо, по окончанию)."""
    w = word.lower()
    out = [w]
    if w.endswith(("е", "и", "у", "ю")):
        stem = w[:-1]
        out += [stem, stem + "а", stem + "я", stem + "ь", stem + "и"]
    return out


class Weather:
    def __init__(self, cfg: dict):
        # Домашний город — не в репозитории: HOME_CITY / HOME_LAT / HOME_LON в .env
        # (или в переменных окружения); city / lat / lon в конфиге их перекрывают.
        from llm import _env_value   # здесь, а не наверху: llm сам импортирует этот модуль
        self.city = cfg.get("city") or _env_value("HOME_CITY") or "Лондон"
        lat = cfg.get("lat") or _env_value("HOME_LAT")
        lon = cfg.get("lon") or _env_value("HOME_LON")
        self.lat, self.lon = (float(lat), float(lon)) if lat and lon else (None, None)
        self._geo: dict[str, tuple[float, float, str] | None] = {}

    def _geocode(self, word: str) -> tuple[float, float, str] | None:
        key = word.lower()
        if key not in self._geo:
            self._geo[key] = None
            for cand in _nominatives(word):
                q = urllib.parse.urlencode({"name": cand, "count": 5, "language": "ru"})
                for r in _get(f"https://geocoding-api.open-meteo.com/v1/search?{q}").get("results") or []:
                    if r.get("name", "").lower() == cand:   # только точное совпадение названия
                        self._geo[key] = (r["latitude"], r["longitude"], r["name"])
                        break
                if self._geo[key]:
                    break
        return self._geo[key]

    def locate(self, text: str) -> tuple[float, float, str]:
        for m in _CITY.finditer(text):
            word = m.group(1)
            if word.lower() in _NOT_CITY:
                continue
            found = self._geocode(word)
            if found:
                return found
        return self.lat, self.lon, self.city

    def report(self, text: str) -> str:
        lat, lon, name = self.locate(text)
        if lat is None:
            lat, lon, name = self._geocode(self.city) or (51.5074, -0.1278, "Лондон")
        q = urllib.parse.urlencode({
            "latitude": lat, "longitude": lon, "timezone": "auto", "forecast_days": MAX_DAYS + 1,
            "wind_speed_unit": "ms",
            "current": "temperature_2m,apparent_temperature,weather_code,wind_speed_10m",
            "daily": "weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,"
                     "sunrise,sunset",
        })
        d = _get(f"https://api.open-meteo.com/v1/forecast?{q}")
        cur, day = d["current"], d["daily"]
        days = [date.fromisoformat(t) for t in day["time"]]

        def day_text(i: int, sun: bool = True) -> str:
            # «послезавтра (вторник, 27 октября)»: с одной датой модель не связывала её с
            # «послезавтра» и продолжала ряд из прошлых ответов (06:39 вместо 06:40)
            rel = ["сегодня", "завтра", "послезавтра"][i] if i < 3 else ""
            label = f"{rel} ({_day(days[i])})" if rel else _day(days[i])
            rain = day["precipitation_probability_max"][i]
            s = (f"{label}: {_WMO.get(day['weather_code'][i], 'без осадков')}, "
                 f"от {_deg(day['temperature_2m_min'][i])} до {_deg(day['temperature_2m_max'][i])}")
            s += f", вероятность осадков {rain} процентов" if rain else ""
            # восход/закат — всегда: на «А завтра?» после вопроса о закате слова «закат»
            # в тексте уже нет, и без данных модель время выдумывала
            return s + (f", восход {day['sunrise'][i][11:16]}, закат {day['sunset'][i][11:16]}" if sun else "")

        t = text.lower()
        n = _N_DAYS.search(t)
        if n:
            k = {"неделю": 7, "две недели": MAX_DAYS}.get(n.group(1)) or int(n.group(1))
            idx = list(range(min(max(k, 1), MAX_DAYS)))
        elif "послезавтра" in t:
            idx = [2]
        elif "завтра" in t:
            idx = [1]
        elif re.search(r"выходн|суббот|воскресен", t):
            idx = [i for i, dd in enumerate(days) if dd.weekday() >= 5][:2]
        else:
            idx = [0, 1]
        now = (f"сейчас {_WMO.get(cur['weather_code'], '')}, {_deg(cur['temperature_2m'])}, "
               f"ощущается как {_deg(cur['apparent_temperature'])}, "
               f"ветер {round(cur['wind_speed_10m'])} метров в секунду")
        sun = len(idx) <= 3 or bool(_SUN_WORDS.search(text))   # в прогнозе на 10 дней — лишнее
        parts = ([now] if 0 in idx else []) + [day_text(i, sun) for i in idx]
        return f"Погода, {name}: " + "; ".join(parts) + "."


# --- поиск в интернете (Tavily) -------------------------------------------------------------
# Явная просьба: «поищи», «найди в интернете», «загугли», «узнай в сети»
_SEARCH_ASK = re.compile(
    r"\b(?:поищи|поищите|погугли|загугли|гугл\w*|пробей|"
    r"(?:найди|узнай|посмотри|глянь|проверь)\s+(?:мне\s+)?(?:в\s+(?:интернете|сети|гугле|google)|онлайн)|"
    r"в\s+интернете|в\s+сети\s+интернет|интернет\w*\s+поиск)\b", re.IGNORECASE)
# Темы, которых модель знать не может: свежие новости, курсы, цены, счёт матча
_SEARCH_TOPIC = re.compile(
    r"новост|что\s+(?:нового|случилось|произошло)|"
    r"\bкурс\w*\s+(?:доллар|евро|гривн|рубл|злот|фунт|юан|валют|биткоин|бит?коин|крипт|эфир)|"
    r"(?:доллар|евро|гривн|рубл|биткоин)\w*\s+(?:к|в)\s+(?:доллар|евро|гривн|рубл)|"
    r"сколько\s+стоит|\bцен[аыу]\s+на\b|почём|"
    r"\bсч[её]т\s+(?:матча|игры)|кто\s+(?:выиграл|победил)|чем\s+закончил|"
    r"\bкто\s+(?:такой|такая|такие|сейчас)\b|последн\w+\s+(?:верси|выпуск|сери|сезон|альбом|фильм)",
    re.IGNORECASE)
# Что срезать из запроса: обращение и сама просьба искать — Tavily это только мешает
_SEARCH_STRIP = re.compile(
    r"\b(?:джарвис|пожалуйста|слушай|"
    r"(?:поищи|поищите|погугли|загугли|найди|узнай|посмотри|глянь|проверь|пробей)(?:\s+мне)?|"
    r"в\s+(?:интернете|сети|гугле|google)|онлайн)\b[,.]?", re.IGNORECASE)
_NEWS = re.compile(r"новост|что\s+(?:нового|случилось|произошло)|сегодня\s+произошл", re.IGNORECASE)
_CAN = re.compile(r"\b(?:можешь|умеешь|сможешь|способен)\b", re.IGNORECASE)
SEARCH_FOLLOW_S = 120  # «А евро?» сразу после «Курс доллара» — тоже ищем, вместе с прошлым запросом


def _clip(s: str, n: int) -> str:
    s = " ".join((s or "").split())
    return s if len(s) <= n else s[:n].rsplit(" ", 1)[0] + "…"


class WebSearch:
    """Поиск Tavily (API для LLM: короткий ответ + сниппеты). Ключ — из env или .env."""

    URL = "https://api.tavily.com/search"

    def __init__(self, cfg: dict):
        self.key_env = cfg.get("api_key_env", "TAVILY_API_KEY")
        self.max_results = int(cfg.get("max_results", 5))
        self.timeout = float(cfg.get("timeout_s", 6))
        self.snippet = int(cfg.get("snippet_chars", 300))

    @staticmethod
    def wanted(text: str) -> bool:
        if _SEARCH_TOPIC.search(text):
            return True
        # «Ты можешь посмотреть в интернете?» — вопрос об умении, искать нечего
        return bool(_SEARCH_ASK.search(text)) and not _CAN.search(text)

    @staticmethod
    def query(text: str) -> str:
        q = " ".join(_SEARCH_STRIP.sub(" ", text).split()).strip(" ,.?!")
        return q or text.strip()

    def search(self, query: str, news: bool = False) -> str:
        from llm import _api_key     # здесь, а не наверху: llm сам импортирует этот модуль
        req = {"query": query, "search_depth": "basic", "max_results": self.max_results,
               "include_answer": "basic"}
        if news:
            req |= {"topic": "news", "days": 3}
        r = urllib.request.Request(self.URL, data=json.dumps(req).encode(), method="POST", headers={
            "Content-Type": "application/json", "Authorization": f"Bearer {_api_key(self.key_env)}"})
        with urllib.request.urlopen(r, timeout=self.timeout) as resp:
            d = json.load(resp)
        parts = []
        if d.get("answer"):
            parts.append(f"Краткий ответ поиска: {_clip(d['answer'], 600)}")
        for i, x in enumerate(d.get("results") or [], 1):
            parts.append(f"{i}. {_clip(x.get('title'), 120)}: {_clip(x.get('content'), self.snippet)}")
        if not parts:
            return f"Поиск в интернете по запросу «{query}» ничего не нашёл."
        return f"Найдено в интернете по запросу «{query}». " + " ".join(parts)


class Context:
    """Справка для LLM к конкретному вопросу."""

    def __init__(self, cfg: dict):
        self.weather = Weather(cfg)
        self._weather_at = 0.0      # когда в последний раз был вопрос о погоде (для уточнений)
        self.web = WebSearch(cfg["search"]) if cfg.get("search") else None
        self._search_at, self._last_query = 0.0, ""

    def _web_notes(self, user_text: str, weather_asked: bool) -> str | None:
        if not self.web:
            return None
        explicit = bool(_SEARCH_ASK.search(user_text)) and not _CAN.search(user_text)
        follow = (time.time() - self._search_at < SEARCH_FOLLOW_S and self._last_query and
                  len(user_text.split()) <= 4 and re.match(r"\s*(?:а|и)\b", user_text, re.IGNORECASE))
        # погоду лучше знает Open-Meteo: «поищи погоду» — туда, а не в поиск
        if weather_asked or not (explicit or _SEARCH_TOPIC.search(user_text) or follow):
            return None
        q = self.web.query(user_text)
        if follow and not explicit and not _SEARCH_TOPIC.search(user_text):
            # «А евро?» → «евро, а не: курс доллара к фунту»: новое — вперёд, прошлый вопрос — как
            # контекст; иначе «курс доллара к фунту а евро» давал курс доллара
            new = re.sub(r"^\s*(?:а|и)\b\s*", "", q, flags=re.IGNORECASE)
            q = f"{new} (вместо прошлого вопроса: {self._last_query})"
        else:
            self._last_query = q        # уточнения цепочкой («А евро?», «А злотый?») — к исходному
        self._search_at = time.time()
        t0 = time.time()
        try:
            w = self.web.search(q, news=bool(_NEWS.search(user_text)))
        except Exception as e:  # сеть/лимит/ключ: модель должна сказать, что не нашла, а не выдумать
            w = f"Поиск в интернете не удался ({type(e).__name__})."
        print(f"  🔎 [{(time.time() - t0) * 1000:.0f}мс] «{q}»: {w[:300]}")
        return w

    def notes(self, user_text: str) -> str:
        # «Текущие данные», не «справка»: модель повторяла слово («нет в справке», «не указан»)
        lines = [f"Текущие данные. Сейчас {now_text(user_text)}."]
        weather_asked = bool(_WEATHER_WORDS.search(user_text) or _SUN_WORDS.search(user_text))
        web = self._web_notes(user_text, weather_asked)
        if web:
            lines.append(web)
        # Уточнение к погоде — если это не поиск: «Поищи в интернете…» ловилось как «в Берлине»;
        # и не уточнение к более свежему поиску («А евро?»)
        follow = (not web and self._search_at < self._weather_at and
                  time.time() - self._weather_at < FOLLOW_S and
                  (_FOLLOW_WORDS.search(user_text) or len(user_text.split()) <= 3) and
                  not _NOT_FOLLOW.search(user_text) and not WebSearch.wanted(user_text))
        if weather_asked or follow:
            self._weather_at = time.time()
            t0 = time.time()
            try:
                w = self.weather.report(user_text)
            except Exception as e:  # сеть/API: модель должна сказать, что данных нет, а не выдумать
                w = f"Погоду узнать не удалось ({type(e).__name__})."
            print(f"  🌦  [{(time.time() - t0) * 1000:.0f}мс] {w}")
            lines.append(w)
        return " ".join(lines)
