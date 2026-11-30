"""Избранное: только по явной команде, пока песня играет (music.command):
«добавь в избранное» / «добавь эту песню в избранное» — песня библиотеки или ролик YouTube;
«убери из избранного» — её же прочь; «очисти избранное» — всё прочь.
«Включи мои треки», «включи любимую музыку», «включи избранное» — всё это вперемешку по кругу.

Хранится в JSON рядом с config.yaml. Песни библиотеки запоминаем по «исполнитель — название»,
а не по ссылке: ссылки DLNA меняются, когда сервер пересобирает базу. Ролики — по id.

  music:
    favorites: favorites.json   # относительно prototype/
"""

import json
import threading
import time
from pathlib import Path

from library import Library, Track, key
from youtube import Video


class Favorites:
    """Общее для всех терминалов, потокобезопасно."""

    def __init__(self, cfg: dict):
        base = Path(__file__).parent.parent / "prototype"   # пути конфига — от prototype/
        self.path = (base / cfg.get("favorites", "favorites.json")).resolve()
        self._lock = threading.Lock()
        try:
            self._items: list[dict] = json.loads(self.path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            self._items = []
        except (OSError, ValueError) as e:
            print(f"  ⭐ избранное не читается ({e}) — начинаю с пустого")
            self._items = []

    def __len__(self) -> int:
        return len(self._items)

    def add_track(self, t: Track):
        self._add({"artist": t.artist, "title": t.title, "url": t.url}, ("track", key(t.label)))

    def add_video(self, v: Video):
        self._add({"youtube": v.id, "title": v.title, "duration": v.duration}, ("youtube", v.id))

    def add(self, it: Track | Video) -> bool:
        """В избранное; False — уже было там (тогда только поднято наверх)."""
        had = self.has(it)
        if isinstance(it, Video):
            self.add_video(it)
        else:
            self.add_track(it)
        return not had

    def has(self, it: Track | Video) -> bool:
        ident = self._ident_of(it)
        with self._lock:
            return any(self._ident(x) == ident for x in self._items)

    def remove(self, it: Track | Video) -> bool:
        """Убрать; False — его там не было."""
        ident = self._ident_of(it)
        with self._lock:
            kept = [x for x in self._items if self._ident(x) != ident]
            if len(kept) == len(self._items):
                return False
            self._items = kept
            self._save()
        print(f"  ⭐ убрано из избранного: {it.title} (осталось {len(self._items)})")
        return True

    def clear(self) -> int:
        """Очистить; возвращает, сколько было."""
        with self._lock:
            n = len(self._items)
            self._items = []
            self._save()
        print(f"  ⭐ избранное очищено ({n} шт.)")
        return n

    def items(self, library: Library) -> list[Track | Video]:
        """Что играть: песни, которые есть в библиотеке сейчас, и ролики."""
        by_name = {key(t.label): t for t in library.tracks()}
        by_url = {t.url: t for t in library.tracks()}
        out: list[Track | Video] = []
        with self._lock:
            for it in self._items:
                if "youtube" in it:
                    out.append(Video(it["youtube"], it["title"], it.get("duration", 0)))
                else:
                    label = f"{it['artist']} — {it['title']}" if it["artist"] else it["title"]
                    t = by_name.get(key(label)) or by_url.get(it.get("url"))
                    if t:
                        out.append(t)
        return out

    def _add(self, item: dict, ident: tuple[str, str]):
        with self._lock:
            # уже есть — не дублировать, но поднять наверх: свежий заказ
            self._items = [it for it in self._items if self._ident(it) != ident]
            self._items.append({**item, "added": time.strftime("%Y-%m-%d %H:%M")})
            if not self._save():
                return
        print(f"  ⭐ в избранное: {item['title']} (всего {len(self._items)})")

    def _save(self) -> bool:
        """Записать на диск (под self._lock)."""
        try:
            tmp = self.path.with_suffix(".tmp")
            tmp.write_text(json.dumps(self._items, ensure_ascii=False, indent=1), encoding="utf-8")
            tmp.replace(self.path)
            return True
        except OSError as e:
            print(f"  ⭐ избранное не сохранилось: {e}")
            return False

    @staticmethod
    def _ident_of(it: Track | Video) -> tuple[str, str]:
        return ("youtube", it.id) if isinstance(it, Video) else ("track", key(it.label))

    @staticmethod
    def _ident(it: dict) -> tuple[str, str]:
        if "youtube" in it:
            return "youtube", it["youtube"]
        return "track", key(f"{it['artist']} — {it['title']}" if it["artist"] else it["title"])
