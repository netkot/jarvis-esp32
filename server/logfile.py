"""Лог сервера в файл: всё, что идёт в консоль (stdout и stderr, в том числе трейсбеки),
дублируется в logs/server-ГГГГ-ММ-ДД.log с временем в начале каждой строки.
Новый файл — с началом новых суток; старые не удаляются (за день — десятки КБ).

  server:
    log_dir: ../server/logs   # относительно prototype/; off — не писать
"""

import sys
import threading
import time
from pathlib import Path


class DailyLog:
    def __init__(self, folder: Path):
        self.dir = folder
        self.dir.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self._day = ""
        self._f = None
        self._bol = True                  # следующая запись — с начала строки

    def write(self, s: str):
        with self._lock:
            day = time.strftime("%Y-%m-%d")
            if day != self._day:
                if self._f:
                    self._f.close()
                self._f = open(self.dir / f"server-{day}.log", "a", encoding="utf-8")
                self._day = day
            stamp = time.strftime("%H:%M:%S ")
            for part in s.splitlines(keepends=True):
                if self._bol and part.strip():
                    self._f.write(stamp)
                self._f.write(part)
                self._bol = part.endswith("\n")
            self._f.flush()               # сервер убивают Ctrl+C / os._exit — буфер не ждёт


class _Tee:
    """Поток консоли, который заодно пишет в DailyLog. Остальное (encoding, fileno) — от консоли."""

    def __init__(self, stream, log: DailyLog):
        self._stream, self._log = stream, log

    def write(self, s: str) -> int:
        n = self._stream.write(s)
        try:
            self._log.write(s)
        except OSError:
            pass                          # диск/файл недоступен — консоль важнее
        return n

    def flush(self):
        self._stream.flush()

    def __getattr__(self, name):
        return getattr(self._stream, name)


def install(folder: Path) -> Path:
    """Дублировать stdout и stderr в файлы папки folder. Возвращает папку."""
    log = DailyLog(folder)
    sys.stdout = _Tee(sys.stdout, log)
    sys.stderr = _Tee(sys.stderr, log)
    return log.dir
