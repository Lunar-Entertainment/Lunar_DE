# Lunar DE & Accessibility PC Control (`lunar-de` MCP v2.0)

Unified high-speed Antigravity plugin combining Lunar DE shell control and general PC automation in one MCP server:

- **Persistent AT-SPI2 worker** (`scripts/backends/a11y_worker.py`): keeps PyGObject/Atspi warm in memory with `[e1]`, `[e2]` live refs for millisecond semantic UI inspection and direct `DoAction` / `EditableText` execution — **no screenshots needed** for standard apps.
- **Persistent in-process `libX11` + `libXtst` backend** (`scripts/backends/x11_fast.py`): ~1–3 ms window listing, snapping, workspace switching, cursor queries, and input.
- **Consolidated audio, media, clipboard, files, shell, telemetry, and Lunar DE tools** (`scripts/backends/media_sys.py`).
- **Opt-in screenshot fallback** (`take_screenshot`) only for raw canvases/games or explicit image requests.
