"""Музыкальная библиотека: каталог треков с DLNA-сервера (или из локальной папки) и поиск голосом.

Источник — UPnP MediaServer в сети (встроенный MiniDLNA Keenetic): находим по SSDP, каталог
забираем целиком (~400 треков — два запроса Search) и ищем в нём сами. Поиск самого сервера
для кириллицы регистрозависим («кино» не находит «Кино»), а распознанная речь — кириллица
со склонениями и ошибками («дафт панк», «металлику»), поэтому сравнение нечёткое: названия
из тегов переводим латиница → кириллица тем же textnorm.translit, что читает Silero.
Нет сервера — те же теги из локальной music.dir (mutagen).

  music:
    dlna: auto           # auto — найти в сети; http://host:port/rootDesc.xml — этот; off — только папка
    dlna_refresh_s: 900  # перечитывать каталог не чаще

Плейлисты: с сервера (.m3u в медиапапке) и локальные .m3u из music.dir — сопоставляются с
треками сервера по «исполнитель — название» (MiniDLNA показывает не все плейлисты).
"""

import html
import random
import re
import socket
import sys
import threading
import time
import unicodedata
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from difflib import SequenceMatcher
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent.parent / "prototype"))
from textnorm import translit  # noqa: E402

EXTS = {".mp3", ".ogg", ".oga", ".opus", ".flac", ".wav", ".m4a", ".wma"}
NS = {"d": "urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/", "dc": "http://purl.org/dc/elements/1.1/",
      "upnp": "urn:schemas-upnp-org:metadata-1-0/upnp/"}
CD = "urn:schemas-upnp-org:service:ContentDirectory:1"
PAGE = 200
TIMEOUT_S = 8
# Порог совпадения: «включи <что-то>» без уточнения — строже (иначе это команда умному дому)
STRICT, LOOSE = 0.8, 0.75
# Приоритет при равном счёте: плейлист «для бега» важнее песни с таким названием
KIND_ORDER = ("playlist", "artist", "album", "genre", "title")
# Как жанры называют голосом → слово в теге (после translit)
GENRE_WORDS = {"электроника": "електроник", "электронная": "електроник", "электронную": "електроник",
               "саундтрек": "соундтрацк", "саундтреки": "соундтрацк", "металл": "метал",
               "русский": "руссиан", "русскую": "руссиан", "джаз": "джазз"}


@dataclass(frozen=True)
class Track:
    title: str
    artist: str
    album: str
    genre: str
    number: int
    url: str          # http://… (DLNA) или путь к файлу
    duration: float

    @property
    def label(self) -> str:
        return f"{self.artist} — {self.title}" if self.artist else self.title


@dataclass
class Match:
    kind: str          # playlist / artist / album / genre / title / all
    name: str          # как назвать в ответе
    tracks: list[Track]
    loop: bool         # вперемешку по кругу (исполнитель, жанр, сборник) или один раз по порядку
    score: float = 1.0


def key(s: str) -> str:
    """Ключ сравнения: без регистра и диакритики, латиница — кириллицей, без «the» и знаков."""
    s = unicodedata.normalize("NFKD", s.lower().replace("ё", "е"))
    s = "".join(c for c in s if not unicodedata.combining(c))
    s = re.sub(r"\bthe\b|&", " ", s)
    s = translit(s).replace("ё", "е")
    return " ".join(re.sub(r"[^\w]", " ", s).split())


def _score(q: str, k: str) -> float:
    if not q or not k:
        return 0.0
    if q == k:
        return 1.0
    r = SequenceMatcher(None, q, k).ratio()
    # «аквариум» ≈ «аквариума», «металлику» ≈ «металлика»: окончания падежей не штрафуем
    stem = lambda w: w[:-2] if len(w) > 5 else w[:-1] if len(w) > 3 else w
    qs, ks = [stem(w) for w in q.split()], [stem(w) for w in k.split()]
    if qs == ks:
        r = max(r, 0.95)
    elif ks[:len(qs)] == qs and len(q) >= 5:   # «ляписа» → «ляпис трубецкой», «элвиса» → «элвис пресли»
        r = max(r, 0.85)
    return r


# --- DLNA -------------------------------------------------------------------------------------

def _local_ips() -> list[str]:
    ips = {a[4][0] for a in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET)}
    try:                                   # адрес интерфейса с маршрутом по умолчанию
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.0.2.1", 9))
            ips.add(s.getsockname()[0])
    except OSError:
        pass
    return sorted(ip for ip in ips if not ip.startswith("127."))


def discover(timeout: float = 2.5) -> str | None:
    """URL описания первого MediaServer в сети. M-SEARCH шлём с каждого интерфейса: без
    IP_MULTICAST_IF Windows отправляет его не туда и отвечает только свой WMP Sharing."""
    msg = ("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\n"
           "ST: urn:schemas-upnp-org:device:MediaServer:1\r\n\r\n").encode()
    socks = []
    for ip in _local_ips():
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        try:
            s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)
            s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(ip))
            s.bind((ip, 0))
            s.sendto(msg, ("239.255.255.250", 1900))
            s.setblocking(False)
            socks.append(s)
        except OSError:
            s.close()
    found = []
    end = time.monotonic() + timeout
    try:
        while time.monotonic() < end and not found:
            for s in socks:
                try:
                    data, _ = s.recvfrom(65507)
                except (BlockingIOError, OSError):
                    continue
                m = re.search(rb"(?i)\r\nlocation:\s*(\S+)", data)
                if m and b"127.0.0.1" not in m.group(1):
                    found.append(m.group(1).decode())
            time.sleep(0.05)
    finally:
        for s in socks:
            s.close()
    return found[0] if found else None


class Dlna:
    """ContentDirectory одного сервера."""

    def __init__(self, location: str):
        xml = urllib.request.urlopen(location, timeout=TIMEOUT_S).read().decode("utf-8", "replace")
        self.name = (re.search(r"<friendlyName>([^<]*)", xml) or [None, location])[1]
        m = re.search(r"ContentDirectory.*?<controlURL>([^<]*)", xml, re.S)
        if not m:
            raise ValueError("нет ContentDirectory")
        self.control = urllib.parse.urljoin(location, m.group(1))

    def _soap(self, action: str, **args) -> tuple[ET.Element, int]:
        a = "".join(f"<{k}>{html.escape(str(v))}</{k}>" for k, v in args.items())
        body = ('<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
                's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>'
                f'<u:{action} xmlns:u="{CD}">{a}</u:{action}></s:Body></s:Envelope>')
        req = urllib.request.Request(self.control, body.encode(), {
            "Content-Type": 'text/xml; charset="utf-8"', "SOAPACTION": f'"{CD}#{action}"'})
        x = urllib.request.urlopen(req, timeout=TIMEOUT_S).read().decode("utf-8")
        res = re.search(r"<Result>(.*?)</Result>", x, re.S)
        total = re.search(r"<TotalMatches>(\d+)", x)
        return ET.fromstring(html.unescape(res.group(1)) if res else "<DIDL-Lite/>"), int(total.group(1) if total else 0)

    def _all(self, action: str, **args) -> list[ET.Element]:
        out, i = [], 0
        while True:
            r, total = self._soap(action, Filter="*", StartingIndex=i, RequestedCount=PAGE, SortCriteria="", **args)
            out += list(r)
            i += len(r)
            if not len(r) or i >= total:
                return out

    def tracks(self) -> list[Track]:
        items = self._all("Search", ContainerID="0", SearchCriteria='upnp:class derivedfrom "object.item.audioItem"')
        return [t for t in map(_track, items) if t]

    def playlists(self, by_url: dict[str, Track]) -> dict[str, list[Track]]:
        out = {}
        for c in self._all("Search", ContainerID="0",
                           SearchCriteria='upnp:class derivedfrom "object.container.playlistContainer"'):
            items = self._all("Browse", ObjectID=c.get("id"), BrowseFlag="BrowseDirectChildren")
            tr = [by_url[t.url] for t in map(_track, items) if t and t.url in by_url]
            if tr:
                out[c.findtext("dc:title", "", NS)] = tr
        return out


def _track(e: ET.Element) -> Track | None:
    res = e.find("d:res", NS)
    if res is None or not res.text:
        return None
    t = lambda k: (e.findtext(k, "", NS) or "").strip()
    dur = 0.0
    if res.get("duration"):
        h, m, s = res.get("duration").split(":")
        dur = int(h) * 3600 + int(m) * 60 + float(s)
    num = re.match(r"\d+", t("upnp:originalTrackNumber"))
    return Track(t("dc:title"), t("upnp:artist") or t("dc:creator"), t("upnp:album"), t("upnp:genre"),
                 int(num.group()) if num else 0, res.text.strip(), dur)


# --- локальная папка ---------------------------------------------------------------------------

def _local_tracks(root: Path) -> list[Track]:
    import mutagen
    out = []
    for p in sorted(root.rglob("*")):
        if p.suffix.lower() not in EXTS or any(s.startswith("_") for s in p.relative_to(root).parts[:-1]):
            continue
        try:
            f = mutagen.File(p, easy=True)
        except Exception:
            f = None
        g = lambda k: str((f.tags.get(k) or [""])[0]) if f is not None and f.tags else ""
        num = re.match(r"\d+", g("tracknumber"))
        out.append(Track(g("title") or p.stem, g("artist"), g("album"), g("genre"),
                         int(num.group()) if num else 0, str(p), f.info.length if f is not None else 0.0))
    return out


def _m3u(root: Path, tracks: list[Track]) -> dict[str, list[Track]]:
    """Локальные .m3u: строки путей — для локальных треков, #EXTINF «исполнитель — название» — для DLNA."""
    by_path = {t.url: t for t in tracks}
    by_name = {key(f"{t.artist} - {t.title}"): t for t in tracks}
    out = {}
    for pl in sorted(root.glob("*.m3u")):
        tr, title = [], None
        for line in pl.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("#EXTINF:"):
                title = line.split(",", 1)[1] if "," in line else None
            elif line and not line.startswith("#"):
                t = by_path.get(str(root / line)) or (by_name.get(key(title)) if title else None)
                if t:
                    tr.append(t)
                title = None
        if tr:
            out[pl.stem] = tr
    return out


# --- библиотека --------------------------------------------------------------------------------

class Library:
    """Каталог (DLNA или папка) и поиск. Общий для всех терминалов, потокобезопасен."""

    def __init__(self, cfg: dict):
        base = Path(__file__).parent.parent / "prototype"   # пути конфига — от prototype/
        self.dir = (base / cfg.get("dir", "../music")).resolve()
        self.dlna = str(cfg.get("dlna", "auto"))
        self.refresh_s = float(cfg.get("dlna_refresh_s", 900))
        self.source = "—"
        self._tracks: list[Track] = []
        self._playlists: dict[str, list[Track]] = {}
        self._loaded = 0.0
        self._lock = threading.Lock()
        self._location: str | None = None

    def load(self, force: bool = False):
        """Перечитать каталог, если устарел. Ошибка DLNA — локальная папка."""
        with self._lock:
            if not force and self._tracks and time.monotonic() - self._loaded < self.refresh_s:
                return
            t0 = time.monotonic()
            tracks, playlists = [], {}
            if self.dlna.lower() != "off":
                try:
                    self._location = self._location or (self.dlna if self.dlna.startswith("http") else discover())
                    if self._location:
                        srv = Dlna(self._location)
                        tracks = srv.tracks()
                        playlists = srv.playlists({t.url: t for t in tracks})
                        self.source = f"DLNA «{srv.name}»"
                except Exception as e:
                    print(f"  🎵 DLNA недоступен ({type(e).__name__}: {e}) — играю из папки")
                    self._location = None if not self.dlna.startswith("http") else self._location
                    tracks = []
            if not tracks:
                tracks = _local_tracks(self.dir) if self.dir.is_dir() else []
                playlists = {}
                self.source = f"папка {self.dir}"
            for name, tr in _m3u(self.dir, tracks).items() if self.dir.is_dir() else ():
                playlists.setdefault(name, tr)
            self._tracks, self._playlists, self._loaded = tracks, playlists, time.monotonic()
            print(f"  🎵 библиотека: {len(tracks)} треков, {len(playlists)} плейлистов — {self.source}"
                  f" [{(time.monotonic() - t0) * 1000:.0f}мс]")

    def tracks(self) -> list[Track]:
        self.load()
        return self._tracks

    def everything(self) -> Match | None:
        tr = self.tracks()
        return Match("all", "", tr, loop=True) if tr else None

    def find(self, query: str, hint: str | None = None, strict: bool = False) -> Match | None:
        """Лучшее совпадение запроса с плейлистом, исполнителем, альбомом, жанром или песней.
        hint — что назвали («artist», «album», «title», «playlist», «genre»): ему бонус."""
        tracks = self.tracks()
        q = key(query)
        if not q or not tracks:
            return None
        q = " ".join(GENRE_WORDS.get(w, w) for w in q.split()) if hint in (None, "genre") else q
        best: tuple[float, int, Match] | None = None

        def offer(kind: str, name: str, k: str, tr: list[Track], loop: bool):
            nonlocal best
            s = _score(q, k)
            # подсказка («альбом …») — только при выборе между кандидатами, порог — по самому совпадению
            rank = (s + (0.05 if kind == hint else 0), -KIND_ORDER.index(kind))
            if best is None or rank > best[:2]:
                best = (*rank, Match(kind, name, tr, loop, s))

        for name, tr in self._playlists.items():
            offer("playlist", name, key(name), tr, loop=False)
        artists, albums, genres = {}, {}, {}
        for t in tracks:
            if t.artist:
                artists.setdefault(t.artist, []).append(t)
            if t.album:                        # сборник — один альбом, хоть исполнители и разные
                albums.setdefault(t.album, []).append(t)
            g = key(t.genre)                   # «русский рок» целиком и «рок» — все жанры с этим словом
            for w in {g, *(w for w in g.split() if len(w) >= 3)} - {""}:
                genres.setdefault(w, []).append(t)
        for a, tr in artists.items():
            offer("artist", a, key(a), tr, loop=True)
        order = lambda tr: sorted(tr, key=lambda t: (t.number or 999, t.title))
        for al, tr in albums.items():
            shuffle = not any(t.number for t in tr)            # сборник без номеров — вперемешку
            offer("album", al, key(al), order(tr), loop=shuffle)
            for a in {t.artist for t in tr if t.artist}:       # «аквариум сестра хаос»
                offer("album", al, key(f"{a} {al}"), order(tr), loop=shuffle)
        for g, tr in genres.items():
            offer("genre", g, g, tr, loop=True)
        if hint in (None, "title"):
            for t in tracks:
                rest = [x for x in artists.get(t.artist, []) if x is not t]
                tr = [t, *random.sample(rest, len(rest))]     # песня, за ней остальное исполнителя
                offer("title", t.title, key(t.title), tr, loop=False)
                if t.artist:
                    offer("title", t.title, key(f"{t.artist} {t.title}"), tr, loop=False)
        if best is None or best[2].score < (STRICT if strict else LOOSE):
            return None
        return best[2]
