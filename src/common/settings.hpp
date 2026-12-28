#pragma once

#include <X11/keysym.h>
#include <xcb/xcb.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace lunar {

struct LunarSettings {
    std::string panel_layout = "top";      // top, taskbar, taskbar-top, floating-dock, classic-bottom, compact-bottom
    std::string accent_color = "sky";      // sky, blue, indigo, violet, emerald, rose, amber, cyan
    bool clock_24h = true;
    bool clock_show_date = true;
    bool clock_show_seconds = false;
    int panel_opacity = 74;                // 55..95
    bool panel_live_wallpaper_style = true;
    bool show_desktop_icons = true;
    int desktop_icon_size = 48;            // 36..64
    bool show_desktop_clock = false;
    int wallpaper_cycle_seconds = 15;      // 5..3600
    int wallpaper_fade_ms = 550;           // 0..2000
    bool show_window_borders = true;
    int window_border_width = 2;           // 1..4
    bool show_window_titlebars = true;
    bool windows_cover_taskbar = false;    // allow non-fullscreen windows to cover taskbar
    bool hide_taskbar = false;             // completely remove taskbar (requires super_opens_fullscreen_grid)
    bool separate_open_windows = false;    // show all open windows separately next to pinned apps
    bool window_animations = true;
    int workspaces = 4;                    // 1..unlimited (dynamic)
    bool super_opens_fullscreen_grid = false;

    bool effective_hide_taskbar() const noexcept {
        return hide_taskbar && super_opens_fullscreen_grid;
    }
    bool live_wallpaper_enabled = false;
    std::string live_wallpaper_source;     // preset id or file/URL
    std::string live_wallpaper_engine = "auto"; // auto, gl, mpv, webkit
    bool live_wallpaper_mute = true;
    bool live_wallpaper_pause_fullscreen = true;
    int live_wallpaper_fps = 30;           // 0 (unlimited), 24, 30, 60
    int live_wallpaper_scale = 100;        // 75 (Eco 0.75x), 100 (Native 1.0x)
    std::string terminal_theme = "midnight"; // midnight, aurora, cyber, ember, frost
    int terminal_opacity = 92;             // 75..100
    std::string cursor_theme = "Lunar-Midnight";
    int cursor_size = 24;                  // 16..64
    bool connect_enabled = false;
    int connect_port = 17161;              // 1024..65535
    std::string connect_remote_url;        // optional custom HTTPS/Funnel URL
    bool adaptive_wallpaper_colors = false;
    bool adaptive_cursor_sync = false;
    bool auto_game_mode = true;
    bool game_mode_pause_live_wallpaper = true;
    bool game_mode_silence_notifications = true;
    bool game_mode_pause_compositor = false;

    std::string shortcut_terminal = "Super+Return";
    std::string shortcut_run_dialog = "Alt+F2";
    std::string shortcut_app_menu = "Super+Space";
    std::string shortcut_apps_grid = "Super+Shift+A";
    std::string shortcut_settings = "Super+I";
    std::string shortcut_gemini_live = "Super+Shift+G";
    std::string shortcut_background_apps = "Ctrl+Shift+Escape";
    std::string shortcut_screenshot_area = "Super+Shift+S";
    std::string shortcut_record_screen = "Super+Shift+R";
    std::string shortcut_close_window = "Alt+F4";
    std::string shortcut_close_window_alt = "Super+Q";
    std::string shortcut_cycle_windows = "Alt+Tab";
    std::string shortcut_maximize = "Super+Up";
    std::string shortcut_restore = "Super+Down";
    std::string shortcut_toggle_maximize = "Super+M";
    std::string shortcut_fullscreen = "Super+F";
    std::string shortcut_snap_left = "Super+Left";
    std::string shortcut_snap_right = "Super+Right";
    std::string shortcut_workspace_1 = "Super+1";
    std::string shortcut_workspace_2 = "Super+2";
    std::string shortcut_workspace_3 = "Super+3";
    std::string shortcut_workspace_4 = "Super+4";
    std::string shortcut_workspace_5 = "Super+5";
    std::string shortcut_workspace_6 = "Super+6";
    std::string shortcut_workspace_7 = "Super+7";
    std::string shortcut_workspace_8 = "Super+8";
    std::string shortcut_workspace_9 = "Super+9";
    std::string shortcut_move_workspace_1 = "Super+Shift+1";
    std::string shortcut_move_workspace_2 = "Super+Shift+2";
    std::string shortcut_move_workspace_3 = "Super+Shift+3";
    std::string shortcut_move_workspace_4 = "Super+Shift+4";
    std::string shortcut_move_workspace_5 = "Super+Shift+5";
    std::string shortcut_move_workspace_6 = "Super+Shift+6";
    std::string shortcut_move_workspace_7 = "Super+Shift+7";
    std::string shortcut_move_workspace_8 = "Super+Shift+8";
    std::string shortcut_move_workspace_9 = "Super+Shift+9";
    std::string shortcut_workspace_prev = "Super+Ctrl+Left";
    std::string shortcut_workspace_next = "Super+Ctrl+Right";
    std::string shortcut_exit_wm = "Super+Escape";
};

struct ShortcutFieldDesc {
    const char* ini_key;
    std::string LunarSettings::* member;
};

inline constexpr std::array<ShortcutFieldDesc, 39> kShortcutFields = {{
    {"shortcut_terminal", &LunarSettings::shortcut_terminal},
    {"shortcut_run_dialog", &LunarSettings::shortcut_run_dialog},
    {"shortcut_app_menu", &LunarSettings::shortcut_app_menu},
    {"shortcut_apps_grid", &LunarSettings::shortcut_apps_grid},
    {"shortcut_settings", &LunarSettings::shortcut_settings},
    {"shortcut_gemini_live", &LunarSettings::shortcut_gemini_live},
    {"shortcut_background_apps", &LunarSettings::shortcut_background_apps},
    {"shortcut_screenshot_area", &LunarSettings::shortcut_screenshot_area},
    {"shortcut_record_screen", &LunarSettings::shortcut_record_screen},
    {"shortcut_close_window", &LunarSettings::shortcut_close_window},
    {"shortcut_close_window_alt", &LunarSettings::shortcut_close_window_alt},
    {"shortcut_cycle_windows", &LunarSettings::shortcut_cycle_windows},
    {"shortcut_maximize", &LunarSettings::shortcut_maximize},
    {"shortcut_restore", &LunarSettings::shortcut_restore},
    {"shortcut_toggle_maximize", &LunarSettings::shortcut_toggle_maximize},
    {"shortcut_fullscreen", &LunarSettings::shortcut_fullscreen},
    {"shortcut_snap_left", &LunarSettings::shortcut_snap_left},
    {"shortcut_snap_right", &LunarSettings::shortcut_snap_right},
    {"shortcut_workspace_1", &LunarSettings::shortcut_workspace_1},
    {"shortcut_workspace_2", &LunarSettings::shortcut_workspace_2},
    {"shortcut_workspace_3", &LunarSettings::shortcut_workspace_3},
    {"shortcut_workspace_4", &LunarSettings::shortcut_workspace_4},
    {"shortcut_workspace_5", &LunarSettings::shortcut_workspace_5},
    {"shortcut_workspace_6", &LunarSettings::shortcut_workspace_6},
    {"shortcut_workspace_7", &LunarSettings::shortcut_workspace_7},
    {"shortcut_workspace_8", &LunarSettings::shortcut_workspace_8},
    {"shortcut_workspace_9", &LunarSettings::shortcut_workspace_9},
    {"shortcut_move_workspace_1", &LunarSettings::shortcut_move_workspace_1},
    {"shortcut_move_workspace_2", &LunarSettings::shortcut_move_workspace_2},
    {"shortcut_move_workspace_3", &LunarSettings::shortcut_move_workspace_3},
    {"shortcut_move_workspace_4", &LunarSettings::shortcut_move_workspace_4},
    {"shortcut_move_workspace_5", &LunarSettings::shortcut_move_workspace_5},
    {"shortcut_move_workspace_6", &LunarSettings::shortcut_move_workspace_6},
    {"shortcut_move_workspace_7", &LunarSettings::shortcut_move_workspace_7},
    {"shortcut_move_workspace_8", &LunarSettings::shortcut_move_workspace_8},
    {"shortcut_move_workspace_9", &LunarSettings::shortcut_move_workspace_9},
    {"shortcut_workspace_prev", &LunarSettings::shortcut_workspace_prev},
    {"shortcut_workspace_next", &LunarSettings::shortcut_workspace_next},
    {"shortcut_exit_wm", &LunarSettings::shortcut_exit_wm},
}};

struct ParsedShortcut {
    uint16_t mods = 0;
    xcb_keysym_t keysym = 0;
    bool valid = false;
};

inline std::filesystem::path lunar_config_dir() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg) / "lunar-de";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config" / "lunar-de";
    }
    return {};
}

namespace detail {

inline std::string trim_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

inline std::string lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

inline bool parse_bool_val(const std::string& raw, bool fallback) {
    const std::string v = lower_ascii(trim_ws(raw));
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    return fallback;
}

inline int parse_int_val(const std::string& raw, int fallback, int lo, int hi) {
    try {
        size_t idx = 0;
        const std::string t = trim_ws(raw);
        if (t.empty()) return fallback;
        int val = std::stoi(t, &idx);
        if (idx == 0) return fallback;
        return std::clamp(val, lo, hi);
    } catch (...) {
        return fallback;
    }
}

} // namespace detail

inline std::string normalize_panel_layout(std::string v) {
    v = detail::lower_ascii(detail::trim_ws(v));
    if (v == "top" || v == "taskbar" || v == "taskbar-top" ||
        v == "floating-dock" || v == "classic-bottom" || v == "compact-bottom") {
        return v;
    }
    return "top";
}

inline std::string normalize_accent_color(std::string v) {
    v = detail::lower_ascii(detail::trim_ws(v));
    if (v == "sky" || v == "blue" || v == "indigo" || v == "violet" ||
        v == "emerald" || v == "rose" || v == "amber" || v == "cyan") {
        return v;
    }
    return "sky";
}

inline std::string normalize_live_engine(std::string v) {
    v = detail::lower_ascii(detail::trim_ws(v));
    if (v == "auto" || v == "gl" || v == "mpv" || v == "webkit") {
        return v;
    }
    return "auto";
}

inline int normalize_live_fps(int v) noexcept {
    if (v == 0 || v == 24 || v == 30 || v == 60) return v;
    if (v < 0) return 0;
    if (v <= 24) return 24;
    if (v <= 45) return 30;
    return 60;
}

inline int normalize_live_scale(int v) noexcept {
    return (v <= 85) ? 75 : 100;
}

inline std::string normalize_terminal_theme(std::string v) {
    v = detail::lower_ascii(detail::trim_ws(v));
    if (v == "midnight" || v == "aurora" || v == "cyber" || v == "solar" || v == "ember" || v == "frost") {
        return v;
    }
    return "midnight";
}

inline uint32_t accent_primary_rgb(const std::string& name) {
    const std::string k = detail::lower_ascii(name);
    if (k == "blue") return 0x3b82f6;
    if (k == "indigo") return 0x818cf8;
    if (k == "violet") return 0xa78bfa;
    if (k == "emerald") return 0x34d399;
    if (k == "rose") return 0xf43f5e;
    if (k == "amber") return 0xf59e0b;
    if (k == "cyan") return 0x22d3ee;
    return 0x38bdf8; // sky
}

inline uint32_t accent_fill_rgb(const std::string& name) {
    const std::string k = detail::lower_ascii(name);
    if (k == "blue") return 0x2563eb;
    if (k == "indigo") return 0x4f46e5;
    if (k == "violet") return 0x7c3aed;
    if (k == "emerald") return 0x059669;
    if (k == "rose") return 0xe11d48;
    if (k == "amber") return 0xd97706;
    if (k == "cyan") return 0x0891b2;
    return 0x0284c7; // sky
}

inline uint32_t accent_tint_rgb(const std::string& name) {
    const std::string k = detail::lower_ascii(name);
    if (k == "blue") return 0x1e3a5f;
    if (k == "indigo") return 0x232559;
    if (k == "violet") return 0x2e1f54;
    if (k == "emerald") return 0x0d382c;
    if (k == "rose") return 0x4a1728;
    if (k == "amber") return 0x452a0e;
    if (k == "cyan") return 0x0e3645;
    return 0x172e4d; // sky
}

inline xcb_keysym_t lookup_named_keysym(const std::string& tok) {
    if (tok.size() == 1) {
        const unsigned char ch = static_cast<unsigned char>(tok[0]);
        if (ch >= 'a' && ch <= 'z') return XK_a + (ch - 'a');
        if (ch >= '0' && ch <= '9') return XK_0 + (ch - '0');
    }
    if (tok.size() >= 2 && tok[0] == 'f') {
        bool digits = true;
        for (size_t i = 1; i < tok.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(tok[i]))) { digits = false; break; }
        }
        if (digits && tok.size() <= 3) {
            try {
                const int fn = std::stoi(tok.substr(1));
                if (fn >= 1 && fn <= 12) return static_cast<xcb_keysym_t>(XK_F1 + (fn - 1));
            } catch (...) {
            }
        }
    }
    struct KeyEntry { const char* name; xcb_keysym_t sym; };
    static constexpr std::array<KeyEntry, 37> kTable = {{
        {"return", XK_Return},
        {"enter", XK_Return},
        {"escape", XK_Escape},
        {"esc", XK_Escape},
        {"tab", XK_Tab},
        {"iso_left_tab", XK_Tab},
        {"space", XK_space},
        {"backspace", XK_BackSpace},
        {"delete", XK_Delete},
        {"del", XK_Delete},
        {"insert", XK_Insert},
        {"ins", XK_Insert},
        {"home", XK_Home},
        {"end", XK_End},
        {"page_up", XK_Page_Up},
        {"prior", XK_Page_Up},
        {"page_down", XK_Page_Down},
        {"next", XK_Page_Down},
        {"left", XK_Left},
        {"right", XK_Right},
        {"up", XK_Up},
        {"down", XK_Down},
        {"print", XK_Print},
        {"printscreen", XK_Print},
        {"sys_req", XK_Print},
        {"pause", XK_Pause},
        {"menu", XK_Menu},
        {"minus", XK_minus},
        {"equal", XK_equal},
        {"bracketleft", XK_bracketleft},
        {"bracketright", XK_bracketright},
        {"semicolon", XK_semicolon},
        {"apostrophe", XK_apostrophe},
        {"comma", XK_comma},
        {"period", XK_period},
        {"slash", XK_slash},
        {"backslash", XK_backslash},
    }};
    for (const auto& entry : kTable) {
        if (tok == entry.name) return entry.sym;
    }
    if (tok == "grave") return XK_grave;
    return 0;
}

inline ParsedShortcut parse_shortcut_spec(const std::string& raw) {
    ParsedShortcut out;
    const std::string trimmed = detail::lower_ascii(detail::trim_ws(raw));
    if (trimmed.empty() || trimmed == "disabled" || trimmed == "none") return out;

    size_t start = 0;
    std::string key_tok;
    while (start <= trimmed.size()) {
        const size_t plus = trimmed.find('+', start);
        const std::string part = detail::trim_ws(
            plus == std::string::npos ? trimmed.substr(start)
                                      : trimmed.substr(start, plus - start));
        if (!part.empty()) {
            if (part == "super" || part == "mod4" || part == "meta") {
                out.mods |= XCB_MOD_MASK_4;
            } else if (part == "alt" || part == "mod1") {
                out.mods |= XCB_MOD_MASK_1;
            } else if (part == "ctrl" || part == "control") {
                out.mods |= XCB_MOD_MASK_CONTROL;
            } else if (part == "shift") {
                out.mods |= XCB_MOD_MASK_SHIFT;
            } else {
                key_tok = part;
            }
        }
        if (plus == std::string::npos) break;
        start = plus + 1;
    }

    if (key_tok.empty()) return ParsedShortcut{};
    out.keysym = lookup_named_keysym(key_tok);
    out.valid = (out.keysym != 0);
    return out;
}

inline LunarSettings load_lunar_settings() {
    LunarSettings s;
    const std::filesystem::path dir = lunar_config_dir();
    if (dir.empty()) return s;

    bool has_layout_in_ini = false;
    {
        std::ifstream in(dir / "settings.ini");
        std::string line;
        while (std::getline(in, line)) {
            line = detail::trim_ws(line);
            if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = detail::lower_ascii(detail::trim_ws(line.substr(0, eq)));
            const std::string v = detail::trim_ws(line.substr(eq + 1));

            if (k == "panel_layout") {
                s.panel_layout = normalize_panel_layout(v);
                has_layout_in_ini = true;
            } else if (k == "accent_color") {
                s.accent_color = normalize_accent_color(v);
            } else if (k == "clock_24h") {
                s.clock_24h = detail::parse_bool_val(v, s.clock_24h);
            } else if (k == "clock_show_date") {
                s.clock_show_date = detail::parse_bool_val(v, s.clock_show_date);
            } else if (k == "clock_show_seconds") {
                s.clock_show_seconds = detail::parse_bool_val(v, s.clock_show_seconds);
            } else if (k == "panel_opacity") {
                s.panel_opacity = detail::parse_int_val(v, s.panel_opacity, 55, 95);
            } else if (k == "panel_live_wallpaper_style") {
                s.panel_live_wallpaper_style = detail::parse_bool_val(v, s.panel_live_wallpaper_style);
            } else if (k == "show_desktop_icons") {
                s.show_desktop_icons = detail::parse_bool_val(v, s.show_desktop_icons);
            } else if (k == "desktop_icon_size") {
                s.desktop_icon_size = detail::parse_int_val(v, s.desktop_icon_size, 36, 64);
            } else if (k == "show_desktop_clock") {
                s.show_desktop_clock = detail::parse_bool_val(v, s.show_desktop_clock);
            } else if (k == "wallpaper_cycle_seconds") {
                s.wallpaper_cycle_seconds = detail::parse_int_val(v, s.wallpaper_cycle_seconds, 5, 3600);
            } else if (k == "wallpaper_fade_ms") {
                s.wallpaper_fade_ms = detail::parse_int_val(v, s.wallpaper_fade_ms, 0, 2000);
            } else if (k == "show_window_borders") {
                s.show_window_borders = detail::parse_bool_val(v, s.show_window_borders);
            } else if (k == "window_border_width") {
                s.window_border_width = detail::parse_int_val(v, s.window_border_width, 1, 4);
            } else if (k == "show_window_titlebars") {
                s.show_window_titlebars = detail::parse_bool_val(v, s.show_window_titlebars);
            } else if (k == "windows_cover_taskbar") {
                s.windows_cover_taskbar = detail::parse_bool_val(v, s.windows_cover_taskbar);
            } else if (k == "hide_taskbar") {
                s.hide_taskbar = detail::parse_bool_val(v, s.hide_taskbar);
            } else if (k == "separate_open_windows") {
                s.separate_open_windows = detail::parse_bool_val(v, s.separate_open_windows);
            } else if (k == "window_animations") {
                s.window_animations = detail::parse_bool_val(v, s.window_animations);
            } else if (k == "workspaces") {
                s.workspaces = detail::parse_int_val(v, s.workspaces, 1, 1000000);
            } else if (k == "super_opens_fullscreen_grid") {
                s.super_opens_fullscreen_grid = detail::parse_bool_val(v, s.super_opens_fullscreen_grid);
            } else if (k == "live_wallpaper_enabled") {
                s.live_wallpaper_enabled = detail::parse_bool_val(v, s.live_wallpaper_enabled);
            } else if (k == "live_wallpaper_source") {
                s.live_wallpaper_source = v;
            } else if (k == "live_wallpaper_engine") {
                s.live_wallpaper_engine = normalize_live_engine(v);
            } else if (k == "live_wallpaper_mute") {
                s.live_wallpaper_mute = detail::parse_bool_val(v, s.live_wallpaper_mute);
            } else if (k == "live_wallpaper_pause_fullscreen") {
                s.live_wallpaper_pause_fullscreen = detail::parse_bool_val(v, s.live_wallpaper_pause_fullscreen);
            } else if (k == "live_wallpaper_fps") {
                s.live_wallpaper_fps = normalize_live_fps(detail::parse_int_val(v, s.live_wallpaper_fps, 0, 144));
            } else if (k == "live_wallpaper_scale") {
                s.live_wallpaper_scale = normalize_live_scale(detail::parse_int_val(v, s.live_wallpaper_scale, 50, 100));
            } else if (k == "terminal_theme") {
                s.terminal_theme = normalize_terminal_theme(v);
            } else if (k == "terminal_opacity") {
                s.terminal_opacity = detail::parse_int_val(v, s.terminal_opacity, 55, 100);
            } else if (k == "cursor_theme") {
                if (!v.empty()) s.cursor_theme = v;
            } else if (k == "cursor_size") {
                s.cursor_size = detail::parse_int_val(v, s.cursor_size, 16, 64);
            } else if (k == "connect_enabled") {
                s.connect_enabled = detail::parse_bool_val(v, s.connect_enabled);
            } else if (k == "connect_port") {
                s.connect_port = detail::parse_int_val(v, s.connect_port, 1024, 65535);
            } else if (k == "connect_remote_url") {
                s.connect_remote_url = v;
            } else if (k == "adaptive_wallpaper_colors") {
                s.adaptive_wallpaper_colors = detail::parse_bool_val(v, s.adaptive_wallpaper_colors);
            } else if (k == "adaptive_cursor_sync") {
                s.adaptive_cursor_sync = detail::parse_bool_val(v, s.adaptive_cursor_sync);
            } else if (k == "auto_game_mode") {
                s.auto_game_mode = detail::parse_bool_val(v, s.auto_game_mode);
            } else if (k == "game_mode_pause_live_wallpaper") {
                s.game_mode_pause_live_wallpaper = detail::parse_bool_val(v, s.game_mode_pause_live_wallpaper);
            } else if (k == "game_mode_silence_notifications") {
                s.game_mode_silence_notifications = detail::parse_bool_val(v, s.game_mode_silence_notifications);
            } else if (k == "game_mode_pause_compositor") {
                s.game_mode_pause_compositor = detail::parse_bool_val(v, s.game_mode_pause_compositor);
            } else {
                for (const auto& sf : kShortcutFields) {
                    if (k == sf.ini_key) {
                        s.*(sf.member) = v;
                        break;
                    }
                }
            }
        }
    }

    if (!has_layout_in_ini) {
        std::ifstream lin(dir / "panel_layout");
        std::string lval;
        if (std::getline(lin, lval)) {
            s.panel_layout = normalize_panel_layout(lval);
        }
    }
    if (!s.super_opens_fullscreen_grid) {
        s.hide_taskbar = false;
    }
    return s;
}

inline bool save_lunar_settings(const LunarSettings& raw_in) {
    const std::filesystem::path dir = lunar_config_dir();
    if (dir.empty()) return false;

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    LunarSettings s = raw_in;
    s.panel_layout = normalize_panel_layout(s.panel_layout);
    s.accent_color = normalize_accent_color(s.accent_color);
    s.panel_opacity = std::clamp(s.panel_opacity, 55, 95);
    s.desktop_icon_size = std::clamp(s.desktop_icon_size, 36, 64);
    s.wallpaper_cycle_seconds = std::clamp(s.wallpaper_cycle_seconds, 5, 3600);
    s.wallpaper_fade_ms = std::clamp(s.wallpaper_fade_ms, 0, 2000);
    s.window_border_width = std::clamp(s.window_border_width, 1, 4);
    s.workspaces = std::max(1, s.workspaces);
    s.live_wallpaper_engine = normalize_live_engine(s.live_wallpaper_engine);
    s.live_wallpaper_fps = normalize_live_fps(s.live_wallpaper_fps);
    s.live_wallpaper_scale = normalize_live_scale(s.live_wallpaper_scale);
    s.terminal_theme = normalize_terminal_theme(s.terminal_theme);
    s.terminal_opacity = std::clamp(s.terminal_opacity, 55, 100);
    if (s.cursor_theme.empty()) s.cursor_theme = "Lunar-Midnight";
    s.cursor_size = std::clamp(s.cursor_size, 16, 64);
    s.connect_port = std::clamp(s.connect_port, 1024, 65535);
    if (!s.super_opens_fullscreen_grid) {
        s.hide_taskbar = false;
    }

    const std::filesystem::path ini_path = dir / "settings.ini";
    const std::filesystem::path tmp_path = dir / ("settings.ini.tmp." + std::to_string(getpid()));
    {
        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out.is_open()) return false;
        out << "panel_layout=" << s.panel_layout << '\n'
            << "accent_color=" << s.accent_color << '\n'
            << "clock_24h=" << (s.clock_24h ? "true" : "false") << '\n'
            << "clock_show_date=" << (s.clock_show_date ? "true" : "false") << '\n'
            << "clock_show_seconds=" << (s.clock_show_seconds ? "true" : "false") << '\n'
            << "panel_opacity=" << s.panel_opacity << '\n'
            << "panel_live_wallpaper_style="
            << (s.panel_live_wallpaper_style ? "true" : "false") << '\n'
            << "show_desktop_icons=" << (s.show_desktop_icons ? "true" : "false") << '\n'
            << "desktop_icon_size=" << s.desktop_icon_size << '\n'
            << "show_desktop_clock=" << (s.show_desktop_clock ? "true" : "false") << '\n'
            << "wallpaper_cycle_seconds=" << s.wallpaper_cycle_seconds << '\n'
            << "wallpaper_fade_ms=" << s.wallpaper_fade_ms << '\n'
            << "show_window_borders=" << (s.show_window_borders ? "true" : "false") << '\n'
            << "window_border_width=" << s.window_border_width << '\n'
            << "show_window_titlebars=" << (s.show_window_titlebars ? "true" : "false") << '\n'
            << "windows_cover_taskbar=" << (s.windows_cover_taskbar ? "true" : "false") << '\n'
            << "hide_taskbar=" << (s.hide_taskbar ? "true" : "false") << '\n'
            << "separate_open_windows=" << (s.separate_open_windows ? "true" : "false") << '\n'
            << "window_animations=" << (s.window_animations ? "true" : "false") << '\n'
            << "workspaces=" << s.workspaces << '\n'
            << "super_opens_fullscreen_grid="
            << (s.super_opens_fullscreen_grid ? "true" : "false") << '\n'
            << "live_wallpaper_enabled=" << (s.live_wallpaper_enabled ? "true" : "false") << '\n'
            << "live_wallpaper_source=" << s.live_wallpaper_source << '\n'
            << "live_wallpaper_engine=" << s.live_wallpaper_engine << '\n'
            << "live_wallpaper_mute=" << (s.live_wallpaper_mute ? "true" : "false") << '\n'
            << "live_wallpaper_pause_fullscreen="
            << (s.live_wallpaper_pause_fullscreen ? "true" : "false") << '\n'
            << "live_wallpaper_fps=" << s.live_wallpaper_fps << '\n'
            << "live_wallpaper_scale=" << s.live_wallpaper_scale << '\n'
            << "terminal_theme=" << s.terminal_theme << '\n'
            << "terminal_opacity=" << s.terminal_opacity << '\n'
            << "cursor_theme=" << s.cursor_theme << '\n'
            << "cursor_size=" << s.cursor_size << '\n'
            << "connect_enabled=" << (s.connect_enabled ? "true" : "false") << '\n'
            << "connect_port=" << s.connect_port << '\n'
            << "connect_remote_url=" << s.connect_remote_url << '\n'
            << "adaptive_wallpaper_colors=" << (s.adaptive_wallpaper_colors ? "true" : "false") << '\n'
            << "adaptive_cursor_sync=" << (s.adaptive_cursor_sync ? "true" : "false") << '\n'
            << "auto_game_mode=" << (s.auto_game_mode ? "true" : "false") << '\n'
            << "game_mode_pause_live_wallpaper="
            << (s.game_mode_pause_live_wallpaper ? "true" : "false") << '\n'
            << "game_mode_silence_notifications="
            << (s.game_mode_silence_notifications ? "true" : "false") << '\n'
            << "game_mode_pause_compositor="
            << (s.game_mode_pause_compositor ? "true" : "false") << '\n';
        for (const auto& sf : kShortcutFields) {
            out << sf.ini_key << '=' << s.*(sf.member) << '\n';
        }
        out.flush();
        if (out.fail()) {
            out.close();
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp_path, ini_path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }

    // Keep legacy panel_layout file synced for older scripts
    {
        std::ofstream lout(dir / "panel_layout", std::ios::trunc);
        if (lout.is_open()) {
            lout << s.panel_layout << '\n';
        }
    }
    return true;
}

} // namespace lunar
