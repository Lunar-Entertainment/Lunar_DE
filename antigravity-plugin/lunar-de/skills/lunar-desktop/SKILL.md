---
name: lunar-desktop
description: Control the user's Linux PC and Lunar DE desktop environment via the unified high-speed lunar-de MCP server (AT-SPI2 accessibility tree, direct widget click/type, in-process X11 window/workspace/input control, audio/media, system stats, files, shell, wallpapers, bar layouts, and Gemini Live).
---

# Lunar DE & Accessibility PC Control (`lunar-de` v2.0)

Use the unified **`lunar-de`** MCP server for all desktop, application, window, input, audio, media, system, and Lunar DE shell tasks.

## Accessibility-First Fast Loop (Skip Screenshots!)

1. **Perceive via text, not images**:
   - Call `get_context` for a fast one-shot snapshot (active window, open windows, monitors, workspace, cursor, AT-SPI2 apps, audio, media).
   - Call `ui_snapshot` (`scope="active"`, `only_interactive=true`) to inspect semantic UI controls as compact refs like `[e1] push button "Save" (1420,92) {click}` in milliseconds.
2. **Act directly through AT-SPI2**:
   - Call `ui_click(ref="e1")` (or semantic `query`/`role`) to fire the control's `DoAction` directly without guessing pixels or taking screenshots.
   - Call `ui_set_text(ref="e2", text="...", enter=true)` to write directly via `EditableText`.
   - Call `ui_action` (`focus`, `toggle`, `expand`, `scroll_to`, `get_value`, `set_value`) for specialized controls.
   - Call `ui_wait_for` (`exists`, `gone`, `focused`, `text_contains`) instead of blind sleeps.
   - Chain multi-step deterministic flows in a single call with `ui_batch`.
3. **Screenshot only as a fallback**:
   - Call `take_screenshot` **only** when AT-SPI2 exposes no useful controls (fullscreen games, raw WebGL/OpenGL canvases, custom-drawn viewports) or when the user explicitly asks to see a screenshot.

## Tool Groups (22 Unified Tools)

| Domain | Tools |
| :--- | :--- |
| **Accessibility UI** | `ui_snapshot`, `ui_click`, `ui_set_text`, `ui_action`, `ui_wait_for`, `ui_batch` |
| **Windows & Context** | `get_context`, `list_windows`, `window_action`, `switch_workspace`, `move_window_to_workspace`, `launch_app` |
| **Input & Clipboard** | `send_input` (in-process `libXtst`, or background `lunar-win` when `target` is set), `clipboard` |
| **Audio & Media** | `audio_control` (master/mic/devices/per-app streams), `media_control` (MPRIS) |
| **Lunar DE Shell** | `set_wallpaper`, `set_bar_layout`, `lunar_settings`, `lunar_desktop_tools` (`gemini_live`, `connect`, `sandbox`, `capture`, `notify`) |
| **System & Files** | `system_control` (`stats`, `shell`, `processes`, `kill_process`, `services`, `network`, `files_list`, `file_trash`, `open_path`, `audit_log`, `lock`, power) |
| **Visual Fallback** | `take_screenshot` |

## Safety

- Ask the user before closing windows with unsaved work, killing critical processes, stopping system services, deleting files permanently, or passing `confirm=true` to `logout`/`suspend`/`reboot`/`shutdown`.
- Prefer `system_control(action="file_trash", path=...)` over destructive removal.
- Do not expose sensitive clipboard text or credentials unless relevant to the user's request.
