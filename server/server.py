"""Jarvis WebSocket-сервер (Этап B).

Принимает от терминала PCM-аудио реплики, прогоняет STT→LLM→TTS и стримит
ответный PCM обратно. Сквозной стриминг по предложениям сохранён: озвучка
начинается, как только LLM выдал первую фразу.

Одна STT-модель и TTS (Silero / конфиг Piper) — общие; история диалога — на каждый терминал.
Тяжёлая обработка идёт в потоке executor, кадры в сокет уходят через asyncio.Queue.

Запуск:  python server.py
Ctrl+C: выгрузить модель, закрыть процессы TTS, убить локальный Ollama и выйти,
не дожидаясь текущей реплики.
"""

import asyncio
import logging
import os
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np
import yaml
import websockets

# Переиспользуем модули прототипа (stt/llm) как есть
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "prototype"))
from stt import Stt          # noqa: E402
from llm import Llm, SentenceSplitter, kill_ollama, make_keeper  # noqa: E402

import logfile               # noqa: E402
import protocol as P         # noqa: E402
from ollama_boot import ensure_ollama  # noqa: E402
from tts_server import TtsFactory  # noqa: E402
from music import Music, command as music_command, voice_command  # noqa: E402
from favorites import Favorites  # noqa: E402
from library import Library, Match  # noqa: E402
import led  # noqa: E402
import battery  # noqa: E402
import skills  # noqa: E402
import ota  # noqa: E402
import timer  # noqa: E402
import radio  # noqa: E402
import youtube  # noqa: E402

CONFIG = os.path.join(os.path.dirname(__file__), "..", "prototype", "config.yaml")

OTA_POLL_S = 20   # как часто проверять, не пора ли простаивающему терминалу обновиться

# Свой пул, а не дефолтный asyncio: тот при выходе ждёт недоделанную реплику.
EXECUTOR = ThreadPoolExecutor(thread_name_prefix="turn")


class Engine:
    """Общие тяжёлые ресурсы: STT (одна модель, под локом), TTS и музыкальная библиотека."""

    def __init__(self, cfg: dict):
        self.cfg = cfg
        self.stt = Stt(cfg["stt"])
        self._stt_lock = threading.Lock()
        self.tts = TtsFactory(cfg["tts"])
        self.tts_rate = self.tts.tts_rate
        self.sessions: dict[str, Llm] = {}   # terminal_id → история диалога
        self.library = Library(cfg.get("music", {}))
        self.favorites = Favorites(cfg.get("music", {}))
        # каталог DLNA — заранее, в фоне: первое «включи кино» не ждёт сервер
        threading.Thread(target=self.library.load, daemon=True).start()

    def close(self):
        """Отпустить STT/TTS (CUDA и CPU-модели) и убить процессы TTS."""
        self.tts.close()
        self.stt = None
        self.sessions.clear()

    def transcribe(self, pcm: bytes) -> tuple[str, float]:
        audio = np.frombuffer(pcm, dtype=np.int16).astype(np.float32) / 32768.0
        with self._stt_lock:  # одна STT-модель — запросы терминалов сериализуем
            return self.stt.transcribe(audio)


def session_for(engine: Engine, terminal_id: str) -> Llm:
    """История диалога живёт по ID терминала, а не по соединению: перезагрузка
    платы или обрыв Wi-Fi не стирают разговор (до перезапуска сервера)."""
    llm = engine.sessions.get(terminal_id)
    if llm is None:
        llm = engine.sessions[terminal_id] = Llm(engine.cfg["llm"])
    return llm


async def handler(ws, engine: Engine):
    """Одно соединение = один терминал; история — по его terminal_id."""
    terminal_id = "unknown"
    fw = ""                               # версия прошивки из HELLO
    busy = False                          # реплика в обработке
    llm = None                            # сессия появляется с HELLO
    audio_buf = bytearray()
    bat: dict = {}                        # последний кадр BATTERY (пусто — терминал не шлёт)
    tmr: dict = {}                        # последний кадр TIMERS + at / rang_at (timer.py)
    send_q: asyncio.Queue = asyncio.Queue()
    loop = asyncio.get_running_loop()
    sender = asyncio.create_task(_sender(ws, send_q))

    def push(frame: bytes):
        """Потокобезопасно поставить кадр в очередь отправки."""
        try:
            loop.call_soon_threadsafe(send_q.put_nowait, frame)
        except RuntimeError:  # loop уже закрыт (выход сервера) — кадр некому слать
            pass

    def music_over():
        push(P.frame(P.TTS_END))
        push(P.jframe(P.STATE, {"state": "idle"}))

    player = Music(engine.cfg.get("music", {}), engine.tts_rate,
                   sink=lambda b: push(P.frame(P.TTS_AUDIO, b)), on_end=music_over)

    async def ota_watch():
        """Простаивающему терминалу со старой прошивкой — кадр OTA (он сам дождётся тишины)."""
        await asyncio.sleep(3)            # после HELLO: пусть отзвенит «подключился»
        while True:
            if fw and not busy and not audio_buf and not player.playing:
                offer = engine.ota.offer(terminal_id, fw)
                if offer:
                    print(f"  ⬆ '{terminal_id}': {fw} → {offer['version']}, обновляется")
                    push(P.jframe(P.OTA, offer))
            await asyncio.sleep(OTA_POLL_S)

    watcher = asyncio.create_task(ota_watch())
    try:
        async for message in ws:
            if not isinstance(message, (bytes, bytearray)):
                continue
            mtype, payload = P.parse(message)

            if mtype == P.HELLO:
                hello = P.parse_json(payload)
                terminal_id, fw = hello.get("terminal_id", "unknown"), hello.get("fw", "")
                resumed = terminal_id in engine.sessions
                llm = session_for(engine, terminal_id)
                turns = (len(llm.messages) - 1) // 2
                vol = hello.get("volume")         # терминал помнит громкость музыки между выключениями
                if isinstance(vol, int) and 0 <= vol <= 100:
                    player.set_level(vol / 100)
                voice = hello.get("voice")        # громкость голоса (с terminal-0.32)
                player.voice = voice if isinstance(voice, int) else None
                print(f"[+] терминал '{terminal_id}' ({fw or 'версия ?'}) подключён"
                      + (f" (продолжаем разговор, {turns} обм. в истории)" if resumed else "")
                      + (f", громкость музыки {player.percent}%" if isinstance(vol, int) else ""))
            elif mtype == P.BATTERY:
                bat.clear()
                bat.update(P.parse_json(payload))
            elif mtype == P.TIMERS:
                t = P.parse_json(payload)
                if t.get("ringing") and not tmr.get("ringing"):
                    print(f"  ⏰ '{terminal_id}': таймер звенит")
                    tmr["rang_at"] = time.monotonic()
                tmr.update(t, at=time.monotonic())
            elif mtype == P.AUDIO:
                if not audio_buf and player.playing:
                    player.pause()        # «Джарвис» поверх музыки: терминал уже пишет вопрос
                audio_buf += payload
            elif mtype == P.STOP:         # кнопка во время музыки (прошивка до terminal-0.6)
                if player.playing:
                    await loop.run_in_executor(EXECUTOR, player.stop)
                    print("  🎵 остановлено кнопкой")
                music_over()
            elif mtype == P.END:
                pcm = bytes(audio_buf)
                audio_buf = bytearray()
                if llm is None:           # терминал без HELLO
                    llm = session_for(engine, terminal_id)
                # тяжёлый конвейер — в отдельном потоке, чтобы не блокировать loop
                busy = True
                try:
                    await loop.run_in_executor(
                        EXECUTOR, _process_turn, engine, llm, pcm, push, player, bat, tmr
                    )
                finally:
                    busy = False
    except websockets.ConnectionClosed:
        pass
    finally:
        watcher.cancel()
        await loop.run_in_executor(EXECUTOR, player.stop)
        send_q.put_nowait(None)
        await sender
        print(f"[-] терминал '{terminal_id}' отключён")


async def _sender(ws, send_q: asyncio.Queue):
    while True:
        frame = await send_q.get()
        if frame is None:
            break
        try:
            await ws.send(frame)
        except websockets.ConnectionClosed:
            break


def _resume_music(engine: Engine, push, player: Music):
    """Музыка играет дальше после вопроса (терминал своё кольцо уже сбросил).
    На паузе («пауза») — стоит дальше: терминалу конец потока и покой."""
    if player.held:
        push(P.frame(P.TTS_END))
        push(P.jframe(P.STATE, {"state": "idle"}))
        return
    push(P.jframe(P.STATE, {"state": "music", "tts_rate": engine.tts_rate, "volume": player.percent}))
    player.resume()


def _music_turn(cmd: str, arg, engine: Engine, push, player: Music, playing: bool) -> str | None:
    """Выполнить команду музыке. Возвращает, что сказать, или None — сказать нечего
    (громкость, следующий трек: отклик — сама музыка, она сразу продолжается)."""
    if cmd == "radio":
        stations = radio.find(arg, player.radio_default)
        if not stations:                  # что играло — играет дальше (resume после ответа)
            return "Не нашёл такую станцию."
        st = player.play_radio(stations)      # стартует на паузе; resume — после ответа
        if not st:
            return "Радио не отвечает."
        name = radio.spoken(st)
        return f"Включаю {name}." if name else "Включаю радио."
    if cmd in ("youtube", "youtube_song"):
        videos = youtube.search(arg)
        if not videos:                    # что играло — играет дальше (resume после ответа)
            return "На ютубе ничего не нашёл."
        v = player.play_youtube(videos)   # стартует на паузе; resume — после ответа
        if not v:
            return "Ютуб не отвечает."
        name = youtube.spoken(v.title)
        return f"Включаю {name}." if name else "Включаю."
    if cmd == "say":
        return arg
    if cmd in ("fav_add", "fav_remove"):     # то, что играет; музыка дальше — после ответа
        it = player.current if player.playing else None
        if it is None:
            return "Сейчас не играет песня, нечего добавить." if cmd == "fav_add" else "Сейчас не играет песня."
        if cmd == "fav_add":
            return "Добавил в избранное." if engine.favorites.add(it) else "Эта песня уже в избранном."
        return "Убрал из избранного." if engine.favorites.remove(it) else "Этой песни нет в избранном."
    if cmd == "fav_clear":
        n = engine.favorites.clear()
        return "Очистил избранное." if n else "Избранное и так пустое."
    if cmd == "favorites":
        items = engine.favorites.items(engine.library)
        if not items:
            return ("В избранном пока пусто. Когда играет песня, скажи: добавь в избранное.")
        print(f"  ⭐ избранное: {len(items)} тр.")
        player.play_mixed(items)          # стартует на паузе; resume — после ответа
        return "Включаю твои треки."
    if cmd == "volume":
        player.set_level(arg)
        print(f"  🎵 громкость {player.percent}% (gain {player.gain:.2f})")
        _resume_music(engine, push, player)
        return None
    if cmd == "pause":
        if player.held:
            return "Музыка и так на паузе."
        player.hold()
        print("  🎵 пауза")
        return "Пауза."                   # после ответа _resume_music оставит её стоять
    if cmd == "resume":
        player.release()
        print("  🎵 продолжаю")
        _resume_music(engine, push, player)
        return None
    if cmd == "stop":
        player.stop()
        return "Выключил музыку." if playing else "Музыка не играет."
    if cmd in ("play", "library"):
        m: Match = arg if cmd == "library" else engine.library.everything()
        if m is None:
            return "Музыки нет: ни DLNA-сервера, ни файлов в папке."
        print(f"  🎵 {m.kind} «{m.name}»: {len(m.tracks)} тр. ({engine.library.source})")
        player.play_tracks(m.tracks, m.loop)   # стартует на паузе; resume — после ответа
        if m.kind == "title":
            first = m.tracks[0]
            return f"Включаю {first.artist}, {first.title}." if first.artist else f"Включаю {first.title}."
        return f"Включаю {m.name}." if m.kind in ("artist", "album", "playlist", "genre") else "Включаю."
    if cmd in ("next", "prev"):         # «дальше» / «назад» на паузе — играть; громкость — стоять
        player.release()
    if cmd == "next":
        player.next()
    elif cmd == "prev":
        player.previous()
    elif not (player.louder() if cmd == "louder" else player.quieter()):
        return "Громче нельзя." if cmd == "louder" else "Тише нельзя."
    else:
        print(f"  🎵 громкость {player.percent}% (gain {player.gain:.2f})")
    _resume_music(engine, push, player)
    return None


def _library_cmd(arg: dict, engine: Engine, llm: Llm) -> tuple[str | None, object]:
    """«включи X» → ('library', Match), ('youtube', запрос) или (None, None) — не музыка:
    устройство умного дома («включи свет») или в библиотеке такого нет (ответит home / LLM)."""
    home = getattr(llm, "home", None)
    if arg["strict"] and home and home.has(arg["q"]):
        return None, None
    t0 = time.time()
    m = engine.library.find(arg["q"], arg["hint"], strict=arg["strict"])
    print(f"  🎵 поиск «{arg['q']}» [{(time.time() - t0) * 1000:.0f}мс]: "
          + (f"{m.kind} «{m.name}» ({m.score:.2f})" if m else "нет"))
    if m:
        if m.kind == "genre":                 # «руссиан рок» из тегов — назовём, как сказали
            m.name = arg["q"]
        return "library", m
    if arg["youtube"]:
        return "youtube_song" if arg["song"] else "youtube", arg["youtube"]
    if arg["hint"] == "playlist":
        return "say", "Такого плейлиста нет."
    return None, None


def _process_turn(engine: Engine, llm: Llm, pcm: bytes, push, player: Music, bat: dict | None = None,
                  tmr: dict | None = None):
    """Блокирующий конвейер STT→LLM→TTS (выполняется в потоке executor)."""
    t_end = time.time()
    playing = player.playing   # с первого кадра вопроса плеер на паузе (handler)
    push(P.jframe(P.STATE, {"state": "thinking", "tts_rate": engine.tts_rate}))

    text, stt_dur = engine.transcribe(pcm)
    if playing:                           # пустая реплика после слова = ложное срабатывание
        print(f"  📊 {player.wake_stats(bool(text))}")
    if not text:
        if playing:                       # ничего не сказали (или слово сработало на музыку)
            _resume_music(engine, push, player)
        else:
            push(P.jframe(P.STATE, {"state": "idle"}))
        return
    print(f"  🗣️  [{stt_dur*1000:.0f}мс] {text}")
    push(P.jframe(P.TEXT, {"role": "user", "text": text}))

    # Справка, музыка и эффект ленты — по словам, без LLM (как умный дом в home.py)
    help_topic = skills.topic(text)
    bat_cmd = not help_topic and battery.command(text)
    timer_cmd = None if help_topic or bat_cmd or tmr is None else timer.command(text, tmr)
    if timer_cmd and "left" not in tmr:  # прошивка без таймера
        timer_cmd = None
    led_cmd = None if help_topic or bat_cmd or timer_cmd else led.command(text)
    voice_cmd = (None if help_topic or bat_cmd or led_cmd or player.voice is None
                 else voice_command(text, playing, player.voice))
    music_cmd = None if help_topic or bat_cmd or led_cmd or voice_cmd else music_command(text, playing, player.held)
    cmd, arg = music_cmd or (None, None)
    if cmd == "library":
        cmd, arg = _library_cmd(arg, engine, llm)
    if help_topic:
        print(f"  ❓ справка: {help_topic}")
        sk = skills.Skills(engine.cfg.get("music", {}), engine.library, getattr(llm, "home", None))
        replies = iter([sk.reply(help_topic)])
    elif bat_cmd:
        said = battery.reply(bat, battery.asks_volts(text))
        print(f"  🔋 {bat or 'терминал не шлёт заряд'}")
        replies = iter([said])
    elif timer_cmd:                       # таймер живёт на терминале: ему кадр, нам — ответ
        tcmd, sec = timer_cmd
        said = timer.reply(tcmd, sec, tmr)
        if tcmd == "add" and sec:
            push(P.jframe(P.TIMER, {"add": sec}))
        elif tcmd == "cancel":
            push(P.jframe(P.TIMER, {"cancel": True}))
        elif tcmd == "stop":
            tmr.pop("rang_at", None)
        print(f"  ⏰ {tcmd} {sec or ''}")
        replies = iter([said])
    elif led_cmd:                         # терминал всё сделает сам; под музыкой — молча, ответ виден
        push(P.jframe(P.LED, led_cmd))
        print(f"  💡 лента: {led_cmd}")
        if playing:
            _resume_music(engine, push, player)
            return
        replies = iter(["Переключил эффект для музыки." if "effect" in led_cmd
                        else f"Яркость эффектов {led_cmd['brightness']} процентов."])
    elif voice_cmd:                       # терминал сам приглушит речь; ответ — уже новой громкостью
        pct, said = voice_cmd
        if pct is not None:
            player.voice = pct
            push(P.jframe(P.VOICE, {"volume": pct}))
            print(f"  🔊 громкость голоса {pct}%")
        replies = iter([said])
    elif cmd:
        said = _music_turn(cmd, arg, engine, push, player, playing)
        if said is None:
            print(f"  🎵 {cmd}")
            return
        replies = iter([said])
    else:
        replies = llm.stream_reply(text)
    push(P.jframe(P.STATE, {"state": "speaking", "tts_rate": engine.tts_rate}))

    first_audio: list[float] = []
    turn = engine.tts.turn(
        sink=lambda b: push(P.frame(P.TTS_AUDIO, b)),
        on_first_audio=lambda: first_audio.append(time.time()),
    )
    splitter = SentenceSplitter()
    reply = ""
    for delta in replies:
        reply += delta
        for sentence in splitter.push(delta):
            turn.feed(sentence)
    tail = splitter.flush()
    if tail:
        turn.feed(tail)
    turn.finish()

    push(P.jframe(P.TEXT, {"role": "assistant", "text": reply}))
    # без TTS_END: ответ и музыка — один поток звука, TTS_END придёт со стопом музыки
    if player.playing:                  # обычный вопрос поверх музыки — играть дальше
        _resume_music(engine, push, player)
    else:
        push(P.frame(P.TTS_END))
        push(P.jframe(P.STATE, {"state": "idle"}))
    fa = f"{(first_audio[0]-t_end)*1000:.0f}мс" if first_audio else "—"
    print(f"  🤖 {reply}")
    print(f"  ⏱  1-й звук (от END): {fa}")


async def main():
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    with open(CONFIG, "r", encoding="utf-8") as f:
        cfg = yaml.safe_load(f)
    srv = cfg.get("server", {})
    log_dir = str(srv.get("log_dir", "../server/logs"))
    if log_dir.lower() != "off":          # консоль — ещё и в файл (logfile.py)
        folder = logfile.install(Path(os.path.dirname(CONFIG), log_dir).resolve())
        print(f"=== Лог: {folder} ===")
    host, port = srv.get("host", "0.0.0.0"), int(srv.get("port", 8765))

    ensure_ollama(cfg["llm"])  # поднять Ollama, если провайдер ollama и он молчит
    keeper = make_keeper(cfg["llm"])  # модель в VRAM, пока сервер работает
    engine = None
    try:
        if keeper:
            keeper.start()
        engine = Engine(cfg)
        engine.ota = ota.Updater(srv)
        engine.ota.start()
        print(f"\n=== Jarvis server слушает ws://{host}:{port} (Ctrl+C для выхода) ===")
        logging.getLogger("websockets.server").addFilter(_quiet_probe)
        async with websockets.serve(lambda ws: handler(ws, engine), host, port,
                                    max_size=None):
            await asyncio.Future()  # работать вечно
    finally:
        shutdown(cfg, keeper, engine)


def _quiet_probe(record: logging.LogRecord) -> bool:
    """Пока сервера не было, терминал ищет его голым TCP-подключением без рукопожатия
    (firmware/terminal/router.cpp) — без фильтра это трейсбек «opening handshake failed»."""
    e = record.exc_info[1] if record.exc_info else None
    return not (isinstance(e, websockets.exceptions.InvalidMessage) and isinstance(e.__cause__, EOFError))


def shutdown(cfg: dict, keeper, engine: Engine | None):
    """Ctrl+C: выгрузить всё из памяти и погасить процессы, ничего не дожидаясь."""
    print("\nОстанавливаю сервер...")
    EXECUTOR.shutdown(wait=False, cancel_futures=True)  # очередь реплик — в отмену
    if keeper:
        # keep_alive=0; если Ollama занят генерацией — не ждём, всё равно убьём ниже
        t = threading.Thread(target=keeper.stop, daemon=True)
        t.start()
        t.join(timeout=3)
    if engine:
        if getattr(engine, "ota", None):
            engine.ota.stop()
        engine.close()
    kill_ollama(cfg["llm"])


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
    print("Сервер остановлен.")
    sys.stdout.flush()
    # Жёсткий выход: поток недоговорённой реплики (STT/LLM/TTS) не держит процесс,
    # CUDA-контекст и остальная память процесса освобождаются ОС сразу.
    os._exit(0)
