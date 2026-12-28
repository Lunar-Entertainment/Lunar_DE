"""Shared environment discovery, subprocess helpers, monitors, and audit logging."""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import time
from pathlib import Path
from typing import Any

AUDIT_DIR = Path.home() / ".local" / "state" / "lunar-de"
AUDIT_LOG_PATH = AUDIT_DIR / "mcp-audit.jsonl"
MAX_AUDIT_LINES = 2000
CAPTURE_DIR = Path("/tmp/lunar-mcp")

_DISPLAY_RE = re.compile(r"^:[0-9]+(\.[0-9]+)?$")
_MONITOR_CACHE: dict[str, tuple[float, list[dict[str, Any]]]] = {}
_MONITOR_TTL_S = 3.0


def ensure_capture_dir() -> Path:
    CAPTURE_DIR.mkdir(parents=True, exist_ok=True)
    return CAPTURE_DIR


def get_uid() -> int:
    try:
        return os.getuid()
    except AttributeError:
        return 1000


def cfg_dir() -> Path:
    xdg = os.environ.get("XDG_CONFIG_HOME")
    base = Path(xdg) if xdg else Path.home() / ".config"
    d = base / "lunar-de"
    d.mkdir(parents=True, exist_ok=True)
    return d


def resolve_display(arg: str | None = None) -> str:
    if arg and str(arg).strip():
        cand = str(arg).strip()
        if _DISPLAY_RE.fullmatch(cand):
            return cand
    env_disp = (os.environ.get("DISPLAY") or "").strip()
    if env_disp and _DISPLAY_RE.fullmatch(env_disp):
        return env_disp
    x_dir = Path("/tmp/.X11-unix")
    if x_dir.exists():
        sockets = sorted(x_dir.glob("X*"))
        if sockets:
            num = sockets[0].name.lstrip("X")
            if num.isdigit():
                return f":{num}"
    return ":0"


def _discover_atspi_bus(runtime_dir: str) -> str:
    env_bus = os.environ.get("AT_SPI_BUS", "").strip()
    if env_bus:
        return env_bus
    atspi_dir = Path(runtime_dir) / "at-spi"
    if atspi_dir.is_dir():
        buses = sorted(atspi_dir.glob("bus_*"))
        if buses:
            return f"unix:path={buses[0]}"
    return ""


def build_env(display: str | None = None, extra: dict[str, str] | None = None) -> dict[str, str]:
    """Return a desktop- and AT-SPI2-ready environment even under stripped-env runners."""
    env = os.environ.copy()
    uid = get_uid()
    runtime_dir = env.get("XDG_RUNTIME_DIR") or f"/run/user/{uid}"
    if Path(runtime_dir).exists():
        env.setdefault("XDG_RUNTIME_DIR", runtime_dir)

    if not env.get("DBUS_SESSION_BUS_ADDRESS"):
        bus = Path(runtime_dir) / "bus"
        if bus.exists():
            env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={bus}"

    atspi_bus = _discover_atspi_bus(runtime_dir)
    if atspi_bus:
        env.setdefault("AT_SPI_BUS", atspi_bus)

    if not env.get("PULSE_SERVER"):
        pulse = Path(runtime_dir) / "pulse" / "native"
        if pulse.exists():
            env["PULSE_SERVER"] = f"unix:{pulse}"

    env["DISPLAY"] = resolve_display(display)

    if not env.get("XAUTHORITY"):
        xauth = Path.home() / ".Xauthority"
        if xauth.exists():
            env["XAUTHORITY"] = str(xauth)

    # Ensure AT-SPI2 accessibility is enabled for launched apps and workers
    env["NO_AT_BRIDGE"] = "0"
    env["GTK_A11Y"] = "atspi"
    env["QT_ACCESSIBILITY"] = "1"
    env["ACCESSIBILITY_ENABLED"] = "1"

    path_parts = env.get("PATH", "").split(os.pathsep) if env.get("PATH") else []
    for p in ("/usr/local/bin", "/usr/bin", "/bin", str(Path.home() / ".local" / "bin")):
        if p not in path_parts:
            path_parts.append(p)
    env["PATH"] = os.pathsep.join(path_parts)

    if extra:
        for k, v in extra.items():
            env[str(k)] = str(v)
    return env


def has_cmd(name: str) -> bool:
    return shutil.which(name) is not None


def find_lunar_bin(name: str) -> str:
    for cand in (
        f"/home/lunar/Lunar_DE/scripts/{name}",
        f"/usr/bin/{name}",
        f"/usr/local/bin/{name}",
        shutil.which(name) or "",
    ):
        if cand and Path(cand).exists():
            return cand
    return name


def run_cmd(
    args: list[str] | str,
    *,
    shell: bool = False,
    timeout: float = 12.0,
    display: str | None = None,
    cwd: str | None = None,
    env_extra: dict[str, str] | None = None,
    input_data: str | bytes | None = None,
    binary: bool = False,
) -> dict[str, Any]:
    env = build_env(display=display, extra=env_extra)
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            args,
            shell=shell,
            cwd=cwd or None,
            env=env,
            input=input_data,
            capture_output=True,
            text=not binary,
            timeout=timeout,
        )
        duration_ms = round((time.monotonic() - t0) * 1000, 1)
        out = proc.stdout if binary else (proc.stdout or "").strip()
        err = proc.stderr if binary else (proc.stderr or "").strip()
        return {
            "ok": proc.returncode == 0,
            "returncode": proc.returncode,
            "stdout": out,
            "stderr": err,
            "duration_ms": duration_ms,
        }
    except subprocess.TimeoutExpired:
        return {
            "ok": False,
            "returncode": -1,
            "stdout": b"" if binary else "",
            "stderr": f"Command timed out after {timeout}s",
            "duration_ms": round((time.monotonic() - t0) * 1000, 1),
            "timed_out": True,
        }
    except FileNotFoundError as exc:
        return {
            "ok": False,
            "returncode": 127,
            "stdout": b"" if binary else "",
            "stderr": f"Command not found: {exc}",
            "duration_ms": round((time.monotonic() - t0) * 1000, 1),
        }
    except Exception as exc:
        return {
            "ok": False,
            "returncode": -1,
            "stdout": b"" if binary else "",
            "stderr": f"{type(exc).__name__}: {exc}",
            "duration_ms": round((time.monotonic() - t0) * 1000, 1),
        }


def list_monitors(display: str | None = None, force: bool = False) -> list[dict[str, Any]]:
    disp = resolve_display(display)
    now = time.monotonic()
    if not force and disp in _MONITOR_CACHE:
        ts, cached = _MONITOR_CACHE[disp]
        if now - ts < _MONITOR_TTL_S:
            return cached

    monitors: list[dict[str, Any]] = []
    try:
        from . import x11_fast

        fast_mons = x11_fast.get_monitors_fast(disp)
        if fast_mons:
            monitors = fast_mons
    except Exception:
        monitors = []

    if not monitors and has_cmd("xrandr"):
        res = run_cmd(["xrandr", "--listmonitors"], display=disp, timeout=3.0)
        if res["ok"] and res["stdout"]:
            pat = re.compile(r"^\s*(\d+):\s+\+(\*?)(\S+)\s+(\d+)/\d+x(\d+)/\d+\+(-?\d+)\+(-?\d+)\s+(\S+)")
            for line in res["stdout"].splitlines():
                m = pat.match(line)
                if m:
                    monitors.append(
                        {
                            "index": int(m.group(1)),
                            "primary": m.group(2) == "*",
                            "name": m.group(8),
                            "width": int(m.group(4)),
                            "height": int(m.group(5)),
                            "x": int(m.group(6)),
                            "y": int(m.group(7)),
                        }
                    )
    _MONITOR_CACHE[disp] = (now, monitors)
    return monitors


def resolve_monitor(monitor: str | int | None, display: str | None = None) -> dict[str, Any] | None:
    mons = list_monitors(display=display)
    if not mons:
        return None
    if monitor is None or str(monitor).strip() == "":
        return next((m for m in mons if m["primary"]), mons[0])
    ms = str(monitor).strip()
    if ms.lower() == "primary":
        return next((m for m in mons if m["primary"]), mons[0])
    if ms.isdigit():
        idx = int(ms)
        return next((m for m in mons if m["index"] == idx), None)
    return next((m for m in mons if ms.lower() in m["name"].lower()), None)


def monitor_for_point(
    x: int,
    y: int,
    monitors: list[dict[str, Any]] | None = None,
    display: str | None = None,
) -> dict[str, Any] | None:
    mons = monitors if monitors is not None else list_monitors(display=display)
    for m in mons:
        if m["x"] <= x < m["x"] + m["width"] and m["y"] <= y < m["y"] + m["height"]:
            return m
    return mons[0] if mons else None


def resolve_coords(
    x: float,
    y: float,
    *,
    monitor: str | int | None = None,
    display: str | None = None,
) -> tuple[int, int]:
    gx, gy = int(round(x)), int(round(y))
    if monitor is not None and str(monitor).strip() != "":
        mon = resolve_monitor(monitor, display=display)
        if mon:
            gx += mon["x"]
            gy += mon["y"]
    return gx, gy


def _redact_args(args: dict[str, Any]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for k, v in args.items():
        if k.lower() in {"password", "token", "secret", "passphrase", "pin"}:
            out[k] = "***"
        elif isinstance(v, str) and len(v) > 200:
            out[k] = v[:180] + f"...<{len(v)} chars>"
        else:
            out[k] = v
    return out


def log_audit(tool: str, args: dict[str, Any], ok: bool, duration_ms: float, error: str | None = None) -> None:
    try:
        AUDIT_DIR.mkdir(parents=True, exist_ok=True)
        entry: dict[str, Any] = {
            "ts": round(time.time(), 3),
            "tool": tool,
            "ok": ok,
            "ms": round(duration_ms, 1),
            "args": _redact_args(args),
        }
        if error:
            entry["error"] = error[:240]
        with AUDIT_LOG_PATH.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(entry, separators=(",", ":")) + "\n")
        if AUDIT_LOG_PATH.stat().st_size > 512_000:
            lines = AUDIT_LOG_PATH.read_text(encoding="utf-8", errors="ignore").splitlines()
            if len(lines) > MAX_AUDIT_LINES:
                AUDIT_LOG_PATH.write_text("\n".join(lines[-MAX_AUDIT_LINES:]) + "\n", encoding="utf-8")
    except Exception:
        pass
