# Lunar DE Unified Accessibility-First Control Rules

- Use the single unified **`lunar-de`** MCP server (v2.0) for desktop, app, window, input, audio, media, system, and Lunar DE shell control.
- **Accessibility-first (do NOT take screenshots by default)**: inspect UI with `get_context` or `ui_snapshot` (AT-SPI2 compact refs `[e1]`, `[e2]`), then act with `ui_click`, `ui_set_text`, `ui_action`, `ui_wait_for`, or `ui_batch`.
- Use `take_screenshot` **only** when a window exposes no accessible UI (games, raw canvas/3D viewports) or when the user explicitly requests a screenshot.
- Always ask the user before closing unsaved windows, killing critical processes, stopping system services, permanently deleting files, or passing `confirm=true` to `logout`/`suspend`/`reboot`/`shutdown`.
