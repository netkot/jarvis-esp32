"""Музыка на терминал: треки библиотеки (DLNA или папка, library.py), YouTube или интернет-радио,
ffmpeg → PCM → кадры TTS_AUDIO.

Терминал играет всё, что пришло, из кольца ~20 с и лишнее отбрасывает, поэтому
файлы шлём в темпе реального времени с запасом LEAD_S впереди: хватает на сбои
Wi-Fi, а остановка обрывает не больше нескольких секунд, лежащих в кольце.
Радио само идёт в реальном времени и запаса не даёт — копим PREBUF_S, потом шлём
как приходит. Станции (radio.find) перебираются, пока одна не заиграет.

Управление голосом: «Джарвис» поверх музыки — терминал сам сбрасывает кольцо
(тишина = отклик) и пишет вопрос, сервер ставит плеер на паузу. Дальше — команда
(стоп / громче / тише / следующая) или обычный вопрос, после которого музыка
продолжается (resume). Пропадают те LEAD_S, что лежали в кольце.

Команды распознаются по словам до LLM, как умный дом в home.py: иначе home ответил
бы на «включи музыку» «Такого устройства нет.».

Что играть, ищет library.Library: «включи кино», «включи альбом сестра хаос», «включи плейлист
для бега», «включи рок»; «включи песню X» / «группу X» — сначала своё, не нашлось — YouTube.
Песни, заказанные по названию, запоминаются в избранное (favorites.py): «включи мои треки»,
«включи любимую музыку», «включи избранное».

  music:
    dir: ../music        # относительно prototype/ (рядом с config.yaml)
    dlna: auto           # DLNA-сервер с музыкой (library.py)
    gain: 1.0            # поверх выравнивания громкости; музыка «плотнее» речи и хрипит раньше
    max_gain: 1.4        # потолок «громче»
    radio:
      default: Радио Relax  # «включи радио» без названия (radio.py, stations.json)
"""

import random
import re
import subprocess
import threading
import time
from collections.abc import Callable, Iterator

import numpy as np

import youtube
from library import Track
from radio import Station
from youtube import Video

LEAD_S = 3.0          # сколько секунд звука держать в кольце терминала впереди
CHUNK_S = 0.1         # длина одного кадра TTS_AUDIO
# Треки разной громкости (поп громче речи на 10+ дБ) — к одному уровню, чуть ниже
# голоса Silero: на gain 1.0 среднее ~−28 дБ, пики ~−10 дБ полной шкалы.
LOUDNORM = "loudnorm=I=-24:TP=-3"
STEP = 10 ** (3 / 20)  # «громче»/«тише» — на 3 дБ
MIN_GAIN = 0.07          # 5 % от max_gain 1.4, ≈ −26 дБ от потолка
PREBUF_S = 2.0        # радио: столько накопить перед отправкой (и держать на паузе)
OPEN_TIMEOUT_S = 7.0  # станция не дала звука за это время — следующая (живые: ~1 с, cast.brg.ua: ~4 с)
MAX_TRIES = 5         # столько станций пробовать подряд
HOLD_S = 30 * 60       # на паузе дольше — выключить (поток держит ffmpeg и соединение)
HISTORY = 50          # столько сыгранных треков помнить для «предыдущей»
# Поток: переподключаться при обрыве, а зависший без данных 10 с — закрыть
STREAM_IN = ["-reconnect", "1", "-reconnect_streamed", "1", "-reconnect_delay_max", "5",
             "-rw_timeout", "10000000"]

_FILLER = re.compile(r"\b(?:джарвис|пожалуйста|а|ну|теперь|давай|можно|еще|чуть|немного|сделай)\b")
_MUSIC = r"(?:музыку|музычку|песню|трек|композицию)"
_ON = r"(?:включи|включай|поставь|запусти|вруби|сыграй)"
_PLAY = re.compile(rf"^{_ON}\s+(?:мне\s+)?(?:{_MUSIC}|что нибудь)$")
# «включи радио», «включи радио джаз», «включи хит fm», «включи радио рокс», «включи наше радио»
_RADIO = re.compile(rf"^(?:{_ON}\s+(?P<q>(?:.+\s)?радио(?:\s.+)?|.+\sfm)|(?P<q2>радио(?:\s.+)?))$")
# YouTube: «включи <что> на ютубе», «найди на ютубе <что>», «включи песню <что>»,
# «поставь группу кино», «включи что-нибудь из битлз» (без «на ютубе» — только с такими словами:
# «включи <имя>» остаётся умному дому)
_YOUTUBE = re.compile(r"^(?:(?:включи|включай|поставь|запусти|вруби|сыграй|найди)\s+)?"
                      r"(?:(?:(?:на|с|из|в)\s+)?youtube\s+(?P<a>.+)|(?P<b>.+?)\s+(?:на|с|из|в)\s+youtube)$")
_SONG = re.compile(rf"^{_ON}\s+(?:мне\s+)?(?P<kind>песню|песни|трек|клип|альбом|группу|музыку|что нибудь из)"
                   rf"\s+(?P<c>.+)$")
# в запросе оставить: «музыка для сна»; «что-нибудь из битлз» — песни, а не ролики о группе
_KIND = {"группу": "группа {}", "музыку": "музыка {}", "что нибудь из": "{} песни"}
# что искать в своей библиотеке (library.find hint) по слову перед названием
_HINT = {"песню": "title", "песни": "title", "трек": "title", "клип": "title", "альбом": "album",
         "группу": "artist", "что нибудь из": "artist"}
# «включи мои треки», «поставь любимую музыку», «включи мои любимые песни», «включи избранное»
_FAV_WHAT = r"(?:треки|трек|песни|песню|музыку|музычку|композиции|плейлист|подборку)"
_FAV = re.compile(rf"^{_ON}\s+(?:мне\s+)?(?:(?:мои|мою|мой|мое)\s+)?(?:любим\w*|избранн\w*)(?:\s+{_FAV_WHAT})?$"
                  rf"|^{_ON}\s+(?:мне\s+)?(?:мои|мою|мой)\s+{_FAV_WHAT}$"
                  rf"|^{_ON}\s+(?:мне\s+)?(?:плейлист|подборку)\s+(?:мои\s+)?(?:любим\w*|избранн\w*)"
                  rf"(?:\s+{_FAV_WHAT})?$")
# Избранное — только явно: «добавь в избранное», «добавь эту песню в любимые», «запомни эту песню»,
# «убери из избранного», «удали эту песню из избранного», «очисти избранное», «удали всё избранное»
_FAV_IT = r"(?:(?:эту|этот|это|ее|его|текущую|текущий)\s+)?(?:песню|трек|композицию|ролик|клип)?"
_FAV_LIST = r"(?:избранн\w*|любим\w*(?:\s+(?:песни|треки|музыку))?|мои\s+треки)"
_FAV_ADD = re.compile(rf"^(?:добавь|добавить|сохрани|занеси|запиши|положи)\s+{_FAV_IT}\s*(?:в|к)\s+{_FAV_LIST}$"
                      rf"|^(?:в\s+избранное|запомни\s+(?:эту|этот)\s+(?:песню|трек))$")
_FAV_DEL = re.compile(rf"^(?:убери|удали|вычеркни|выкинь)\s+{_FAV_IT}\s*из\s+{_FAV_LIST}$")
_FAV_CLEAR = re.compile(rf"^(?:очисти|очистить|сотри|почисти|обнули)\s+(?:все\s+)?{_FAV_LIST}$"
                        rf"|^(?:удали|убери|сотри)\s+(?:все|всё)\s+(?:из\s+)?{_FAV_LIST}$")
_PLAYLIST = re.compile(rf"^{_ON}\s+(?:мне\s+)?(?:плейлист|подборку)\s+(?P<q>.+)$")
# «включи кино», «поставь рок н ролл» — своя библиотека, если найдётся (иначе умный дом / LLM)
_BARE = re.compile(rf"^{_ON}\s+(?:мне\s+)?(?P<q>\S+(?:\s+\S+){{0,4}})$")
_STOP = re.compile(rf"^(?:выключи|выключай|останови|убери|выруби)\s+(?:{_MUSIC}|радио)$"
                   rf"|^(?:стоп\s+)?музыку\s+стоп$")
# только пока музыка играет: «стоп» без музыки — не команда. Реплика целиком из этих
# слов: «стоп», «стоп-стоп», «всё, стоп», «стоп музыка», «выключи её», «остановись»
_STOP_WORDS = {"стоп", "стой", "хватит", "достаточно", "выключи", "выключай", "выруби", "останови",
               "остановись", "замолчи", "тихо", "заткнись"}
# «пауза», «поставь на паузу», «поставь музыку на паузу», «приостанови» — с продолжением
_PAUSE = re.compile(rf"^(?:(?:поставь|поставить|включи|нажми|сделай)\s+)?(?:(?:{_MUSIC}|радио|ее|его)\s+)?на\s+паузу$"
                    r"|^пауз[аеу](?:\s+(?:музыки|радио|песни))?$|^(?:приостанови|приостановить|притормози)(?:\s+\w+)?$")
# пока на паузе: «продолжи», «играй дальше», «сними с паузы», «включи (музыку) обратно», «включи»
_RESUME = re.compile(rf"^(?:продолжи|продолжай|продолжить|возобнови)(?:\s+(?:играть|музыку|воспроизведение|радио|песню))?$"
                     rf"|^(?:играй|играть|сыграй|пой)\s+дальше$|^(?:сними|снять|убери)\s+(?:с\s+паузы|паузу)$"
                     rf"|^{_ON}(?:\s+(?:{_MUSIC}|ее|его))?(?:\s+(?:обратно|снова|опять|дальше))?$|^отомри$")
_STOP_EXTRA = {"музыка", "музыку", "радио", "ее", "это", "все", "всем"}
_NEXT = re.compile(rf"^(?:(?:включи|поставь|переключи)\s+)?(?:следующ\w*|другую|другой|дальше)(?:\s+{_MUSIC})?$"
                   rf"|^переключи(?:\s+{_MUSIC})?$")
# «предыдущий трек», «прошлую песню», «верни прошлую станцию», «назад», «вернись»
_PREV_OF = r"(?:песн\w*|трек\w*|композици\w*|станци\w*|музык\w*|радио)"
_PREV = re.compile(rf"^(?:(?:включи|поставь|переключи|верни|давай)\s+)?(?:(?:на\s+)?(?:предыдущ\w*|прошл\w*)"
                   rf"(?:\s+{_PREV_OF})?|назад)$|^(?:вернись|верни)(?:\s+назад)?$")
_LOUDER = re.compile(r"^(?:громче|погромче|прибавь|прибавь\s+(?:громкость|звук)|увеличь\s+громкость)(?:\s+музыку)?$")
_QUIETER = re.compile(r"^(?:тише|потише|убавь|убавь\s+(?:громкость|звук)|уменьши\s+громкость)(?:\s+музыку)?$")
# «громкость 70», «громкость на 100 процентов», «поставь громкость пятьдесят», «максимальная громкость»
_VOL = r"(?:громкость|звук)"
_LEVEL = re.compile(rf"^(?:(?:поставь|установи|выставь|включи)\s+)?(?:{_VOL}\s+(?:на\s+)?(?P<a>.+?)"
                    rf"|(?:на\s+)?(?P<b>.+?)\s+{_VOL})(?:\s+музыки)?$")
_MAX = re.compile(r"^(?:на\s+)?(?:максимум|максимальн\w*|полную)$")
_MIN = re.compile(r"^(?:на\s+)?(?:минимум|минимальн\w*)$")
_DEFAULT = re.compile(r"^(?:обычн\w*|по\s+умолчанию|нормальн\w*|как\s+было)$")
_UNITS = {"ноль": 0, "один": 1, "одна": 1, "два": 2, "две": 2, "три": 3, "четыре": 4, "пять": 5,
          "шесть": 6, "семь": 7, "восемь": 8, "девять": 9, "десять": 10, "одиннадцать": 11,
          "двенадцать": 12, "тринадцать": 13, "четырнадцать": 14, "пятнадцать": 15,
          "шестнадцать": 16, "семнадцать": 17, "восемнадцать": 18, "девятнадцать": 19}
_TENS = {"двадцать": 20, "тридцать": 30, "сорок": 40, "пятьдесят": 50, "шестьдесят": 60,
         "семьдесят": 70, "восемьдесят": 80, "девяносто": 90, "сто": 100}


def _percent(words: str) -> int | None:
    """«70», «семьдесят пять процентов», «сто» → 0..100; иначе None."""
    w = re.sub(r"\s*(?:процент\w*|%)$", "", words).split()
    if len(w) == 1 and w[0].isdigit():
        n = int(w[0])
    elif len(w) == 1 and (w[0] in _UNITS or w[0] in _TENS):
        n = _UNITS.get(w[0], _TENS.get(w[0]))
    elif len(w) == 2 and w[0] in _TENS and w[0] != "сто" and 1 <= _UNITS.get(w[1], 0) <= 9:
        n = _TENS[w[0]] + _UNITS[w[1]]            # «семьдесят пять»
    else:
        return None
    return n if n <= 100 else None


def _level(t: str) -> float | str | None:
    """Абсолютная громкость: доля 0..1 от потолка, 'default' или None."""
    m = _LEVEL.match(t)
    what = (m.group("a") or m.group("b")) if m else t
    if _MAX.match(what):
        return 1.0
    if _MIN.match(what):
        return 0.0
    if _DEFAULT.match(what):
        return "default"
    if m:
        p = _percent(what)
        if p is not None:
            return p / 100
    return None


def _norm(text: str) -> str:
    t = text.lower().replace("ё", "е")
    t = re.sub(r"[^\w\s%]", " ", t)
    t = re.sub(r"\b(?:эф\s*эм|фм|fm)\b", "fm", t)   # STT пишет «ФМ», «эф эм»
    t = re.sub(r"\b(?:ю\s*т[уюy]б|youtube|you\s+tube)\w*", "youtube", t)
    return " ".join(_FILLER.sub(" ", t).split())


def command(text: str, playing: bool, held: bool = False) -> tuple[str, float | str | None] | None:
    """(команда, аргумент) или None — команда музыке в реплике целиком.

    Команды: play, favorites (избранное), fav_add / fav_remove (то, что играет), fav_clear, youtube (аргумент — запрос), radio (запрос станции, '' = по умолчанию),
    library (dict: q — что искать, hint — library.find, strict, youtube — запрос, если в
    библиотеке нет; None — тогда это не музыка), stop, pause, resume (held — на паузе), next, prev, louder, quieter, volume (доля
    0..1 от потолка громкости или 'default').
    Пока музыка не играет, распознаются только «включи музыку/радио/…» и «выключи
    музыку»: «тише» и «дальше» без музыки — обычные реплики для LLM.
    """
    t = _norm(text)
    if held and _RESUME.match(t):           # «включи музыку» на паузе — продолжить, а не заново
        return "resume", None
    if playing and _PAUSE.match(t):        # раньше «поставь …»: «поставь музыку на паузу» — не песня
        return "pause", None
    if _FAV_CLEAR.match(t):
        return "fav_clear", None
    if _FAV_ADD.match(t):
        return "fav_add", None
    if _FAV_DEL.match(t):
        return "fav_remove", None
    if _FAV.match(t):
        return "favorites", None
    if _PLAY.match(t):
        return "play", None
    m = _YOUTUBE.match(t)
    if m:
        return "youtube", m.group("a") or m.group("b")
    m = _PLAYLIST.match(t)
    if m:
        return "library", {"q": m.group("q"), "hint": "playlist", "strict": False, "youtube": None,
                           "song": False}
    m = _SONG.match(t)
    if m and "радио" not in t.split():
        kind = m.group("kind")
        # «музыку для сна» — скорее настроение, чем название: своё — только при точном совпадении
        return "library", {"q": m.group("c"), "hint": _HINT.get(kind), "strict": kind == "музыку",
                           "youtube": _KIND.get(kind, "{}").format(m.group("c")),
                           "song": kind in ("песню", "трек", "клип")}   # с ютуба — в избранное
    m = _RADIO.match(t)
    if m:
        q = m.group("q") or m.group("q2")         # «радио» в названии оставляем: radio.find решит
        return "radio", "" if q == "радио" else q
    if _STOP.match(t):
        return "stop", None
    if playing:
        words = set(t.split())
        if words & _STOP_WORDS and words <= _STOP_WORDS | _STOP_EXTRA:
            return "stop", None
        if _NEXT.match(t):
            return "next", None
        if _PREV.match(t):
            return "prev", None
        if _LOUDER.match(t):
            return "louder", None
        if _QUIETER.match(t):
            return "quieter", None
        level = _level(t)
        if level is not None:
            return "volume", level
    m = _BARE.match(t)
    if m:
        return "library", {"q": m.group("q"), "hint": None, "strict": True, "youtube": None, "song": False}
    return None


# Громкость голоса Джарвиса (с terminal-0.32): «говори тише», «голос громче», «громкость голоса 50»;
# без уточнения («тише», «громкость 70») — голос, только пока музыка не играет
_VOICE_ADV = r"(?:по)?(?:громче|тише)"
_VOICE = re.compile(rf"^(?:говори|разговаривай|отвечай)\s+{_VOICE_ADV}$|^{_VOICE_ADV}\s+говори$"
                    rf"|^(?:сделай\s+)?(?:свой\s+|твой\s+)?голос\s+{_VOICE_ADV}$")
_VOICE_WORD = re.compile(r"\s*\bголос\w*")
VOICE_MIN = 5                      # % — как VOICE_MIN в firmware/terminal/config.h


def voice_command(text: str, playing: bool, now: int) -> tuple[int | None, str] | None:
    """(новая громкость голоса в %, что сказать) или None — не про голос.
    now — текущая громкость голоса терминала (из HELLO)."""
    t = _norm(text)
    if _VOICE.match(t):
        louder = "громче" in t
    elif "голос" in t:             # «громкость голоса 50», «голос на максимум»
        level = _level(_VOICE_WORD.sub("", t).strip())
        if level is None:
            return None
        return _voice_level(level, now)
    elif playing or "музык" in t or "радио" in t:
        return None
    elif _LOUDER.match(t) or _QUIETER.match(t):
        louder = bool(_LOUDER.match(t))
    else:
        level = _level(t)
        return None if level is None else _voice_level(level, now)
    pct = min(100, max(VOICE_MIN, round(now * STEP if louder else now / STEP)))
    if pct == now:
        return None, "Громче нельзя." if louder else "Тише нельзя."
    return pct, "Говорю громче." if louder else "Говорю тише."


def _voice_level(level: float | str, now: int) -> tuple[int | None, str]:
    pct = 100 if level == "default" else min(100, max(VOICE_MIN, round(100 * float(level))))
    return pct, f"Громкость голоса {pct} процентов."


class Music:
    """Плеер одного терминала. sink(PCM-байты) — отправка кадра. Играет, пока не остановят;
    on_end() — радио замолчало само (ни одна станция больше не открывается)."""

    def __init__(self, cfg: dict, rate: int, sink: Callable[[bytes], None],
                 on_end: Callable[[], None] = lambda: None):
        self.default_gain = self.gain = float(cfg.get("gain", 1.0))
        self.voice: int | None = None                 # громкость голоса терминала, % (None — прошивка без неё)
        self.max_gain = float(cfg.get("max_gain", 1.4))
        self.radio_default = cfg.get("radio", {}).get("default", "")
        self.rate = rate
        self._sink, self._on_end = sink, on_end
        self._stop = threading.Event()
        self._run_ev = threading.Event()              # снят = пауза
        self._skip = False
        self._back = False                            # с _skip: не следующий, а предыдущий
        self.held = False                             # пауза по просьбе («пауза»), не на время вопроса
        self._hold_timer: threading.Timer | None = None
        self._flushed = False                        # терминал сбросил кольцо: запас с нуля
        self._thread: threading.Thread | None = None
        self._proc: subprocess.Popen | None = None
        self.current: Track | Video | None = None    # что играет: песня библиотеки или ролик (не радио)
        # Замер слова поверх музыки: сколько музыки отыграно и срабатываний на ней
        self.music_s = 0.0
        self.wakes_real = self.wakes_false = 0

    def wake_stats(self, real: bool) -> str:
        """Учесть «Джарвис» поверх музыки (real — после него что-то сказали) → строка для лога."""
        if real:
            self.wakes_real += 1
        else:
            self.wakes_false += 1
        mins = self.music_s / 60
        rate = f", {self.wakes_false / mins:.2f}/мин" if mins >= 1 else ""
        return (f"слово поверх музыки: {'верное' if real else 'ЛОЖНОЕ'} — всего ложных {self.wakes_false}"
                f"{rate}, верных {self.wakes_real}, музыки {mins:.1f} мин")

    @property
    def playing(self) -> bool:
        """Плейлист запущен (в том числе на паузе)."""
        return self._thread is not None and self._thread.is_alive()

    def play_tracks(self, tracks: list[Track], loop: bool):
        """Треки библиотеки (файлы или ссылки DLNA): loop — вперемешку по кругу, иначе один раз
        по порядку. Стартует на паузе, как радио: отправку запускает resume() после «Включаю …»."""
        self.stop()
        self._stop.clear()
        self._run_ev.clear()
        self._thread = threading.Thread(target=self._run_tracks, args=(self._library(tracks, loop),),
                                        daemon=True)
        self._thread.start()

    def play_mixed(self, items: list[Track | Video]):
        """Песни библиотеки и ролики вперемешку по кругу (избранное). Стартует на паузе;
        ссылку на ролик берёт перед ним, недоступные пропускает."""
        self.stop()
        self._stop.clear()
        self._run_ev.clear()
        self._thread = threading.Thread(target=self._run_tracks, args=(self._mixed(items),), daemon=True)
        self._thread.start()

    def play_youtube(self, videos: list[Video]) -> Video | None:
        """Первый воспроизводимый ролик (до MAX_TRIES), за ним остальные по порядку.
        Стартует на паузе, как радио: отправку запускает resume() после «Включаю …»."""
        self.stop()
        self._stop.clear()
        self._run_ev.clear()
        for i, v in enumerate(videos[:MAX_TRIES]):
            url = youtube.audio_url(v)
            if url:
                self._thread = threading.Thread(target=self._run_tracks,
                                                args=(self._videos(videos[i:], url),), daemon=True)
                self._thread.start()
                return v
            print(f"  🎵 недоступен: {v.title}")
        return None

    def play_radio(self, stations: list[Station]) -> Station | None:
        """Открыть первую станцию, что даст звук (до MAX_TRIES). Плеер стартует на паузе —
        копит буфер, пока звучит «Включаю …»; отправку запускает resume()."""
        self.stop()
        self._stop.clear()
        self._run_ev.clear()
        for i, st in enumerate(stations[:MAX_TRIES]):
            first = self._open(st)
            if first is not None:
                self._thread = threading.Thread(target=self._run_radio, args=(stations, i, first),
                                                daemon=True)
                self._thread.start()
                return st
        return None

    def pause(self):
        """Не слать кадры (терминал пишет вопрос; своё кольцо он уже сбросил)."""
        self._run_ev.clear()

    def resume(self):
        """Продолжить после паузы. Кольцо терминала пусто — запас набирается заново."""
        self._flushed = True
        self._run_ev.set()

    def hold(self):
        """«Пауза»: стоять (кадры не идут) до release() — или HOLD_S, потом выключить."""
        self._run_ev.clear()
        self.held = True
        if self._hold_timer:
            self._hold_timer.cancel()
        self._hold_timer = threading.Timer(HOLD_S, self._hold_expired)
        self._hold_timer.daemon = True
        self._hold_timer.start()

    def release(self):
        """Снять с паузы (играть начнёт resume())."""
        self.held = False
        if self._hold_timer:
            self._hold_timer.cancel()
            self._hold_timer = None

    def _hold_expired(self):
        if self.held:
            print(f"  🎵 на паузе {HOLD_S // 60} мин — выключаю")
            self.stop()

    def next(self):
        """Следующий трек / станция (сразу после resume)."""
        self._back = False
        self._skip = True
        proc = self._proc
        if proc:
            proc.kill()

    def previous(self):
        """Предыдущий трек (тот, что играл перед этим, и при перемешивании) / станция.
        На первом треке — он же сначала."""
        self._back = True
        self._skip = True
        proc = self._proc
        if proc:
            proc.kill()

    def louder(self) -> bool:
        if self.gain >= self.max_gain - 1e-6:
            return False
        self.gain = min(self.max_gain, self.gain * STEP)
        return True

    def quieter(self) -> bool:
        if self.gain <= MIN_GAIN + 1e-6:
            return False
        self.gain = max(MIN_GAIN, self.gain / STEP)
        return True

    def set_level(self, level: float | str):
        """Абсолютная громкость: доля 0..1 от max_gain (100% = потолок) или 'default'."""
        g = self.default_gain if level == "default" else self.max_gain * float(level)
        self.gain = min(self.max_gain, max(MIN_GAIN, g))

    @property
    def percent(self) -> int:
        return round(100 * self.gain / self.max_gain)

    def stop(self):
        """Остановить и дождаться потока; после возврата кадров музыки больше не будет."""
        self._stop.set()
        self._run_ev.set()                            # разбудить с паузы
        proc = self._proc
        if proc:
            proc.kill()
        if self._thread and self._thread is not threading.current_thread():
            self._thread.join(timeout=5)
        self._thread = None
        self.current = None
        self.release()

    def _send(self, data: bytes):
        chunk = int(self.rate * CHUNK_S) * 2          # большой буфер — кадрами обычного размера
        end = len(data) & ~1
        for i in range(0, end, chunk):
            a = np.frombuffer(data[i:min(i + chunk, end)], dtype=np.int16).astype(np.float32) * self.gain
            self._sink(np.clip(a, -32768, 32767).astype(np.int16).tobytes())
            self.music_s += len(a) / self.rate

    def _open(self, st: Station) -> bytes | None:
        """Запустить ffmpeg на станцию (зеркала по очереди) и дождаться первого звука.
        None — не открылась."""
        for url in st.urls:
            if self._stop.is_set():
                return None
            proc = subprocess.Popen(
                ["ffmpeg", "-v", "error", *STREAM_IN, "-i", url, "-af", LOUDNORM,
                 "-f", "s16le", "-ac", "1", "-ar", str(self.rate), "-"],
                stdout=subprocess.PIPE, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            self._proc = proc                         # stop() убьёт и открывающийся
            got: list[bytes] = []
            reader = threading.Thread(target=lambda: got.append(proc.stdout.read(4800)), daemon=True)
            reader.start()
            reader.join(OPEN_TIMEOUT_S)
            if got and got[0] and not self._stop.is_set():
                print(f"  📻 {st.name}  {url}")
                return got[0]
            proc.kill()
            proc.wait()
            self._proc = None
            print(f"  📻 не открылась: {st.name}  {url}")
        return None

    def _run_radio(self, stations: list[Station], i: int, first: bytes):
        chunk = int(self.rate * CHUNK_S) * 2
        prebuf = int(self.rate * PREBUF_S) * 2
        buf, need, fails, played = bytearray(first), True, 0, 0.0
        same = False                                  # оборвалась после долгой игры — ту же ещё раз
        back = False                                  # «предыдущая»: по списку назад
        while not self._stop.is_set():
            proc = self._proc
            if proc is None:                          # оборвалась / «следующая» — дальше по списку
                if fails >= MAX_TRIES:
                    print("  📻 ни одна станция не отвечает")
                    self._on_end()
                    break
                if not same:
                    i = (i + (-1 if back else 1)) % len(stations)
                same = False
                first = self._open(stations[i])
                if first is None:
                    fails += 1
                    continue
                buf, need, played = bytearray(first), True, 0.0
                continue
            data = proc.stdout.read(chunk)
            if not data or self._skip:
                if not self._skip and played < 30:   # заиграла и тут же умерла — это сбой
                    fails += 1
                same = not self._skip and played >= 30   # просто оборвалась — переподключиться
                back = self._skip and self._back
                self._skip = self._back = False
                proc.kill()
                proc.wait()
                self._proc = None
                continue
            played += len(data) / 2 / self.rate
            if played >= 30:
                fails = 0
            buf += data
            if not self._run_ev.is_set():             # пауза: живой эфир не ждёт — держим хвост
                del buf[:max(0, len(buf) - prebuf)]
                need = True
                continue
            if self._flushed:
                self._flushed = False
                need = True
            if need and len(buf) < prebuf:            # копим запас против сбоев Wi-Fi
                continue
            need = False
            self._send(bytes(buf))
            buf.clear()
        proc = self._proc
        if proc:
            proc.kill()
            proc.wait()
            self._proc = None

    def _run_tracks(self, items: Iterator[tuple[str, list[str]]]):
        """Треки подряд (файлы или ролики): items — (название, вход ffmpeg)."""
        chunk = int(self.rate * CHUNK_S) * 2          # байт PCM 16 бит моно на кадр
        t0, sent = time.monotonic(), 0.0              # sent — секунд звука отправлено
        # Сыгранное (название, вход ffmpeg, current) — для «предыдущей»; pos — что играет.
        # После «назад» «дальше» идёт снова по истории, потом — новые из items.
        played: list[tuple[str, list[str], Track | Video | None]] = []
        pos = -1
        while not self._stop.is_set():
            if self._skip and self._back:
                pos = max(-1, pos - 2)                # на первом треке — он же сначала
            self._skip = self._back = False
            if pos + 1 < len(played):
                pos += 1
                label, source, self.current = played[pos]
            else:
                nxt = next(items, None)
                if nxt is None:
                    break
                label, source = nxt
                played.append((label, source, self.current))
                del played[:max(0, len(played) - HISTORY)]
                pos = len(played) - 1
            print(f"  🎵 {label}")
            self._proc = subprocess.Popen(
                ["ffmpeg", "-v", "error", *source, "-af", LOUDNORM,
                 "-f", "s16le", "-ac", "1", "-ar", str(self.rate), "-"],
                stdout=subprocess.PIPE, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                while not self._stop.is_set() and not self._skip:
                    if not self._run_ev.is_set():
                        self._run_ev.wait()           # пауза: ffmpeg ждёт на полном pipe
                        continue
                    if self._flushed:                 # после паузы терминал пуст
                        self._flushed = False
                        t0 = time.monotonic() - sent
                    data = self._proc.stdout.read(chunk)
                    if not data:
                        break
                    # не убегать вперёд терминала больше чем на LEAD_S
                    ahead = sent - (time.monotonic() - t0)
                    if ahead > LEAD_S:
                        self._stop.wait(ahead - LEAD_S)
                    if self._stop.is_set() or not self._run_ev.is_set():
                        continue                      # кадр отброшен: пауза/стоп во время ожидания
                    self._send(data)
                    sent += len(data) / 2 / self.rate
            finally:
                self._proc.kill()
                self._proc.wait()
                self._proc = None
        if not self._stop.is_set():
            # список кончился (YouTube): дать терминалу доиграть запас — и «конец»
            if not self._stop.wait(max(0.0, sent - (time.monotonic() - t0))):
                print("  🎵 список кончился")
                self._on_end()

    def _library(self, tracks: list[Track], loop: bool) -> Iterator[tuple[str, list[str]]]:
        while True:
            for t in random.sample(tracks, len(tracks)) if loop else tracks:
                self.current = t
                # DLNA отдаёт по HTTP: обрыв Wi-Fi/сервера — переподключиться, как к радио
                yield t.label, [*STREAM_IN, "-i", t.url] if t.url.startswith("http") else ["-i", t.url]
            if not loop:
                return

    def _mixed(self, items: list[Track | Video]) -> Iterator[tuple[str, list[str]]]:
        while True:
            played = False
            for it in random.sample(items, len(items)):
                if isinstance(it, Video):
                    url = youtube.audio_url(it)
                    if not url:
                        print(f"  🎵 недоступен: {it.title}")
                        continue
                    self.current = it
                    yield it.title, [*STREAM_IN, "-i", url]
                else:
                    yield from self._library([it], loop=False)
                played = True
            if not played:                            # ни один ролик не открылся — не крутиться впустую
                return

    def _videos(self, videos: list[Video], url: str | None) -> Iterator[tuple[str, list[str]]]:
        """Первый ролик — с уже полученной ссылкой; следующие — ссылку перед каждым
        (~2 с, их прикрывает запас в кольце терминала)."""
        for v in videos:
            if url is None:
                url = youtube.audio_url(v)
            if url:
                self.current = v
                yield v.title, [*STREAM_IN, "-i", url]
            url = None
