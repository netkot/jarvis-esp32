"""YouTube через yt-dlp: поиск по запросу и прямая ссылка на звук для ffmpeg.

search() — ~2 с (yt-dlp, «ytsearch»), audio_url() — ~2 с на ролик. ffmpeg читает
ссылку сам, с переподключением: чтение в темпе воспроизведения и паузы на вопрос
соединение переживает (проверено). Ссылки живут несколько часов — берём перед
каждым роликом. yt-dlp должен быть в PATH (pip install yt-dlp), его стоит
обновлять: YouTube регулярно ломает старые версии.
"""

import os
import re
import subprocess
from dataclasses import dataclass

RESULTS = 8
MIN_S, MAX_S = 60, 3 * 3600   # без шортсов и без прямых эфиров (у них нет длительности)


@dataclass
class Video:
    id: str
    title: str
    duration: int


def _ytdlp(*args: str, timeout: float = 20) -> str:
    # без PYTHONIOENCODING yt-dlp пишет в pipe в кодировке консоли — кириллица теряется
    env = {**os.environ, "PYTHONIOENCODING": "utf-8"}
    r = subprocess.run(["yt-dlp", "-q", "--no-warnings", "--encoding", "utf-8", *args],
                       capture_output=True, timeout=timeout, encoding="utf-8", errors="replace", env=env)
    return r.stdout


def search(query: str) -> list[Video]:
    """Ролики по запросу, как их отдаёт поиск YouTube; [] — ничего или yt-dlp не работает."""
    try:
        out = _ytdlp("--flat-playlist", "--print", "%(id)s\t%(duration)s\t%(title)s",
                     f"ytsearch{RESULTS + 4}:{query}")
    except (OSError, subprocess.TimeoutExpired):
        return []
    videos = []
    for line in out.splitlines():
        vid, dur, title = (line.split("\t", 2) + ["", ""])[:3]
        try:
            d = int(float(dur))
        except ValueError:
            continue                                   # «NA» — прямой эфир
        if MIN_S <= d <= MAX_S:
            videos.append(Video(vid, title.strip(), d))
    return videos[:RESULTS]


def audio_url(video: Video) -> str | None:
    """Прямая ссылка на лучшую аудиодорожку; None — ролик недоступен."""
    try:
        url = _ytdlp("-f", "bestaudio/best", "-g", f"https://www.youtube.com/watch?v={video.id}").strip()
    except (OSError, subprocess.TimeoutExpired):
        return None
    return url.splitlines()[0] if url.startswith("http") else None


def spoken(title: str) -> str:
    """Название для озвучки: без «(Official Video)», «[HD]», «| канал»; с латиницей — пусто
    (Silero её не читает)."""
    t = re.sub(r"\([^)]*\)|\[[^\]]*\]|【[^】]*】", " ", title)
    t = re.split(r"\s[|/]\s|#", t)[0]
    t = re.sub(r"\s+[-–—]\s+", ", ", t)
    t = re.sub(r"@\S+", " ", t)                       # @канал
    t = re.sub(r"[^\w\s,.!?:-]", " ", t)              # эмодзи, кавычки, невидимые символы
    t = " ".join(t.split()).strip(" ,.:-")
    if not t or re.search(r"[A-Za-z]", t) or len(t) > 70:
        return ""
    return t
