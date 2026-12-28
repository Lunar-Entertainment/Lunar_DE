"""Audio, MPRIS media, clipboard, app launching, Lunar DE shell, system, and fallback screenshot."""

from __future__ import annotations

import base64
import io
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import time
from pathlib import Path
from typing import Any

from . import x11_fast
from .common import (
    AUDIT_LOG_PATH,
    build_env,
    cfg_dir,
    ensure_capture_dir,
    find_lunar_bin,
    has_cmd,
    list_monitors,
    resolve_display,
    resolve_monitor,
    run_cmd,
)


# ---------------------------------------------------------------------------
# Clipboard
# ---------------------------------------------------------------------------

def clipboard_op(action: str = "get", text: str = "", selection: str = "clipboard", display: str | None = None) -> dict[str, Any]:
    act = action.strip().lower()
    sel = selection if selection in {"clipboard", "primary", "secondary"} else "clipboard"
    if not has_cmd("xclip"):
        return {"ok": False, "error": "xclip is required for clipboard operations"}
    if act == "get":
        r = run_cmd(["xclip", "-o", "-selection", sel], display=display, timeout=3.0)
        return {"ok": r["ok"], "selection": sel, "text": r["stdout"] if r["ok"] else "", "error": r["stderr"] if not r["ok"] else None}
    if act == "set":
        r = run_cmd(["xclip", "-i", "-selection", sel], display=display, input_data=text, timeout=3.0)
        return {"ok": r["ok"], "selection": sel, "chars": len(text), "error": r["stderr"] if not r["ok"] else None}
    if act == "clear":
        r = run_cmd(["xclip", "-i", "-selection", sel], display=display, input_data="", timeout=3.0)
        return {"ok": r["ok"], "selection": sel}
    return {"ok": False, "error": f"Unknown clipboard action: {action}"}


# ---------------------------------------------------------------------------
# Audio (PipeWire / PulseAudio via pactl)
# ---------------------------------------------------------------------------

def _parse_sink_inputs(raw: str) -> list[dict[str, Any]]:
    streams: list[dict[str, Any]] = []
    cur: dict[str, Any] = {}
    for line in raw.splitlines():
        m_id = re.match(r"^Sink Input #(\d+)", line)
        if m_id:
            if cur:
                streams.append(cur)
            cur = {"stream_id": m_id.group(1), "app": "", "muted": False, "volume_percent": None}
            continue
        if not cur:
            continue
        s = line.strip()
        if s.startswith("Mute:"):
            cur["muted"] = "yes" in s.lower()
        elif s.startswith("Volume:"):
            mv = re.search(r"(\d+)%", s)
            if mv:
                cur["volume_percent"] = int(mv.group(1))
        elif s.startswith("application.name ="):
            cur["app"] = s.split("=", 1)[1].strip().strip('"')
        elif s.startswith("media.name =") and not cur.get("media"):
            cur["media"] = s.split("=", 1)[1].strip().strip('"')
    if cur:
        streams.append(cur)
    return streams


def audio_control(
    action: str = "status",
    *,
    percent: int | None = None,
    mute: bool | None = None,
    target: str | None = None,
    delta: int | None = None,
) -> dict[str, Any]:
    if not has_cmd("pactl"):
        return {"ok": False, "error": "pactl is required for audio control"}
    act = action.strip().lower()

    if act == "status":
        r = run_cmd(
            [
                "/bin/sh",
                "-c",
                (
                    'printf "V:%s\\n" "$(pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null | head -n1)"; '
                    'printf "M:%s\\n" "$(pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null | head -n1)"; '
                    'printf "SV:%s\\n" "$(pactl get-source-volume @DEFAULT_SOURCE@ 2>/dev/null | head -n1)"; '
                    'printf "SM:%s\\n" "$(pactl get-source-mute @DEFAULT_SOURCE@ 2>/dev/null | head -n1)"'
                ),
            ],
            timeout=2.5,
        )
        vol = mt = mvol = mmt = ""
        for ln in r["stdout"].splitlines():
            if ln.startswith("V:"):
                vol = ln[2:].strip()
            elif ln.startswith("M:"):
                mt = ln[2:].strip()
            elif ln.startswith("SV:"):
                mvol = ln[3:].strip()
            elif ln.startswith("SM:"):
                mmt = ln[3:].strip()
        pct_m = re.search(r"(\d+)%", vol)
        return {
            "ok": True,
            "volume_percent": int(pct_m.group(1)) if pct_m else None,
            "volume_raw": vol,
            "muted": "yes" in mt.lower(),
            "mic_raw": mvol,
            "mic_muted": "yes" in mmt.lower(),
        }
    if act in {"set", "set_volume"}:
        if percent is None and delta is not None:
            r = run_cmd(["pactl", "set-sink-volume", "@DEFAULT_SINK@", f"{delta:+d}%"], timeout=2.5)
        elif percent is not None:
            pct = max(0, min(150, int(percent)))
            r = run_cmd(["pactl", "set-sink-volume", "@DEFAULT_SINK@", f"{pct}%"], timeout=2.5)
        else:
            r = {"ok": True, "stderr": ""}
        if mute is not None:
            r2 = run_cmd(["pactl", "set-sink-mute", "@DEFAULT_SINK@", "1" if mute else "0"], timeout=2.5)
            if not r2["ok"]:
                r = r2
        st = audio_control("status")
        st["ok"] = r["ok"]
        if not r["ok"]:
            st["error"] = r["stderr"]
        return st
    if act == "mute":
        val = "toggle" if mute is None else ("1" if mute else "0")
        run_cmd(["pactl", "set-sink-mute", "@DEFAULT_SINK@", val], timeout=2.5)
        return audio_control("status")
    if act == "mic_mute":
        val = "toggle" if mute is None else ("1" if mute else "0")
        run_cmd(["pactl", "set-source-mute", "@DEFAULT_SOURCE@", val], timeout=2.5)
        return audio_control("status")
    if act == "set_mic_volume" and percent is not None:
        pct = max(0, min(150, int(percent)))
        r = run_cmd(["pactl", "set-source-volume", "@DEFAULT_SOURCE@", f"{pct}%"], timeout=2.5)
        st = audio_control("status")
        st["ok"] = r["ok"]
        return st
    if act == "list_apps":
        r = run_cmd(["pactl", "list", "sink-inputs"], timeout=3.0)
        return {"ok": r["ok"], "streams": _parse_sink_inputs(r["stdout"]) if r["ok"] else []}
    if act in {"set_app_volume", "set_app_mute"}:
        if not target:
            return {"ok": False, "error": "target app name or stream_id required"}
        streams = _parse_sink_inputs(run_cmd(["pactl", "list", "sink-inputs"], timeout=3.0)["stdout"])
        needle = str(target).strip().lower()
        hits = [s for s in streams if s["stream_id"] == needle or needle in s.get("app", "").lower() or needle in s.get("media", "").lower()]
        if not hits:
            return {"ok": False, "error": f"No active audio stream matching '{target}'"}
        for s in hits:
            if act == "set_app_volume" and percent is not None:
                run_cmd(["pactl", "set-sink-input-volume", s["stream_id"], f"{max(0, min(150, int(percent)))}%"], timeout=2.5)
            if act == "set_app_mute":
                val = "toggle" if mute is None else ("1" if mute else "0")
                run_cmd(["pactl", "set-sink-input-mute", s["stream_id"], val], timeout=2.5)
        return {"ok": True, "matched": [s["stream_id"] for s in hits]}
    if act == "list_devices":
        sinks = run_cmd(["pactl", "list", "short", "sinks"], timeout=2.5)["stdout"].splitlines()
        sources = run_cmd(["pactl", "list", "short", "sources"], timeout=2.5)["stdout"].splitlines()
        return {"ok": True, "sinks": sinks, "sources": sources}
    if act == "set_sink" and target:
        r = run_cmd(["pactl", "set-default-sink", target], timeout=2.5)
        return {"ok": r["ok"], "sink": target, "error": r["stderr"] if not r["ok"] else None}
    return {"ok": False, "error": f"Unknown audio action: {action}"}


# ---------------------------------------------------------------------------
# Media (MPRIS via playerctl)
# ---------------------------------------------------------------------------

def media_control(action: str = "status", player: str | None = None, seek_seconds: float | None = None) -> dict[str, Any]:
    if not has_cmd("playerctl"):
        return {"ok": False, "error": "playerctl is required for media control"}
    base = ["playerctl"]
    if player:
        base += ["-p", player]
    act = action.strip().lower()
    if act == "status":
        meta = run_cmd(base + ["metadata", "--format", "{{status}}||{{playerName}}||{{artist}}||{{title}}||{{album}}"], timeout=2.5)
        if meta["ok"] and meta["stdout"]:
            parts = meta["stdout"].split("||")
            return {
                "ok": True,
                "status": parts[0] if len(parts) > 0 and parts[0] else "Stopped",
                "player": parts[1] if len(parts) > 1 else "",
                "artist": parts[2] if len(parts) > 2 else "",
                "title": parts[3] if len(parts) > 3 else "",
                "album": parts[4] if len(parts) > 4 else "",
            }
        return {"ok": False, "status": "Stopped", "player": "", "artist": "", "title": "", "album": ""}
    if act == "list_players":
        r = run_cmd(["playerctl", "-l"], timeout=2.5)
        return {"ok": r["ok"], "players": r["stdout"].splitlines() if r["ok"] and r["stdout"] else []}
    if act in {"play", "pause", "play-pause", "play_pause", "stop", "next", "previous", "prev"}:
        pc_cmd = {"play_pause": "play-pause", "prev": "previous"}.get(act, act)
        r = run_cmd(base + [pc_cmd], timeout=2.5)
        return {"ok": r["ok"], "action": pc_cmd, "error": r["stderr"] if not r["ok"] else None}
    if act == "seek" and seek_seconds is not None:
        sec = float(seek_seconds)
        arg = f"{abs(sec)}+" if sec >= 0 else f"{abs(sec)}-"
        r = run_cmd(base + ["position", arg], timeout=2.5)
        return {"ok": r["ok"], "seek": sec}
    return {"ok": False, "error": f"Unknown media action: {action}"}


# ---------------------------------------------------------------------------
# App Launching (AT-SPI2 enabled!)
# ---------------------------------------------------------------------------

def launch_app(name: str, display: str | None = None) -> dict[str, Any]:
    query = name.strip().lower()
    if not query:
        return {"ok": False, "error": "Empty app name"}
    disp = resolve_display(display)
    app_dirs = [
        Path.home() / ".local/share/applications",
        Path("/usr/share/applications"),
        Path.home() / ".local/share/flatpak/exports/share/applications",
        Path("/var/lib/flatpak/exports/share/applications"),
        Path("/var/lib/snapd/desktop/applications"),
    ]
    for d in app_dirs:
        if not d.exists():
            continue
        for p in sorted(d.glob("*.desktop")):
            try:
                txt = p.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            app_name = ""
            exec_cmd = ""
            no_display = False
            hidden = False
            in_main = False
            for raw in txt.splitlines():
                line = raw.strip()
                if line.startswith("[") and line.endswith("]"):
                    if line == "[Desktop Entry]":
                        in_main = True
                    elif in_main:
                        break
                    continue
                if not in_main or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                k, v = k.strip(), v.strip()
                if k == "Name" and not app_name:
                    app_name = v
                elif k == "Exec" and not exec_cmd:
                    exec_cmd = v
                elif k == "NoDisplay":
                    no_display = v.lower() == "true"
                elif k == "Hidden":
                    hidden = v.lower() == "true"
            if no_display or hidden or not app_name or not exec_cmd:
                continue
            if query in app_name.lower() or query in p.stem.lower():
                for tok in ("--file-forwarding", "@@u", "@@"):
                    exec_cmd = exec_cmd.replace(tok, "")
                exec_cmd = re.sub(r"(?<!%)%[fFuUdDnNickvm]", "", exec_cmd).strip()
                if "flatpak run" in exec_cmd:
                    extra = (
                        f" --env=DISPLAY={shlex.quote(disp)}"
                        " --env=GDK_BACKEND=x11 --env=QT_QPA_PLATFORM=xcb"
                        " --env=ELECTRON_OZONE_PLATFORM_HINT=x11"
                        " --env=NO_AT_BRIDGE=0 --env=GTK_A11Y=atspi"
                        " --env=QT_ACCESSIBILITY=1 --env=ACCESSIBILITY_ENABLED=1"
                        " --env=XDG_CURRENT_DESKTOP=LunarDE"
                        " --unset-env=WAYLAND_DISPLAY --unset-env=GTK_MODULES"
                        " --unset-env=GTK3_MODULES --unset-env=GIO_USE_VFS"
                    )
                    exec_cmd = exec_cmd.replace("flatpak run", f"flatpak run{extra}", 1)
                env = build_env(display=disp)
                for var in ("WAYLAND_DISPLAY", "GTK_MODULES", "GTK3_MODULES", "GIO_USE_VFS"):
                    env.pop(var, None)
                env["GDK_BACKEND"] = "x11"
                env["QT_QPA_PLATFORM"] = "xcb"
                env["ELECTRON_OZONE_PLATFORM_HINT"] = "x11"
                env["GTK_USE_PORTAL"] = "0"
                env["XDG_CURRENT_DESKTOP"] = "LunarDE"
                subprocess.Popen(
                    ["/bin/sh", "-c", exec_cmd],
                    env=env,
                    cwd=str(Path.home()),
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    start_new_session=True,
                )
                return {"ok": True, "launched": app_name, "desktop_id": p.name, "display": disp}
    return {"ok": False, "error": f"No application matching '{query}' found."}


# ---------------------------------------------------------------------------
# Lunar DE Shell Controls
# ---------------------------------------------------------------------------

def set_wallpaper(query: str, display: str | None = None) -> dict[str, Any]:
    q = query.strip()
    disp = resolve_display(display)
    lw_bin = find_lunar_bin("lunar-live-wallpaper")
    q_lower = q.lower()
    if q_lower in {"live:off", "live:stop"}:
        r = run_cmd([lw_bin, "stop"], display=disp, timeout=8)
        return {"ok": r["ok"], "live_wallpaper": False, "message": r["stdout"] or r["stderr"] or "Stopped"}
    if q_lower == "live:list":
        r = run_cmd([lw_bin, "list", "--json"], display=disp, timeout=8)
        if r["ok"] and r["stdout"]:
            try:
                items = json.loads(r["stdout"])
                return {"ok": True, "count": len(items), "live_wallpapers": items}
            except Exception:
                pass
        return {"ok": r["ok"], "raw": r["stdout"], "error": r["stderr"]}
    if q_lower.startswith("live:"):
        target = q[5:].strip()
        if not target:
            return {"ok": False, "error": "Missing live wallpaper target after 'live:'"}
        r = run_cmd([lw_bin, "set", target], display=disp, timeout=15)
        return {"ok": r["ok"], "live_wallpaper": target, "message": r["stdout"] or r["stderr"]}

    wp_dirs = [
        Path("/usr/share/lunar-de/assets/wallpapers"),
        Path("/usr/local/share/lunar-de/assets/wallpapers"),
        Path("/home/lunar/Lunar_DE/assets/wallpapers"),
        Path("/usr/share/backgrounds"),
        Path.home() / "Pictures",
    ]
    all_wps: list[Path] = []
    seen: set[str] = set()
    for d in wp_dirs:
        if not d.exists():
            continue
        for p in sorted(d.iterdir()):
            if p.is_file() and p.suffix.lower() in {".jpg", ".jpeg", ".png"} and p.name not in seen:
                seen.add(p.name)
                all_wps.append(p.resolve())
    if q_lower == "list":
        return {"ok": True, "count": len(all_wps), "wallpapers": [p.name for p in all_wps[:60]]}
    if q.upper() == "CYCLE_ALL":
        run_cmd([lw_bin, "stop"], display=disp, timeout=6)
        (cfg_dir() / "wallpaper").write_text("CYCLE_ALL\n", encoding="utf-8")
        x11_fast.send_lunar_wm_action(2, display=disp)
        x11_fast.send_lunar_panel_action(6, display=disp)
        return {"ok": True, "wallpaper": "CYCLE_ALL"}
    matched = Path(q).resolve() if Path(q).is_file() else None
    if not matched:
        q_norm = q_lower.replace("_", " ")
        for p in all_wps:
            if q_norm in p.stem.lower().replace("_", " "):
                matched = p
                break
    if matched:
        run_cmd([lw_bin, "stop"], display=disp, timeout=6)
        (cfg_dir() / "wallpaper").write_text(str(matched) + "\n", encoding="utf-8")
        x11_fast.send_lunar_wm_action(2, display=disp)
        x11_fast.send_lunar_panel_action(6, display=disp)
        return {"ok": True, "wallpaper": str(matched)}
    return {"ok": False, "error": f"No wallpaper matching '{q}'"}


def set_bar_layout(layout: str, display: str | None = None) -> dict[str, Any]:
    val = layout.strip().lower()
    valid = ("top", "taskbar", "taskbar-top", "floating-dock", "classic-bottom", "compact-bottom")
    if val not in valid:
        return {"ok": False, "error": f"layout must be one of: {', '.join(valid)}"}
    return lunar_settings("set", key="panel_layout", value=val, display=display)


def lunar_settings(action: str = "get", *, key: str = "", value: str = "", display: str | None = None) -> dict[str, Any]:
    ini = cfg_dir() / "settings.ini"
    raw_lines: list[str] = []
    vals: dict[str, str] = {}
    if ini.is_file():
        raw_lines = ini.read_text(encoding="utf-8", errors="ignore").splitlines()
        for ln in raw_lines:
            s = ln.strip()
            if not s or s.startswith(("#", ";", "[")) or "=" not in s:
                continue
            rk, rv = s.split("=", 1)
            vals[rk.strip().lower()] = rv.strip()
    act = action.strip().lower()
    kl = key.strip().lower()
    if act == "get":
        if kl:
            return {"ok": True, "key": kl, "value": vals.get(kl, "")}
        return {"ok": True, "settings": vals}
    if act == "set":
        if not kl:
            return {"ok": False, "error": "Missing key"}
        out_lines: list[str] = []
        replaced = False
        for ln in raw_lines:
            s = ln.strip()
            if s and not s.startswith(("#", ";", "[")) and "=" in s:
                if s.split("=", 1)[0].strip().lower() == kl:
                    out_lines.append(f"{kl}={value}")
                    replaced = True
                    continue
            out_lines.append(ln)
        if not replaced:
            out_lines.append(f"{kl}={value}")
        tmp = ini.with_name(f"{ini.name}.tmp.{os.getpid()}")
        tmp.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
        os.replace(tmp, ini)
        if kl == "panel_layout":
            (cfg_dir() / "panel_layout").write_text(value + "\n", encoding="utf-8")
        x11_fast.send_lunar_wm_action(6, display=display)
        x11_fast.send_lunar_panel_action(12, display=display)
        return {"ok": True, "key": kl, "value": value}
    return {"ok": False, "error": f"Unknown lunar_settings action: {action}"}


def lunar_desktop_tools(tool: str, action: str, args: dict[str, Any], display: str | None = None) -> dict[str, Any]:
    disp = resolve_display(display)
    t = tool.strip().lower()
    act = action.strip().lower()

    if t == "gemini_live":
        env_rt = os.environ.get("LUNAR_LIVE_TMP_DIR", "").strip()
        xdg_rt = os.environ.get("XDG_RUNTIME_DIR", "").strip()
        if env_rt:
            live_dir = Path(env_rt)
        elif xdg_rt and Path(xdg_rt).is_dir():
            live_dir = Path(xdg_rt)
        else:
            live_dir = Path("/tmp")
        state_p = live_dir / "lunar-live-state.json"
        cmd_p = live_dir / "lunar-live-cmd"

        def _state() -> dict[str, Any]:
            if state_p.exists():
                try:
                    return json.loads(state_p.read_text(encoding="utf-8"))
                except Exception:
                    pass
            return {"status": "not_running"}

        if act == "status":
            return {"ok": True, "state": _state()}
        cmap = {"start": "start_live", "stop": "stop_live", "toggle": "toggle_live", "toggle_vision": "toggle_vision"}
        if act in cmap:
            with cmd_p.open("a", encoding="utf-8") as fh:
                fh.write(cmap[act] + "\n")
            return {"ok": True, "sent": cmap[act], "state": _state()}
        if act == "send_prompt":
            p = " ".join(str(args.get("prompt", "")).splitlines()).strip()
            if not p:
                return {"ok": False, "error": "Missing prompt"}
            with cmd_p.open("a", encoding="utf-8") as fh:
                fh.write(f"prompt:{p}\n")
            return {"ok": True, "sent": "prompt", "prompt": p, "state": _state()}
        return {"ok": False, "error": f"Unknown gemini_live action: {act}"}

    if t == "connect":
        bin_p = find_lunar_bin("lunar-connect")
        cmd = [bin_p, act] + (["--json"] if act in {"status", "pair-info"} else [])
        r = run_cmd(cmd, timeout=6.0)
        try:
            return {"ok": r["ok"], **json.loads(r["stdout"])}
        except Exception:
            return {"ok": r["ok"], "stdout": r["stdout"], "error": r["stderr"]}

    if t == "sandbox":
        bin_p = find_lunar_bin("lunar-sandbox")
        cmd = [bin_p, act]
        if act in {"scenarios", "status"}:
            cmd.append("--json")
        if act == "scenarios" and args.get("latest_only"):
            cmd.append("--latest-only")
        if act in {"start", "run", "reset"} and args.get("monitors"):
            cmd += ["--monitors", str(int(args["monitors"]))]
        if act == "start" and args.get("scenario"):
            cmd += ["--scenario", str(args["scenario"])]
        if act == "run" and args.get("scenario"):
            cmd.append(str(args["scenario"]))
        r = run_cmd(cmd, timeout=12.0)
        try:
            return {"ok": r["ok"], **json.loads(r["stdout"])}
        except Exception:
            return {"ok": r["ok"], "stdout": r["stdout"], "error": r["stderr"]}

    if t == "capture":
        bin_p = find_lunar_bin("lunar-capture")
        if act in {"area", "record-area", "record"}:
            proc = subprocess.Popen(
                [bin_p, act],
                env=build_env(display=disp),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
            return {"ok": True, "mode": act, "pid": proc.pid, "launched": True}
        r = run_cmd([bin_p, act], display=disp, timeout=10.0)
        return {"ok": r["ok"], "mode": act, "stdout": r["stdout"], "error": r["stderr"]}

    if t == "notify":
        title = str(args.get("title", "Lunar DE"))
        body = str(args.get("body", ""))
        urgency = str(args.get("urgency", "normal"))
        r = run_cmd(["notify-send", "-u", urgency, title, body], display=disp, timeout=3.0)
        return {"ok": r["ok"], "title": title, "error": r["stderr"] if not r["ok"] else None}

    return {"ok": False, "error": f"Unknown lunar_desktop_tools target: {tool}"}


# ---------------------------------------------------------------------------
# System, Telemetry, Processes, Services, Files, Shell & Power
# ---------------------------------------------------------------------------

def system_stats(display: str | None = None) -> dict[str, Any]:
    disp = resolve_display(display)
    disk = shutil.disk_usage("/")
    mem_info: dict[str, Any] = {}
    try:
        for line in Path("/proc/meminfo").read_text(encoding="utf-8", errors="ignore").splitlines():
            parts = line.split()
            if len(parts) >= 2 and parts[0] in {"MemTotal:", "MemAvailable:", "SwapTotal:", "SwapFree:"}:
                mem_info[parts[0].rstrip(":")] = round(int(parts[1]) / (1024 * 1024), 2)
    except OSError:
        pass
    load = os.getloadavg() if hasattr(os, "getloadavg") else (0.0, 0.0, 0.0)
    return {
        "ok": True,
        "display": disp,
        "monitors": list_monitors(display=disp),
        "load_avg": [round(x, 2) for x in load],
        "memory_gb": mem_info,
        "disk_free_gb": round(disk.free / (1024**3), 1),
        "disk_total_gb": round(disk.total / (1024**3), 1),
        "audio": audio_control("status"),
    }


def system_control(action: str, args: dict[str, Any], display: str | None = None) -> dict[str, Any]:
    disp = resolve_display(display)
    act = action.strip().lower()

    if act == "stats":
        return system_stats(disp)

    if act == "shell":
        cmd = str(args.get("command", "")).strip()
        if not cmd:
            return {"ok": False, "error": "command is required"}
        timeout = max(1.0, min(120.0, float(args.get("timeout", 20.0))))
        if args.get("background"):
            proc = subprocess.Popen(
                ["/bin/sh", "-c", cmd],
                env=build_env(display=disp),
                cwd=args.get("cwd") or str(Path.home()),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
            return {"ok": True, "background": True, "pid": proc.pid}
        r = run_cmd(cmd, shell=True, cwd=args.get("cwd"), display=disp, timeout=timeout)
        return {
            "ok": r["ok"],
            "returncode": r["returncode"],
            "stdout": r["stdout"][:8000],
            "stderr": r["stderr"][:4000],
            "duration_ms": r["duration_ms"],
        }

    if act == "processes":
        r = run_cmd(["ps", "-u", str(os.getuid()), "-o", "pid=,%cpu=,%mem=,comm="], timeout=3.0)
        procs = []
        needle = str(args.get("query") or "").strip().lower()
        for ln in r["stdout"].splitlines():
            parts = ln.strip().split(None, 3)
            if len(parts) < 4:
                continue
            if needle and needle not in parts[3].lower():
                continue
            procs.append({"pid": int(parts[0]), "cpu": parts[1], "mem": parts[2], "name": parts[3]})
        return {"ok": r["ok"], "count": len(procs), "processes": procs[:60]}

    if act == "kill_process":
        protected = {"lunar-wm", "lunar-panel", "lunar-session", "xorg", "picom", "systemd", "dbus-daemon", "lunar-notify"}
        sig = signal.SIGKILL if args.get("force") else signal.SIGTERM
        killed: list[int] = []
        if args.get("pid") is not None:
            p = int(args["pid"])
            if p <= 1 or p == os.getpid():
                return {"ok": False, "error": f"Refusing to terminate PID {p}"}
            try:
                comm = Path(f"/proc/{p}/comm").read_text(encoding="utf-8", errors="ignore").strip().lower()
            except OSError:
                comm = ""
            if comm in protected:
                return {"ok": False, "error": f"Refusing to terminate protected daemon '{comm}'"}
            os.kill(p, sig)
            killed.append(p)
        elif args.get("name"):
            needle = str(args["name"]).strip().lower()
            r = run_cmd(["ps", "-u", str(os.getuid()), "-o", "pid=,comm="], timeout=3.0)
            for ln in r["stdout"].splitlines():
                parts = ln.split(None, 1)
                if len(parts) < 2:
                    continue
                p, comm = int(parts[0]), parts[1].strip().lower()
                if p <= 1 or p == os.getpid() or comm in protected:
                    continue
                if comm == needle or (len(needle) >= 3 and needle in comm):
                    try:
                        os.kill(p, sig)
                        killed.append(p)
                    except OSError:
                        pass
        return {"ok": True, "killed": killed}

    if act == "services":
        sub = str(args.get("service_action", "status")).lower()
        unit = str(args.get("unit", "")).strip()
        cmd = ["systemctl", "--user"] if args.get("user", True) else ["systemctl"]
        if sub == "list":
            r = run_cmd(cmd + ["list-units", "--type=service", "--no-pager", "--plain"], timeout=4.0)
            return {"ok": r["ok"], "output": r["stdout"][:5000]}
        if not unit:
            return {"ok": False, "error": "unit is required"}
        if sub in {"status", "start", "stop", "restart"}:
            r = run_cmd(cmd + [sub, unit], timeout=8.0)
            return {"ok": r["ok"], "unit": unit, "output": (r["stdout"] or r["stderr"])[:3000]}
        return {"ok": False, "error": f"Unknown service_action: {sub}"}

    if act == "network":
        ips = run_cmd(["hostname", "-I"], timeout=2.0)["stdout"]
        nm = run_cmd(["nmcli", "-t", "-f", "NAME,TYPE,DEVICE", "con", "show", "--active"], timeout=3.0)["stdout"]
        return {"ok": True, "ips": ips.split(), "connections": nm.splitlines()}

    if act == "files_list":
        target = Path(str(args.get("path") or Path.home())).expanduser()
        if not target.exists():
            return {"ok": False, "error": f"Path not found: {target}"}
        items = []
        for p in sorted(target.iterdir())[:120]:
            items.append({"name": p.name, "dir": p.is_dir(), "size": p.stat().st_size if p.is_file() else None})
        return {"ok": True, "path": str(target), "count": len(items), "items": items}

    if act == "file_trash":
        target = str(args.get("path", "")).strip()
        if not target or not Path(target).exists():
            return {"ok": False, "error": f"Path not found: {target}"}
        r = run_cmd(["gio", "trash", target], timeout=5.0)
        return {"ok": r["ok"], "trashed": target, "error": r["stderr"] if not r["ok"] else None}

    if act == "open_path":
        target = str(args.get("path", "")).strip()
        if not target:
            return {"ok": False, "error": "path is required"}
        subprocess.Popen(["xdg-open", target], env=build_env(display=disp), stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        return {"ok": True, "opened": target}

    if act == "audit_log":
        limit = max(1, min(100, int(args.get("limit", 25))))
        if not AUDIT_LOG_PATH.exists():
            return {"ok": True, "entries": []}
        lines = AUDIT_LOG_PATH.read_text(encoding="utf-8", errors="ignore").splitlines()[-limit:]
        return {"ok": True, "entries": [json.loads(ln) for ln in lines if ln.strip()]}

    if act in {"lock", "suspend", "reboot", "shutdown", "logout"}:
        if act == "lock":
            r = run_cmd([find_lunar_bin("lunar-lock")], display=disp, timeout=3.0)
            return {"ok": r["ok"], "action": "lock"}
        if not args.get("confirm"):
            return {"ok": False, "error": f"Action '{act}' requires confirm=true"}
        if act == "logout":
            x11_fast.send_lunar_wm_action(1, display=disp)
            return {"ok": True, "action": "logout"}
        cmd_map = {"suspend": ["systemctl", "suspend"], "reboot": ["systemctl", "reboot"], "shutdown": ["systemctl", "poweroff"]}
        r = run_cmd(cmd_map[act], timeout=5.0)
        return {"ok": r["ok"], "action": act, "error": r["stderr"] if not r["ok"] else None}

    return {"ok": False, "error": f"Unknown system_control action: {action}"}


# ---------------------------------------------------------------------------
# Fallback Screenshot (only for canvas/3D/game apps without AT-SPI2)
# ---------------------------------------------------------------------------

def take_screenshot(
    *,
    monitor: str | int | None = None,
    window: str | None = None,
    grid: bool = False,
    grid_step: int = 100,
    show_cursor: bool = False,
    fmt: str = "png",
    quality: int = 85,
    max_width: int = 1400,
    include_image: bool = True,
    output_path: str | None = None,
    display: str | None = None,
) -> dict[str, Any]:
    t0 = time.monotonic()
    disp = resolve_display(display)
    cap_dir = ensure_capture_dir()
    raw_path = cap_dir / f"raw-{int(time.time() * 1000)}.png"
    origin_x, origin_y = 0, 0
    region: tuple[int, int, int, int] | None = None

    if window:
        info = x11_fast.resolve_window(window, display=disp)
        if not info or not info.get("geometry"):
            return {"ok": False, "error": f"Window not found: {window}"}
        g = info["geometry"]
        region = (g["x"], g["y"], g["width"], g["height"])
        origin_x, origin_y = g["x"], g["y"]
    elif monitor is not None and str(monitor).strip() != "":
        mon = resolve_monitor(monitor, display=disp)
        if not mon:
            return {"ok": False, "error": f"Monitor not found: {monitor}"}
        region = (mon["x"], mon["y"], mon["width"], mon["height"])
        origin_x, origin_y = mon["x"], mon["y"]

    backend = ""
    if has_cmd("maim"):
        cmd = ["maim", "-u"]
        if region:
            cmd += ["-g", f"{region[2]}x{region[3]}+{region[0]}+{region[1]}"]
        cmd.append(str(raw_path))
        if run_cmd(cmd, display=disp, timeout=8.0)["ok"] and raw_path.exists():
            backend = "maim"
    if not backend and has_cmd("ffmpeg"):
        if region:
            rx, ry, rw, rh = region
            grab = f"{disp}+{rx},{ry}"
            dim = f"{rw}x{rh}"
        else:
            mons = list_monitors(display=disp)
            if mons:
                rx = min(m["x"] for m in mons)
                ry = min(m["y"] for m in mons)
                rw = max(m["x"] + m["width"] for m in mons) - rx
                rh = max(m["y"] + m["height"] for m in mons) - ry
                grab = f"{disp}+{rx},{ry}"
                dim = f"{rw}x{rh}"
            else:
                grab = disp
                dim = "1920x1080"
        r = run_cmd(["ffmpeg", "-y", "-loglevel", "error", "-video_size", dim, "-f", "x11grab", "-i", grab, "-vframes", "1", str(raw_path)], display=disp, timeout=10.0)
        if r["ok"] and raw_path.exists():
            backend = "ffmpeg"

    if not backend:
        return {"ok": False, "error": "No screenshot backend succeeded (need maim or ffmpeg)"}

    ext = "jpg" if fmt.lower() == "jpeg" else "png"
    final_path = Path(output_path).expanduser() if output_path else (cap_dir / f"shot-{int(time.time())}.{ext}")
    final_path.parent.mkdir(parents=True, exist_ok=True)
    inline_b64 = ""
    w, h = 0, 0

    try:
        from PIL import Image, ImageDraw

        with Image.open(raw_path) as im:
            im = im.convert("RGB")
            w, h = im.size
            if grid or show_cursor:
                draw = ImageDraw.Draw(im)
                if grid:
                    step = max(40, int(grid_step))
                    for gx in range(0, w, step):
                        draw.line([(gx, 0), (gx, h)], fill=(56, 189, 248))
                        draw.text((gx + 3, 2), str(origin_x + gx), fill=(56, 189, 248))
                    for gy in range(0, h, step):
                        draw.line([(0, gy), (w, gy)], fill=(56, 189, 248))
                        draw.text((2, gy + 2), str(origin_y + gy), fill=(56, 189, 248))
                if show_cursor:
                    cur = x11_fast.get_cursor(disp)
                    if cur.get("ok"):
                        cx, cy = cur["x"] - origin_x, cur["y"] - origin_y
                        if 0 <= cx < w and 0 <= cy < h:
                            draw.line([(cx - 12, cy), (cx + 12, cy)], fill=(251, 113, 133), width=2)
                            draw.line([(cx, cy - 12), (cx, cy + 12)], fill=(251, 113, 133), width=2)
            save_fmt = "JPEG" if ext == "jpg" else "PNG"
            save_kw: dict[str, Any] = {"quality": max(20, min(95, int(quality)))} if save_fmt == "JPEG" else {}
            im.save(final_path, format=save_fmt, **save_kw)
            if include_image:
                inl = im
                if max_width > 0 and w > max_width:
                    nh = max(1, int(h * (max_width / w)))
                    inl = im.resize((max_width, nh))
                buf = io.BytesIO()
                inl.save(buf, format=save_fmt, **save_kw)
                inline_b64 = base64.b64encode(buf.getvalue()).decode("ascii")
    except Exception:
        shutil.copyfile(raw_path, final_path)
        if include_image:
            inline_b64 = base64.b64encode(final_path.read_bytes()).decode("ascii")
    finally:
        raw_path.unlink(missing_ok=True)

    res: dict[str, Any] = {
        "ok": True,
        "path": str(final_path),
        "backend": backend,
        "width": w,
        "height": h,
        "origin_x": origin_x,
        "origin_y": origin_y,
        "duration_ms": round((time.monotonic() - t0) * 1000, 1),
        "note": "Prefer ui_snapshot / ui_click (AT-SPI2) over screenshots whenever possible.",
    }
    if include_image and inline_b64:
        res["_inline_image"] = {"data": inline_b64, "mimeType": "image/jpeg" if ext == "jpg" else "image/png"}
    return res
