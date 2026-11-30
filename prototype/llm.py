"""LLM-слой: провайдеры (Ollama / OpenAI / Gemini) + разбиение на предложения.

Провайдер выбирается в конфиге (llm.provider). Все они дают единый интерфейс
stream(messages) -> Iterator[str] (дельты текста), поэтому остальной конвейер
(стриминг по предложениям → TTS) от выбора бэкенда не зависит.

Только LLM может быть облачной: STT и TTS остаются локальными ради латентности
и приватности. Ключи берутся из переменных окружения или из .env в корне проекта,
в конфиге — лишь их имена.
SDK облаков импортируются лениво — не нужны, пока провайдер не выбран.

К каждому вопросу добавляется справка с актуальными данными (время, погода) —
assistant_tools.Context, включается секцией llm.context в конфиге.
Команды умному дому (llm.home, модуль home) выполняются вовсе без LLM.
"""

import os
import re
import subprocess
import threading
import time
import urllib.request
from collections.abc import Iterator
from urllib.parse import urlparse

from assistant_tools import Context
from home import Home

# Конец предложения: . ! ? … а также перевод строки
_SENTENCE_END = re.compile(r"[^.!?…\n]*[.!?…\n]+", re.UNICODE)

# CJK-диапазоны (китайский/японский/корейский + CJK-пунктуация и fullwidth).
# Qwen изредка «протекает» в эти языки посреди русского ответа; такое предложение
# бессмысленно для русского TTS и только мусорит историю диалога — выкидываем его.
_CJK = re.compile(
    "[　-〿぀-ヿ㐀-䶿一-鿿"  # пункт., кана, иероглифы
    "豈-﫿＀-￯"                          # совместимость, fullwidth
    "ᄀ-ᇿ가-힯]"                         # корейский (чамо + хангыль)
)


def has_cjk(text: str) -> bool:
    """True, если в тексте есть CJK-символы (китайский/японский/корейский)."""
    return bool(_CJK.search(text))


def drop_cjk_sentences(text: str) -> str:
    """Убирает из текста целые предложения, содержащие CJK (по той же пунктуации).

    Нужно для истории диалога: она копится из сырых дельт в Llm.stream_reply,
    а не через SentenceSplitter, поэтому фильтруется отдельно — но тем же критерием.
    """
    kept: list[str] = []
    pos = 0
    for m in _SENTENCE_END.finditer(text):
        if not has_cjk(m.group(0)):
            kept.append(m.group(0))
        pos = m.end()
    tail = text[pos:]
    if tail and not has_cjk(tail):
        kept.append(tail)
    return "".join(kept).strip()


class SentenceSplitter:
    def __init__(self, min_len: int = 2):
        self._buf = ""
        self._min_len = min_len

    def push(self, delta: str) -> list[str]:
        """Добавляет кусок текста, возвращает законченные предложения."""
        self._buf += delta
        out: list[str] = []
        while True:
            m = _SENTENCE_END.match(self._buf)
            if not m:
                break
            sentence = m.group(0).strip()
            self._buf = self._buf[m.end():]
            # CJK-предложение поглощаем из буфера, но в TTS не отдаём.
            if len(sentence) >= self._min_len and not has_cjk(sentence):
                out.append(sentence)
        return out

    def flush(self) -> str:
        """Возвращает остаток (фраза без финальной пунктуации)."""
        rest = self._buf.strip()
        self._buf = ""
        return "" if has_cjk(rest) else rest


# --- Провайдеры -------------------------------------------------------------
# Каждый принимает (свой под-конфиг, общие опции) и реализует stream(messages).
# messages: список {"role": "system|user|assistant", "content": str}.


def _ollama_alive(host: str) -> bool:
    try:
        urllib.request.urlopen(f"{host}/api/tags", timeout=1)
        return True
    except Exception:
        return False


def _ensure_ollama_running(host: str, timeout: float = 30.0):
    """Поднимает `ollama serve` в фоне, если сервер ещё не отвечает.

    Автозагрузки Windows намеренно нет — сервис поднимается при старте
    самого прототипа, а не при входе в систему.
    """
    if _ollama_alive(host):
        return

    print(f"[LLM] Ollama не отвечает на {host}, запускаю...")
    creationflags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
    try:
        subprocess.Popen(
            ["ollama", "serve"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            creationflags=creationflags,
        )
    except FileNotFoundError as e:
        raise RuntimeError("Не найден 'ollama' в PATH — установи Ollama") from e

    start = time.time()
    while time.time() - start < timeout:
        if _ollama_alive(host):
            print("[LLM] Ollama запущена.")
            return
        time.sleep(0.5)
    raise RuntimeError(f"Не удалось запустить Ollama за {timeout:.0f}с (host={host})")


def kill_ollama(llm_cfg: dict) -> None:
    """Выход по Ctrl+C: убить локальный Ollama со всеми раннерами моделей (освобождает VRAM).

    Облачный провайдер или удалённый хост — ничего не делаем.
    """
    if llm_cfg.get("provider", "ollama") != "ollama":
        return
    host = llm_cfg.get("ollama", {}).get("host", "http://127.0.0.1:11434")
    if urlparse(host).hostname not in ("localhost", "127.0.0.1", "0.0.0.0", "::1"):
        return
    if os.name == "nt":
        # Трей-приложение первым, чтобы не поднимало serve заново; /T — с раннерами.
        images = ("ollama app.exe", "ollama.exe", "ollama_llama_server.exe")
        killed = [im for im in images if subprocess.run(
            ["taskkill", "/F", "/T", "/IM", im], capture_output=True).returncode == 0]
    else:
        killed = ["ollama"] if subprocess.run(
            ["pkill", "-x", "ollama"], capture_output=True).returncode == 0 else []
    print(f"[LLM] Ollama остановлена ({', '.join(killed)})" if killed else "[LLM] Ollama не запущена")


_DOTENV = os.path.join(os.path.dirname(__file__), "..", ".env")


def _env_value(env: str) -> str | None:
    """Значение из переменной окружения, иначе из .env в корне проекта (KEY=VALUE)."""
    key = os.environ.get(env)
    if not key and os.path.exists(_DOTENV):
        with open(_DOTENV, encoding="utf-8") as f:
            for line in f:
                name, sep, value = line.strip().partition("=")
                if sep and name.strip() == env:
                    key = value.strip().strip("'\"")
    return key or None


def _api_key(env: str) -> str:
    """Ключ из переменной окружения, иначе из .env в корне проекта (KEY=VALUE)."""
    key = _env_value(env)
    if not key:
        raise RuntimeError(f"Не задан API-ключ: переменная окружения {env} или .env")
    return key


def _keep_alive(cfg: dict) -> str:
    return f"{int(cfg.get('keep_alive_min', 30))}m"


class OllamaKeeper:
    """Держит модель Ollama в VRAM, пока работает Jarvis, и выгружает при выходе.

    start(): загрузить модель заранее (первая реплика без ~4с на загрузку) и раз в
    треть keep_alive продлевать срок — модель не выгрузится даже в долгой тишине.
    stop(): keep_alive=0 — Ollama сразу освобождает VRAM.
    Страховка: если Jarvis упал или закрыт крестиком и stop() не вызвался, Ollama
    сама выгрузит модель по истечении keep_alive (по умолчанию 30 мин).
    """

    def __init__(self, cfg: dict):
        import ollama

        self.client = ollama.Client(host=cfg.get("host", "http://127.0.0.1:11434"))
        self.model = cfg["model"]
        self.keep_alive = _keep_alive(cfg)
        self.period = int(cfg.get("keep_alive_min", 30)) * 60 / 3
        # num_ctx тот же, что у чата: с другим Ollama перезагрузила бы модель
        self.options = {"num_ctx": int(cfg.get("num_ctx", 4096))}
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)

    def _load(self, keep_alive):
        # generate без prompt — только загрузить/продлить, без генерации
        self.client.generate(model=self.model, keep_alive=keep_alive, options=self.options)

    def start(self):
        t = time.time()
        print(f"[LLM] загрузка {self.model} в память (держать, пока Jarvis работает)...")
        self._load(self.keep_alive)
        print(f"[LLM] готово за {time.time() - t:.1f}с")
        self._thread.start()

    def _run(self):
        while not self._stop.wait(self.period):
            try:
                self._load(self.keep_alive)
            except Exception as e:  # Ollama перезапускали и т.п. — попробуем в следующий раз
                print(f"[LLM] не удалось продлить keep_alive: {e}")

    def stop(self):
        self._stop.set()
        try:
            self._load(0)
            print(f"[LLM] {self.model} выгружена из памяти")
        except Exception as e:
            print(f"[LLM] не удалось выгрузить модель: {e}")


def make_keeper(llm_cfg: dict) -> OllamaKeeper | None:
    """Keeper нужен только локальной Ollama; облачным провайдерам — None."""
    if llm_cfg.get("provider", "ollama") != "ollama":
        return None
    return OllamaKeeper(llm_cfg.get("ollama", {}))


class OllamaProvider:
    """Локальная модель через Ollama."""

    # Опции сэмплинга, которые можно задать прямо в под-конфиге ollama.
    # Подрезка хвоста (low temperature + top_k/top_p) — главное средство против
    # «протекания» Qwen в китайский: редкие CJK-токены живут в хвосте распределения.
    _SAMPLING_KEYS = ("temperature", "top_k", "top_p", "repeat_penalty", "seed")

    # Клиент (httpx) — один на хост на весь процесс: на сервере Llm создаётся на
    # каждый терминал, а новый клиент тратит ~300мс на первом запросе (SSL-контекст,
    # новое соединение). httpx.Client потокобезопасен, держит пул соединений.
    _clients: dict = {}

    def __init__(self, cfg: dict, common: dict):
        import ollama

        host = cfg.get("host", "http://127.0.0.1:11434")
        _ensure_ollama_running(host)
        if host not in self._clients:
            self._clients[host] = ollama.Client(host=host)
        self.client = self._clients[host]
        self.model = cfg["model"]
        self.options = {"num_ctx": int(cfg.get("num_ctx", 4096))}
        # Общий llm.temperature — дефолт; под-конфиг ollama его переопределяет.
        if "temperature" in common:
            self.options["temperature"] = common["temperature"]
        for key in self._SAMPLING_KEYS:
            if key in cfg:
                self.options[key] = cfg[key]
        # think: false — выключить рассуждения у «думающих» моделей (Qwen3.x, Gemma 4):
        # для голоса они только добавляют задержку. Не задано — не передаём вовсе,
        # т.к. модели без режима рассуждений (qwen2.5) на этот параметр ругаются.
        self.extra = {"think": cfg["think"]} if "think" in cfg else {}
        # Каждый запрос задаёт срок жизни модели в VRAM — без этого он сбрасывался бы
        # на дефолтные 5 мин Ollama. Продление и выгрузку при выходе ведёт OllamaKeeper.
        self.extra["keep_alive"] = _keep_alive(cfg)

    def stream(self, messages: list[dict]) -> Iterator[str]:
        for chunk in self.client.chat(
            model=self.model, messages=messages, stream=True, options=self.options,
            **self.extra,
        ):
            delta = chunk.get("message", {}).get("content", "")
            if delta:
                yield delta


class OpenAIProvider:
    """GPT и любые OpenAI-совместимые эндпоинты (vLLM, LM Studio, и т.п.)."""

    # Как у Ollama: один клиент на процесс — иначе каждый новый терминал платит
    # за TLS-рукопожатие с облаком (~0.35с) на первой реплике.
    _clients: dict = {}

    def __init__(self, cfg: dict, common: dict):
        try:
            from openai import OpenAI
        except ImportError as e:
            raise RuntimeError("Нужен пакет: pip install openai") from e
        key = _api_key(cfg.get("api_key_env", "OPENAI_API_KEY"))
        base_url = cfg.get("base_url") or None
        if (key, base_url) not in self._clients:
            self._clients[(key, base_url)] = OpenAI(api_key=key, base_url=base_url)
        self.client = self._clients[(key, base_url)]
        self.model = cfg["model"]
        self.common = common

    def stream(self, messages: list[dict]) -> Iterator[str]:
        kw = {}
        if "temperature" in self.common:
            kw["temperature"] = self.common["temperature"]
        stream = self.client.chat.completions.create(
            model=self.model, messages=messages, stream=True, **kw
        )
        for chunk in stream:
            if chunk.choices:
                delta = chunk.choices[0].delta.content
                if delta:
                    yield delta


class GeminiProvider:
    """Google Gemini через пакет google-genai."""

    def __init__(self, cfg: dict, common: dict):
        try:
            from google import genai
            from google.genai import types
        except ImportError as e:
            raise RuntimeError("Нужен пакет: pip install google-genai") from e
        key = _api_key(cfg.get("api_key_env", "GEMINI_API_KEY"))
        self._types = types
        self.client = genai.Client(api_key=key)
        self.model = cfg["model"]
        self.common = common

    def stream(self, messages: list[dict]) -> Iterator[str]:
        # Gemini: system отдельным полем, assistant→model, content→parts
        system_text = None
        contents = []
        for m in messages:
            if m["role"] == "system":  # их может быть несколько (справка) — склеиваем
                system_text = f"{system_text}\n{m['content']}" if system_text else m["content"]
                continue
            role = "model" if m["role"] == "assistant" else "user"
            contents.append({"role": role, "parts": [{"text": m["content"]}]})
        cfg_kw = {}
        if system_text:
            cfg_kw["system_instruction"] = system_text
        if "temperature" in self.common:
            cfg_kw["temperature"] = self.common["temperature"]
        config = self._types.GenerateContentConfig(**cfg_kw) if cfg_kw else None
        for chunk in self.client.models.generate_content_stream(
            model=self.model, contents=contents, config=config
        ):
            if getattr(chunk, "text", None):
                yield chunk.text


_PROVIDERS = {
    "ollama": OllamaProvider,
    "openai": OpenAIProvider,
    "gemini": GeminiProvider,
}


def make_provider(cfg: dict):
    """Собирает провайдера по llm.provider; общие опции (temperature) прокидывает."""
    name = cfg.get("provider", "ollama")
    if name not in _PROVIDERS:
        raise ValueError(f"Неизвестный llm.provider: {name} (есть: {list(_PROVIDERS)})")
    common = {}
    if "temperature" in cfg:
        common["temperature"] = float(cfg["temperature"])
    return _PROVIDERS[name](cfg.get(name, {}), common)


# --- Диалог -----------------------------------------------------------------


class Llm:
    """Держит системный промпт и историю; стримит ответ через выбранного провайдера."""

    def __init__(self, cfg: dict):
        self.provider = make_provider(cfg)
        self.keep_history = bool(cfg.get("keep_history", True))
        # Окно истории режем сами: при переполнении num_ctx Ollama отбрасывает начало
        # сама и может задеть системный промпт.
        self.max_turns = int(cfg.get("max_turns", 12))
        self.messages: list[dict] = [{"role": "system", "content": cfg["system"]}]
        self.context = Context(cfg["context"]) if cfg.get("context") else None
        self.home = Home(cfg["home"]) if cfg.get("home") else None

    def _trim(self):
        """Оставить системный промпт + последние max_turns пар user/assistant."""
        keep = 2 * self.max_turns
        if len(self.messages) - 1 > keep:
            self.messages = self.messages[:1] + self.messages[-keep:]
        # после оборванного ответа пары сбиваются — история не должна начинаться с ответа
        while len(self.messages) > 1 and self.messages[1]["role"] == "assistant":
            del self.messages[1]

    def stream_reply(self, user_text: str) -> Iterator[str]:
        """Добавляет реплику пользователя и стримит дельты ответа."""
        self.messages.append({"role": "user", "content": user_text})
        # Команда умному дому выполняется без LLM; в историю идёт, чтобы модель знала,
        # что свет уже включили
        reply = self.home.handle(user_text) if self.home else None
        if reply:
            yield reply
            if self.keep_history:
                self.messages.append({"role": "assistant", "content": reply})
                self._trim()
            else:
                self.messages.pop()
            return
        # Справка — отдельным system-сообщением прямо перед вопросом и только в этом
        # запросе: начало контекста не меняется (Ollama переиспользует KV-кэш), а
        # устаревшие время/погода не копятся в истории.
        msgs = self.messages
        if self.context:
            msgs = msgs[:-1] + [{"role": "system", "content": self.context.notes(user_text)}, msgs[-1]]
        acc = ""
        for delta in self.provider.stream(msgs):
            acc += delta
            yield delta
        if self.keep_history:
            clean = drop_cjk_sentences(acc)
            if clean:
                self.messages.append({"role": "assistant", "content": clean})
                self._trim()
            else:
                self.messages.pop()  # ответ целиком CJK — не копим ни его, ни user
        else:
            self.messages.pop()  # убрать user, не копить контекст
