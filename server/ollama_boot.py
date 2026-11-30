"""Гарантировать, что Ollama поднят, перед стартом сервера.

ensure_ollama() пингует API и, если он молчит, поднимает `ollama serve` фоном
(отвязанным процессом), затем ждёт готовности. Срабатывает только для
локального хоста и провайдера ollama. Гасит Ollama при выходе llm.kill_ollama().
"""

import subprocess
import sys
import time
import urllib.error
import urllib.request
from urllib.parse import urlparse


def _api_up(base: str, timeout: float = 1.5) -> bool:
    """Отвечает ли Ollama API (GET /api/version)."""
    try:
        with urllib.request.urlopen(base + "/api/version", timeout=timeout) as r:
            return r.status == 200
    except (urllib.error.URLError, OSError):
        return False


def _is_local(host: str) -> bool:
    return host in ("localhost", "127.0.0.1", "0.0.0.0", "::1")


def _local_ollama(llm_cfg: dict) -> tuple[str, bool] | None:
    """(base URL, хост локальный?) для провайдера ollama, иначе None."""
    if llm_cfg.get("provider", "ollama") != "ollama":
        return None
    base = llm_cfg.get("ollama", {}).get("host", "http://127.0.0.1:11434").rstrip("/")
    return base, _is_local(urlparse(base).hostname or "localhost")


def ensure_ollama(llm_cfg: dict, wait_timeout: float = 30.0) -> None:
    """Поднять локальный Ollama, если провайдер ollama и API не отвечает.

    Бросает RuntimeError с понятным текстом, если запустить/дождаться не удалось.
    """
    target = _local_ollama(llm_cfg)
    if target is None:
        return  # облачный провайдер — Ollama не нужен
    base, local = target

    if _api_up(base):
        print(f"[ollama] уже работает на {base}")
        return

    if not local:
        raise RuntimeError(
            f"Ollama по адресу {base} не отвечает, а хост не локальный — "
            f"запустить удалённо нельзя. Подними Ollama на той машине."
        )

    print(f"[ollama] не отвечает — запускаю 'ollama serve'...")
    try:
        # Своя группа и своя скрытая консоль: Ctrl+C в нашей консоли до него не доходит, гасит его
        # kill_ollama(). Не DETACHED_PROCESS: без консоли каждый `ollama runner` (поиск GPU при
        # старте — 5–10 штук) открывал бы своё окно, они мелькают на экране.
        flags = 0
        if sys.platform == "win32":
            flags = subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW
        subprocess.Popen(
            ["ollama", "serve"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            stdin=subprocess.DEVNULL,
            creationflags=flags,
        )
    except FileNotFoundError as e:
        raise RuntimeError(
            "Не найден 'ollama' в PATH. Установи Ollama (https://ollama.com) "
            "или переключи llm.provider на облачный."
        ) from e

    # Ждём готовности API
    deadline = time.time() + wait_timeout
    while time.time() < deadline:
        if _api_up(base):
            print(f"[ollama] поднялся за {wait_timeout - (deadline - time.time()):.1f}с")
            return
        time.sleep(0.5)
    raise RuntimeError(
        f"Ollama не поднялся за {wait_timeout:.0f}с. Проверь установку/логи Ollama."
    )
