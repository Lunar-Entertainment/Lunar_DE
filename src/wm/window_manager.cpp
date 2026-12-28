#include "wm/window_manager.hpp"
#include "common/image_utils.hpp"

#include <X11/keysym.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <set>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xcb/xcb_icccm.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace lunar {

namespace {
inline void trim_heap_pages() noexcept {
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}
constexpr uint16_t kMinClientWidth = 160;
constexpr uint16_t kMinClientHeight = 90;
constexpr uint16_t kDefaultClientWidth = 760;
constexpr uint16_t kDefaultClientHeight = 480;
constexpr uint16_t kTitlebarHeight = 28;
constexpr int kMaxCascadeSteps = 6;
constexpr int16_t kCascadeStepPx = 28;

// Titlebar button geometry (offsets from right edge of frame)
constexpr int kBtnSize = 18;
constexpr int kBtnGap = 8;
constexpr int kBtnRightPad = 10;

Rect union_rect_px(const Rect& a, const Rect& b) noexcept {
    const bool va = (a.width > 0 && a.height > 0);
    const bool vb = (b.width > 0 && b.height > 0);
    if (!va) return vb ? b : Rect{};
    if (!vb) return a;
    const int x0 = std::min<int>(a.x, b.x);
    const int y0 = std::min<int>(a.y, b.y);
    const int x1 = std::max<int>(a.x + a.width, b.x + b.width);
    const int y1 = std::max<int>(a.y + a.height, b.y + b.height);
    return Rect{
        static_cast<int16_t>(x0), static_cast<int16_t>(y0),
        static_cast<uint16_t>(std::max(0, x1 - x0)),
        static_cast<uint16_t>(std::max(0, y1 - y0))
    };
}

bool client_supports_protocol(xcb_connection_t* conn, xcb_window_t win,
                              xcb_atom_t wm_protocols_atom, xcb_atom_t proto) {
    if (!conn || win == XCB_WINDOW_NONE || wm_protocols_atom == XCB_ATOM_NONE ||
        proto == XCB_ATOM_NONE) {
        return false;
    }
    xcb_icccm_get_wm_protocols_reply_t protocols{};
    auto cookie = xcb_icccm_get_wm_protocols(conn, win, wm_protocols_atom);
    if (!xcb_icccm_get_wm_protocols_reply(conn, cookie, &protocols, nullptr)) {
        return false;
    }
    bool supported = false;
    for (uint32_t i = 0; i < protocols.atoms_len; ++i) {
        if (protocols.atoms[i] == proto) {
            supported = true;
            break;
        }
    }
    xcb_icccm_get_wm_protocols_reply_wipe(&protocols);
    return supported;
}
} // namespace

WindowManager::~WindowManager() {
    stop_wp_worker();
    if (!restart_requested_ && auto_gamemode_active_) {
        spawn_gamemode(false, {});
        auto_gamemode_active_ = false;
    }
    if (conn_) {
        if (drag_mode_ != DragMode::None || desktop_drag_pending_ || desktop_drag_active_ ||
            desktop_rubberband_pending_ || desktop_rubberband_active_) {
            xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
        }
        if (alt_tab_active_) {
            xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
            alt_tab_active_ = false;
        }
        if (screen_) {
            xcb_ungrab_key(conn_, XCB_GRAB_ANY, screen_->root, XCB_MOD_MASK_ANY);
            for (auto& [win, cw] : clients_) {
                if (!restart_requested_ && cw.bg_input_active) {
                    xi_set_client_pointer(win, 2u /*Virtual core pointer*/);
                }
                if (cw.frame != XCB_WINDOW_NONE) {
                    if (restart_requested_ && cw.minimized) {
                        xcb_unmap_window(conn_, win);
                        set_icccm_wm_state(win, 3 /*IconicState*/);
                    }
                    xcb_reparent_window(conn_, win, screen_->root, cw.rect.x, cw.rect.y);
                    // Remove from save-set after reparenting so Xorg does not
                    // auto-map minimized windows or shift coordinates on disconnect.
                    xcb_change_save_set(conn_, XCB_SET_MODE_DELETE, win);
                    if (!restart_requested_ || !cw.minimized) {
                        xcb_map_window(conn_, win);
                    }
                    if (cw.title_gc != XCB_NONE) {
                        xcb_free_gc(conn_, cw.title_gc);
                    }
                    xcb_destroy_window(conn_, cw.frame);
                }
            }
        }
        destroy_alt_tab();
        destroy_snap_picker();
        destroy_desktop_overlay();
        if (wm_check_win_ != XCB_WINDOW_NONE) {
            xcb_destroy_window(conn_, wm_check_win_);
        }
        if (xsettings_win_ != XCB_WINDOW_NONE) {
            xcb_destroy_window(conn_, xsettings_win_);
            xsettings_win_ = XCB_WINDOW_NONE;
        }
        if (xlib_cursor_dpy_) {
            using XFreeCursorFn = int (*)(void*, unsigned long);
            using XCloseDisplayFn = int (*)(void*);
            if (void* x11_h = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL)) {
                auto fn_free_cur = reinterpret_cast<XFreeCursorFn>(dlsym(x11_h, "XFreeCursor"));
                auto fn_close = reinterpret_cast<XCloseDisplayFn>(dlsym(x11_h, "XCloseDisplay"));
                if (fn_free_cur) {
                    for (unsigned long c : xlib_active_cursors_) {
                        if (c) fn_free_cur(xlib_cursor_dpy_, c);
                    }
                }
                xlib_active_cursors_.clear();
                if (fn_close) fn_close(xlib_cursor_dpy_);
            }
            xlib_cursor_dpy_ = nullptr;
        }
        if (snap_preview_win_ != XCB_WINDOW_NONE) {
            xcb_destroy_window(conn_, snap_preview_win_);
        }
        overlay_shm_blitter_.release(conn_);
        shm_blitter_.release(conn_);
        if (root_gc_ != XCB_NONE) {
            xcb_free_gc(conn_, root_gc_);
        }
        if (!restart_requested_ && screen_) {
            if (xrootpmap_atom_ != XCB_ATOM_NONE) {
                xcb_delete_property(conn_, screen_->root, xrootpmap_atom_);
            }
            if (esetroot_atom_ != XCB_ATOM_NONE) {
                xcb_delete_property(conn_, screen_->root, esetroot_atom_);
            }
        }
        for (int i = 0; i < 2; ++i) {
            if (root_pixmaps_[i] != XCB_PIXMAP_NONE) {
                xcb_free_pixmap(conn_, root_pixmaps_[i]);
                root_pixmaps_[i] = XCB_PIXMAP_NONE;
            }
        }
        if (ewmh_initialized_) {
            xcb_ewmh_connection_wipe(&ewmh_);
        }
        if (keysyms_) {
            xcb_key_symbols_free(keysyms_);
        }
        if (screen_) {
            const uint32_t zero_mask = 0;
            xcb_change_window_attributes(conn_, screen_->root, XCB_CW_EVENT_MASK, &zero_mask);
        }
        xcb_flush(conn_);
        // Round-trip sync so Xorg processes all reparent/save-set/unmap requests
        // before socket close (prevents HandleSaveSet from re-mapping minimized
        // windows or shifting frame positions by titlebar height).
        if (!xcb_connection_has_error(conn_)) {
            auto sync_ck = xcb_get_input_focus(conn_);
            UniqueMalloc<xcb_get_input_focus_reply_t> sync_rep(
                xcb_get_input_focus_reply(conn_, sync_ck, nullptr));
        }
        xcb_disconnect(conn_);
        conn_ = nullptr;
    }
    if (!restart_requested_ && pid_file_written_ && !display_tag_.empty()) {
        const std::string pid_path = "/tmp/lunar-wm-" + display_tag_ + ".pid";
        unlink(pid_path.c_str());
    }
}

bool WindowManager::init(const char* display_name) {
    conn_ = xcb_connect(display_name, &screen_idx_);
    if (!conn_ || xcb_connection_has_error(conn_)) {
        std::cerr << "lunar-wm: failed to connect to X display\n";
        if (conn_) {
            xcb_disconnect(conn_);
            conn_ = nullptr;
        }
        return false;
    }
    fcntl(xcb_get_file_descriptor(conn_), F_SETFD, FD_CLOEXEC);

    screen_ = get_screen(conn_, screen_idx_);
    if (!screen_) {
        std::cerr << "lunar-wm: failed to locate X screen " << screen_idx_ << '\n';
        return false;
    }

    screen_width_ = screen_->width_in_pixels;
    screen_height_ = screen_->height_in_pixels;
    argb32_visual_ = find_argb32_visual(conn_, screen_);

    const uint32_t root_mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
                               XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                               XCB_EVENT_MASK_PROPERTY_CHANGE;
    auto cookie = xcb_change_window_attributes_checked(
        conn_, screen_->root, XCB_CW_EVENT_MASK, &root_mask);
    UniqueMalloc<xcb_generic_error_t> err(xcb_request_check(conn_, cookie));
    if (err) {
        std::cerr << "lunar-wm: cannot claim SubstructureRedirect on root window "
                  << "(error code " << static_cast<int>(err->error_code)
                  << "). Is another window manager already running?\n";
        return false;
    }

    const uint32_t root_full_mask = root_mask | XCB_EVENT_MASK_BUTTON_PRESS;
    xcb_change_window_attributes(conn_, screen_->root, XCB_CW_EVENT_MASK, &root_full_mask);

    has_title_font_ = title_font_.init(false);

    settings_ = load_lunar_settings();
    load_window_rules();
    num_desktops_ = static_cast<uint32_t>(std::clamp(settings_.workspaces, 1, 100));

    xrootpmap_atom_ = intern_atom(conn_, "_XROOTPMAP_ID");
    esetroot_atom_ = intern_atom(conn_, "ESETROOT_PMAP_ID");

    setup_root_visuals();
    setup_ewmh();
    setup_randr();
    setup_xinput2();
    setup_keys();

    wm_protocols_atom_ = intern_atom(conn_, "WM_PROTOCOLS");
    wm_delete_window_atom_ = intern_atom(conn_, "WM_DELETE_WINDOW");
    wm_take_focus_atom_ = intern_atom(conn_, "WM_TAKE_FOCUS");
    wm_state_atom_ = intern_atom(conn_, "WM_STATE");
    wm_change_state_atom_ = intern_atom(conn_, "WM_CHANGE_STATE");
    motif_wm_hints_atom_ = intern_atom(conn_, "_MOTIF_WM_HINTS");
    gtk_frame_extents_atom_ = intern_atom(conn_, "_GTK_FRAME_EXTENTS");
    net_wm_opacity_atom_ = intern_atom(conn_, "_NET_WM_WINDOW_OPACITY");
    lunar_panel_win_atom_ = intern_atom(conn_, ipc::kPanelWindowAtom);
    lunar_panel_action_atom_ = intern_atom(conn_, ipc::kPanelActionAtom);
    lunar_wm_action_atom_ = intern_atom(conn_, ipc::kWmActionAtom);
    lunar_popup_open_atom_ = intern_atom(conn_, "_LUNAR_POPUP_OPEN");
    lunar_popup_win_atom_ = intern_atom(conn_, "_LUNAR_POPUP_WINDOW");
    lunar_occluded_monitors_atom_ = intern_atom(conn_, "_LUNAR_OCCLUDED_MONITORS");
    lunar_widget_win_atom_ = intern_atom(conn_, "_LUNAR_WIDGET_WINDOW");
    {
        const uint32_t popup_mode = read_root_cardinal_u32(lunar_popup_open_atom_);
        panel_popup_open_ = (popup_mode != 0);
        panel_popup_fullscreen_ = (popup_mode == 2);
        panel_popup_win_ = read_root_window_prop(lunar_popup_win_atom_);
    }

    start_wp_worker();
    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    last_cm_check_ = std::chrono::steady_clock::now();

    recompute_workarea();
    scan_existing_windows();
    update_occluded_monitors();
    update_auto_gamemode();
    if (!mpx_invis_cursors_.empty()) {
        hide_mpx_cursors_all();
    }
    xcb_flush(conn_);

    {
        display_tag_ = "0";
        if (const char* disp_env = std::getenv("DISPLAY"); disp_env && *disp_env) {
            std::string raw(disp_env);
            const size_t colon = raw.find(':');
            if (colon != std::string::npos) raw = raw.substr(colon + 1);
            const size_t dot = raw.find('.');
            if (dot != std::string::npos) raw.erase(dot);
            std::string clean;
            for (unsigned char c : raw) {
                if (std::isalnum(c) || c == '-' || c == '_') {
                    clean.push_back(static_cast<char>(c));
                }
            }
            if (!clean.empty()) display_tag_ = clean;
        }
        std::ofstream pid_out("/tmp/lunar-wm-" + display_tag_ + ".pid");
        if (pid_out) {
            pid_out << getpid() << '\n';
            pid_file_written_ = true;
        }
    }

    std::cout << "lunar-wm: initialized on screen " << screen_width_ << "x" << screen_height_
              << " (workarea " << workarea_.x << "," << workarea_.y << " "
              << workarea_.width << "x" << workarea_.height << ")\n";
    return true;
}

void WindowManager::setup_root_visuals() {
    monitors_ = query_monitors(conn_, screen_);
    app_registry_.load();
    desktop_items_ = load_desktop_items(app_registry_);
    assign_desktop_item_grid_slots();
    refresh_desktop_dir_mtime();
    if (root_gc_ == XCB_NONE) {
        root_gc_ = xcb_generate_id(conn_);
        const uint32_t gc_vals[] = {theme::kRootBg, theme::kRootBg, 0};
        xcb_create_gc(conn_, root_gc_, screen_->root,
                      XCB_GC_FOREGROUND | XCB_GC_BACKGROUND | XCB_GC_GRAPHICS_EXPOSURES, gc_vals);
    }
    const uint32_t bg_pixel = theme::kRootBg;
    xcb_change_window_attributes(conn_, screen_->root, XCB_CW_BACK_PIXEL, &bg_pixel);
    xcb_clear_area(conn_, 0, screen_->root, 0, 0, 0, 0);
    prev_wallpaper_pixels_.assign(static_cast<size_t>(screen_width_) * screen_height_, 0x0b101b);
    apply_root_cursor();
    apply_wallpaper(false);
}

void WindowManager::publish_xsettings_cursor() {
    if (!conn_ || !screen_) return;
    if (xsettings_sel_atom_ == XCB_ATOM_NONE) {
        const std::string sel_name = "_XSETTINGS_S" + std::to_string(screen_idx_);
        xsettings_sel_atom_ = intern_atom(conn_, sel_name.c_str());
        xsettings_prop_atom_ = intern_atom(conn_, "_XSETTINGS_SETTINGS");
        manager_atom_ = intern_atom(conn_, "MANAGER");
    }
    if (xsettings_sel_atom_ == XCB_ATOM_NONE || xsettings_prop_atom_ == XCB_ATOM_NONE) return;

    const bool created_now = (xsettings_win_ == XCB_WINDOW_NONE);
    if (created_now) {
        xsettings_win_ = xcb_generate_id(conn_);
        xcb_create_window(conn_, XCB_COPY_FROM_PARENT, xsettings_win_, screen_->root,
                          -10, -10, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                          XCB_COPY_FROM_PARENT, 0, nullptr);
    }

    const uint32_t serial = ++xsettings_serial_;
    const std::string theme = settings_.cursor_theme.empty() ? "Lunar-Midnight" : settings_.cursor_theme;
    const int32_t csize = std::clamp(settings_.cursor_size, 16, 64);

    // Serialize Freedesktop XSETTINGS 0.5 property (LSBFirst)
    std::vector<uint8_t> buf;
    buf.reserve(128);
    auto push_u8 = [&](uint8_t v) { buf.push_back(v); };
    auto push_u16 = [&](uint16_t v) {
        buf.push_back(static_cast<uint8_t>(v & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    };
    auto push_u32 = [&](uint32_t v) {
        buf.push_back(static_cast<uint8_t>(v & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    auto pad4 = [&]() {
        while ((buf.size() & 3u) != 0) buf.push_back(0);
    };

    // Header: byte-order (0 = LSBFirst), 3 pad bytes, serial, n_settings (2)
    push_u8(0);
    push_u8(0);
    push_u8(0);
    push_u8(0);
    push_u32(serial);
    push_u32(2u);

    // Setting 1: Gtk/CursorThemeName (type 1 = String)
    {
        static constexpr const char kName[] = "Gtk/CursorThemeName";
        const uint16_t nlen = static_cast<uint16_t>(sizeof(kName) - 1);
        push_u8(1u);
        push_u8(0u);
        push_u16(nlen);
        buf.insert(buf.end(), kName, kName + nlen);
        pad4();
        push_u32(serial);
        const uint32_t vlen = static_cast<uint32_t>(theme.size());
        push_u32(vlen);
        buf.insert(buf.end(), theme.begin(), theme.end());
        pad4();
    }

    // Setting 2: Gtk/CursorThemeSize (type 0 = Integer)
    {
        static constexpr const char kName[] = "Gtk/CursorThemeSize";
        const uint16_t nlen = static_cast<uint16_t>(sizeof(kName) - 1);
        push_u8(0u);
        push_u8(0u);
        push_u16(nlen);
        buf.insert(buf.end(), kName, kName + nlen);
        pad4();
        push_u32(serial);
        push_u32(static_cast<uint32_t>(csize));
    }

    xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, xsettings_win_,
                        xsettings_prop_atom_, xsettings_prop_atom_, 8,
                        static_cast<uint32_t>(buf.size()), buf.data());

    if (created_now) {
        xcb_set_selection_owner(conn_, xsettings_win_, xsettings_sel_atom_, XCB_CURRENT_TIME);
        if (manager_atom_ != XCB_ATOM_NONE) {
            xcb_client_message_event_t ev{};
            ev.response_type = XCB_CLIENT_MESSAGE;
            ev.format = 32;
            ev.window = screen_->root;
            ev.type = manager_atom_;
            ev.data.data32[0] = XCB_CURRENT_TIME;
            ev.data.data32[1] = xsettings_sel_atom_;
            ev.data.data32[2] = xsettings_win_;
            xcb_send_event(conn_, 0, screen_->root, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                           reinterpret_cast<const char*>(&ev));
        }
    }
    xcb_flush(conn_);
}

void WindowManager::apply_root_cursor() {
    if (!conn_ || !screen_) return;
    const std::string theme = settings_.cursor_theme.empty() ? "Lunar-Midnight" : settings_.cursor_theme;
    const int csize = std::clamp(settings_.cursor_size, 16, 64);
    setenv("XCURSOR_THEME", theme.c_str(), 1);
    const std::string sz_str = std::to_string(csize);
    setenv("XCURSOR_SIZE", sz_str.c_str(), 1);
    publish_xsettings_cursor();

    // Load themed Xcursors on a persistent Xlib Display* via libXcursor + libXfixes + libXi.
    // Keeping the Display* and active Cursor XIDs open guarantees Xorg/Xephyr never
    // drops root or XFixes-replaced cursors when a short-lived connection closes.
    // Updating BOTH core XDefineCursor AND XI2 XIDefineCursor on every master pointer
    // guarantees Xorg never stays stuck on a stale XI2 per-device root cursor left by
    // a display manager / greeter (e.g. GDK3's gdk_window_set_cursor on root).
    using XOpenDisplayFn = void* (*)(const char*);
    using XDefaultRootFn = unsigned long (*)(void*);
    using XDefineCursorFn = int (*)(void*, unsigned long, unsigned long);
    using XFreeCursorFn = int (*)(void*, unsigned long);
    using XSyncFn = int (*)(void*, int);
    using XcursorSetThemeFn = int (*)(void*, const char*);
    using XcursorSetSizeFn = int (*)(void*, int);
    using XcursorLoadFn = unsigned long (*)(void*, const char*);
    using XFixesChangeByNameFn = void (*)(void*, unsigned long, const char*);
    using XIDefineCursorFn = int (*)(void*, int, unsigned long, unsigned long);

    static void* x11_h = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    static void* xcur_h = dlopen("libXcursor.so.1", RTLD_LAZY | RTLD_LOCAL);
    static void* xfix_h = dlopen("libXfixes.so.3", RTLD_LAZY | RTLD_LOCAL);
    static void* xi_h = dlopen("libXi.so.6", RTLD_LAZY | RTLD_LOCAL);

    static auto fn_open = x11_h ? reinterpret_cast<XOpenDisplayFn>(dlsym(x11_h, "XOpenDisplay")) : nullptr;
    static auto fn_root = x11_h ? reinterpret_cast<XDefaultRootFn>(dlsym(x11_h, "XDefaultRootWindow")) : nullptr;
    static auto fn_define = x11_h ? reinterpret_cast<XDefineCursorFn>(dlsym(x11_h, "XDefineCursor")) : nullptr;
    static auto fn_free_cur = x11_h ? reinterpret_cast<XFreeCursorFn>(dlsym(x11_h, "XFreeCursor")) : nullptr;
    static auto fn_sync = x11_h ? reinterpret_cast<XSyncFn>(dlsym(x11_h, "XSync")) : nullptr;
    static auto fn_set_theme = xcur_h ? reinterpret_cast<XcursorSetThemeFn>(dlsym(xcur_h, "XcursorSetTheme")) : nullptr;
    static auto fn_set_size = xcur_h ? reinterpret_cast<XcursorSetSizeFn>(dlsym(xcur_h, "XcursorSetDefaultSize")) : nullptr;
    static auto fn_load = xcur_h ? reinterpret_cast<XcursorLoadFn>(dlsym(xcur_h, "XcursorLibraryLoadCursor")) : nullptr;
    static auto fn_xfixes_chg = xfix_h ? reinterpret_cast<XFixesChangeByNameFn>(dlsym(xfix_h, "XFixesChangeCursorByName")) : nullptr;
    static auto fn_xi_define = xi_h ? reinterpret_cast<XIDefineCursorFn>(dlsym(xi_h, "XIDefineCursor")) : nullptr;

    if (fn_open && fn_root && fn_define && fn_free_cur && fn_sync &&
        fn_set_theme && fn_set_size && fn_load) {
        if (!xlib_cursor_dpy_) {
            xlib_cursor_dpy_ = fn_open(nullptr);
        }
        if (xlib_cursor_dpy_) {
            fn_set_theme(xlib_cursor_dpy_, theme.c_str());
            fn_set_size(xlib_cursor_dpy_, csize);

            struct CursorGroup {
                const char* canon;
                std::initializer_list<const char*> aliases;
            };
            static const CursorGroup kGroups[] = {
                {"left_ptr", {"left_ptr", "default", "arrow", "top_left_arrow", "left-arrow"}},
                {"hand2", {"hand2", "pointer", "hand1", "hand", "pointing_hand",
                           "e29285e634086352946a0e7090d73106", "9d800788f1b08800ae810202380a0822"}},
                {"xterm", {"xterm", "text", "ibeam"}},
                {"vertical-text", {"vertical-text"}},
                {"grab", {"grab", "openhand", "9081237383d90e509aa00f00170e968f"}},
                {"grabbing", {"grabbing", "closedhand", "dnd-move", "dnd-none",
                              "4498f0e0c1937ffe01fd06f973665830", "fcf21c00b30f7e3f83fe0dfd12e71cff"}},
                {"fleur", {"fleur", "move", "all-scroll", "size_all"}},
                {"crosshair", {"crosshair", "cross", "tcross", "plus", "cross_reverse", "diamond_cross"}},
                {"cell", {"cell"}},
                {"sb_h_double_arrow", {"sb_h_double_arrow", "ew-resize", "col-resize", "size_hor",
                                       "h_double_arrow", "left_side", "right_side", "w-resize", "e-resize",
                                       "split_h", "028006030e0e7ebffc7f7070c0600140",
                                       "14fef782d02440884392942c11205230"}},
                {"sb_v_double_arrow", {"sb_v_double_arrow", "ns-resize", "row-resize", "size_ver",
                                       "v_double_arrow", "top_side", "bottom_side", "n-resize", "s-resize",
                                       "split_v", "00008160000006810000408080010002",
                                       "2870a09082c103050810ffdffffe0204"}},
                {"bd_double_arrow", {"bd_double_arrow", "nwse-resize", "size_fdiag", "top_left_corner",
                                     "bottom_right_corner", "nw-resize", "se-resize",
                                     "c7088f0f3e6c8088236ef8e1e3e70000"}},
                {"fd_double_arrow", {"fd_double_arrow", "nesw-resize", "size_bdiag", "top_right_corner",
                                     "bottom_left_corner", "ne-resize", "sw-resize",
                                     "fcf1c3c7cd4491d801f1e1c78f100000"}},
                {"watch", {"watch", "wait", "clock"}},
                {"left_ptr_watch", {"left_ptr_watch", "progress", "half-busy",
                                    "3ecb610c1bf2410f44200f48c40d3599", "08e8e1c95fe2fc01f976f1e063a24ccd",
                                    "00000000000000020006000e7e9ffc3f"}},
                {"not-allowed", {"not-allowed", "crossed_circle", "no-drop", "forbidden", "circle",
                                 "03b6e0fcb3499374a867c041f52298f0"}},
                {"question_arrow", {"question_arrow", "help", "whats_this", "left_ptr_help",
                                    "d9ce0ab605698f320427677b458ad60b", "5c6cd98b3f3ebcb1f9c7f1c204630408"}},
                {"copy", {"copy", "dnd-copy", "1081e37283d90000800003c07f3ef6bf",
                          "6407b0e94181790501fd1e167b474872", "b66166c04f8c3109214a4fbd64a50fc8"}},
                {"alias", {"alias", "dnd-link", "link", "3085a0e285430894940527032f8b26df",
                           "640fb0e74195791501fd1ed57b41487f", "a2a266d0498c3104214a47bd64ab0fc8"}},
                {"context-menu", {"context-menu"}},
                {"zoom-in", {"zoom-in"}},
                {"zoom-out", {"zoom-out"}},
                {"right_ptr", {"right_ptr"}},
            };

            const unsigned long root_win = fn_root(xlib_cursor_dpy_);
            std::vector<unsigned long> new_cursors;
            new_cursors.reserve(std::size(kGroups));
            bool defined_root = false;

            for (const auto& grp : kGroups) {
                unsigned long cur = fn_load(xlib_cursor_dpy_, grp.canon);
                if (!cur && std::strcmp(grp.canon, "left_ptr") == 0) {
                    cur = fn_load(xlib_cursor_dpy_, "default");
                }
                if (!cur) continue;
                if (std::strcmp(grp.canon, "left_ptr") == 0) {
                    fn_define(xlib_cursor_dpy_, root_win, cur);
                    if (fn_xi_define) {
                        // Update ONLY Virtual core pointer (deviceid=2) so themed cursors never
                        // overwrite the 1x1 invisible cursor on lunar-win MPX virtual seats.
                        fn_xi_define(xlib_cursor_dpy_, 2 /*Virtual core pointer*/, root_win, cur);
                    }
                    defined_root = true;
                }
                if (fn_xfixes_chg) {
                    for (const char* alias : grp.aliases) {
                        fn_xfixes_chg(xlib_cursor_dpy_, cur, alias);
                    }
                }
                new_cursors.push_back(cur);
            }

            if (defined_root) {
                fn_sync(xlib_cursor_dpy_, 0);
                for (unsigned long old_c : xlib_active_cursors_) {
                    if (old_c) fn_free_cur(xlib_cursor_dpy_, old_c);
                }
                xlib_active_cursors_ = std::move(new_cursors);
                fn_sync(xlib_cursor_dpy_, 0);
                return;
            }
            for (unsigned long c : new_cursors) {
                if (c) fn_free_cur(xlib_cursor_dpy_, c);
            }
        }
    }

    // Fallback to core X11 cursor font
    xcb_font_t cursor_font = xcb_generate_id(conn_);
    auto font_cookie = xcb_open_font_checked(conn_, cursor_font, 6, "cursor");
    UniqueMalloc<xcb_generic_error_t> font_err(xcb_request_check(conn_, font_cookie));
    if (!font_err) {
        xcb_cursor_t cursor = xcb_generate_id(conn_);
        xcb_create_glyph_cursor(conn_, cursor, cursor_font, cursor_font,
                                68, 69, 0xFFFF, 0xFFFF, 0xFFFF, 0x0000, 0x0000, 0x0000);
        xcb_change_window_attributes(conn_, screen_->root, XCB_CW_CURSOR, &cursor);
        xcb_free_cursor(conn_, cursor);
        xcb_close_font(conn_, cursor_font);
        xcb_flush(conn_);
    }
}

void WindowManager::ensure_root_pixmaps() {
    if (!conn_ || !screen_ || screen_width_ == 0 || screen_height_ == 0) return;
    if (root_pixmaps_[0] != XCB_PIXMAP_NONE && root_pixmaps_[1] != XCB_PIXMAP_NONE &&
        root_pixmap_w_ == screen_width_ && root_pixmap_h_ == screen_height_) {
        return;
    }
    for (int i = 0; i < 2; ++i) {
        if (root_pixmaps_[i] != XCB_PIXMAP_NONE) {
            xcb_free_pixmap(conn_, root_pixmaps_[i]);
            root_pixmaps_[i] = XCB_PIXMAP_NONE;
        }
    }
    for (int i = 0; i < 2; ++i) {
        root_pixmaps_[i] = xcb_generate_id(conn_);
        xcb_create_pixmap(conn_, screen_->root_depth, root_pixmaps_[i], screen_->root,
                          screen_width_, screen_height_);
    }
    root_pixmap_w_ = screen_width_;
    root_pixmap_h_ = screen_height_;
    active_root_pixmap_ = 0;
}

bool WindowManager::publish_root_pixels(const std::vector<uint32_t>& pixels) {
    if (!conn_ || !screen_ || root_gc_ == XCB_NONE) return false;
    ensure_root_pixmaps();
    const int next_idx = 1 - active_root_pixmap_;
    const xcb_pixmap_t pmap = root_pixmaps_[next_idx];
    if (pmap == XCB_PIXMAP_NONE) return false;

    if (!shm_blitter_.upload(conn_, screen_, pmap, root_gc_,
                             screen_width_, screen_height_, pixels)) {
        return false;
    }

    xcb_change_window_attributes(conn_, screen_->root, XCB_CW_BACK_PIXEL, &theme::kRootBg);
    xcb_change_window_attributes(conn_, screen_->root, XCB_CW_BACK_PIXMAP, &pmap);
    xcb_clear_area(conn_, 0, screen_->root, 0, 0, 0, 0);

    if (xrootpmap_atom_ != XCB_ATOM_NONE) {
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, screen_->root,
                            xrootpmap_atom_, XCB_ATOM_PIXMAP, 32, 1, &pmap);
    }
    if (esetroot_atom_ != XCB_ATOM_NONE) {
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, screen_->root,
                            esetroot_atom_, XCB_ATOM_PIXMAP, 32, 1, &pmap);
    }
    active_root_pixmap_ = next_idx;
    return true;
}

void WindowManager::finalize_root_wallpaper(const ImageBuffer& img) {
    publish_root_pixels(img.pixels);
    const bool cycle_enabled = is_wallpaper_cycle_enabled();
    if (!wp_fade_.active && !cycle_enabled) {
        // Release full-virtual-screen SysV SHM segment (up to 33+ MB across WM + Xorg);
        // subsequent small titlebar/icon blits allocate only ~128 KB.
        shm_blitter_.release(conn_);
    }
    if (settings_.wallpaper_fade_ms > 0 && cycle_enabled) {
        prev_wallpaper_pixels_ = img.pixels;
    } else if (!prev_wallpaper_pixels_.empty()) {
        prev_wallpaper_pixels_.clear();
        prev_wallpaper_pixels_.shrink_to_fit();
    }
    const bool need_wp_base =
        (settings_.show_desktop_icons && !desktop_items_.empty()) ||
        settings_.show_desktop_clock ||
        cycle_enabled;
    if (!need_wp_base) {
        cached_wp_base_.pixels.clear();
        cached_wp_base_.pixels.shrink_to_fit();
        cached_wp_base_.width = 0;
        cached_wp_base_.height = 0;
        cached_wp_key_.clear();
        desktop_sub_scratch_.pixels.clear();
        desktop_sub_scratch_.pixels.shrink_to_fit();
    }
    trim_heap_pages();
}

ImageBuffer WindowManager::build_wallpaper_base(const std::string& wp_path,
                                                uint16_t sw, uint16_t sh,
                                                const std::vector<MonitorInfo>& monitors) {
    ImageBuffer base;
    base.width = sw;
    base.height = sh;
    base.pixels.assign(static_cast<size_t>(sw) * sh, theme::kRootBg);

    std::vector<std::pair<std::pair<uint16_t, uint16_t>, ImageBuffer>> size_cache;
    auto get_for_size = [&](uint16_t mw, uint16_t mh) -> const ImageBuffer* {
        for (const auto& kv : size_cache) {
            if (kv.first.first == mw && kv.first.second == mh) {
                return &kv.second;
            }
        }
        ImageBuffer decoded = load_image_cover_scaled(wp_path, mw, mh);
        if (decoded.pixels.size() < static_cast<size_t>(mw) * mh) return nullptr;
        size_cache.emplace_back(std::make_pair(mw, mh), std::move(decoded));
        return &size_cache.back().second;
    };

    bool any_drawn = false;
    for (const auto& m : monitors) {
        if (m.rect.width == 0 || m.rect.height == 0) continue;
        const ImageBuffer* mon_img = get_for_size(m.rect.width, m.rect.height);
        if (!mon_img) continue;
        any_drawn = true;
        const int dst_x0 = std::max<int>(0, m.rect.x);
        const int dst_y0 = std::max<int>(0, m.rect.y);
        const int dst_x1 = std::min<int>(sw, m.rect.x + m.rect.width);
        const int dst_y1 = std::min<int>(sh, m.rect.y + m.rect.height);
        for (int dy = dst_y0; dy < dst_y1; ++dy) {
            const int sy = dy - m.rect.y;
            const int sx_off = dst_x0 - m.rect.x;
            const int copy_w = dst_x1 - dst_x0;
            if (copy_w <= 0) continue;
            std::copy_n(mon_img->pixels.begin() + static_cast<size_t>(sy) * m.rect.width + sx_off,
                        copy_w,
                        base.pixels.begin() + static_cast<size_t>(dy) * sw + dst_x0);
        }
    }
    if (!any_drawn) {
        base.pixels.clear();
        base.width = 0;
        base.height = 0;
    }
    return base;
}

void WindowManager::start_wp_worker() {
    if (wp_worker_.joinable()) return;
    if (wp_wake_pipe_[0] < 0) {
        if (pipe2(wp_wake_pipe_, O_NONBLOCK | O_CLOEXEC) != 0) {
            wp_wake_pipe_[0] = -1;
            wp_wake_pipe_[1] = -1;
            return;
        }
    }
    wp_worker_stop_ = false;
    wp_worker_ = std::thread(&WindowManager::wp_worker_loop, this);
}

void WindowManager::stop_wp_worker() {
    {
        std::lock_guard<std::mutex> lk(wp_mtx_);
        wp_worker_stop_ = true;
    }
    wp_cv_.notify_all();
    if (wp_worker_.joinable()) {
        wp_worker_.join();
    }
    for (int i = 0; i < 2; ++i) {
        if (wp_wake_pipe_[i] >= 0) {
            close(wp_wake_pipe_[i]);
            wp_wake_pipe_[i] = -1;
        }
    }
}

void WindowManager::wp_worker_loop() {
    while (true) {
        WpLoadRequest req;
        {
            std::unique_lock<std::mutex> lk(wp_mtx_);
            wp_cv_.wait(lk, [&]() { return wp_worker_stop_ || wp_req_pending_; });
            if (wp_worker_stop_) return;
            req = std::move(wp_req_);
            wp_req_pending_ = false;
        }

        ImageBuffer base;
        try {
            base = build_wallpaper_base(req.wp_path, req.screen_w, req.screen_h, req.monitors);
        } catch (...) {
            base = ImageBuffer{};
        }

        {
            std::lock_guard<std::mutex> lk(wp_mtx_);
            if (wp_worker_stop_) return;
            if (req.gen == wp_req_gen_ && !base.pixels.empty()) {
                wp_resp_.gen = req.gen;
                wp_resp_.wp_key = std::move(req.wp_key);
                wp_resp_.base = std::move(base);
                wp_resp_.animate = req.animate;
                wp_resp_pending_ = true;
                if (wp_wake_pipe_[1] >= 0) {
                    const char b = 1;
                    const ssize_t wr = write(wp_wake_pipe_[1], &b, 1);
                    (void)wr;
                }
            }
        }
        base.pixels.clear();
        base.pixels.shrink_to_fit();
        trim_heap_pages();
    }
}

void WindowManager::drain_wp_worker_results() {
    if (wp_wake_pipe_[0] >= 0) {
        char buf[64];
        while (read(wp_wake_pipe_[0], buf, sizeof(buf)) > 0) {}
    }
    WpLoadResult res;
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(wp_mtx_);
        if (wp_resp_pending_) {
            res = std::move(wp_resp_);
            wp_resp_pending_ = false;
            have = true;
        }
    }
    if (!have || res.gen != wp_req_gen_) return;
    if (res.base.width != screen_width_ || res.base.height != screen_height_ ||
        res.base.pixels.size() != static_cast<size_t>(screen_width_) * screen_height_) {
        return;
    }
    cached_wp_base_ = std::move(res.base);
    cached_wp_key_ = std::move(res.wp_key);
    finish_apply_wallpaper(res.animate);
    xcb_flush(conn_);
}

bool WindowManager::is_desktop_occluded() const noexcept {
    if (!desktop_windows_.empty()) return true;
    if (monitors_.empty()) return false;
    for (const auto& mon : monitors_) {
        if (mon.rect.width == 0 || mon.rect.height == 0) continue;
        bool mon_covered = false;
        const int min_cov_w = static_cast<int>(mon.rect.width) * 96 / 100;
        const int min_cov_h = static_cast<int>(mon.rect.height) * 96 / 100;
        for (const auto& [w, cw] : clients_) {
            (void)w;
            if (!cw.mapped || cw.minimized || !client_on_desktop(cw, current_desktop_)) continue;
            if (cw.fullscreen || cw.maximized) {
                const Rect cmon = monitor_for_rect(monitors_, cw.rect);
                if (cmon.x == mon.rect.x && cmon.y == mon.rect.y) {
                    mon_covered = true;
                    break;
                }
            }
            const int ix0 = std::max<int>(mon.rect.x, cw.rect.x);
            const int iy0 = std::max<int>(mon.rect.y, cw.rect.y);
            const int ix1 = std::min<int>(mon.rect.x + mon.rect.width, cw.rect.x + cw.rect.width);
            const int iy1 = std::min<int>(mon.rect.y + mon.rect.height, cw.rect.y + cw.rect.height);
            if ((ix1 - ix0) >= min_cov_w && (iy1 - iy0) >= min_cov_h) {
                mon_covered = true;
                break;
            }
        }
        if (!mon_covered) return false;
    }
    return true;
}

void WindowManager::update_occluded_monitors() {
    if (!conn_ || !screen_ || lunar_occluded_monitors_atom_ == XCB_ATOM_NONE) return;
    uint32_t mask = 0;
    const auto check_mon = [&](const Rect& mrect, size_t idx) {
        if (idx >= 32 || mrect.width == 0 || mrect.height == 0) return;
        const int64_t mon_area = static_cast<int64_t>(mrect.width) * mrect.height;
        const int64_t thresh_area = mon_area * 55;
        for (const auto& [w, cw] : clients_) {
            (void)w;
            if (!cw.mapped || cw.minimized || cw.parked_offscreen ||
                cw.is_splash || cw.is_popup ||
                !client_on_desktop(cw, current_desktop_)) {
                continue;
            }
            const int ix0 = std::max<int>(mrect.x, cw.rect.x);
            const int iy0 = std::max<int>(mrect.y, cw.rect.y);
            const int ix1 = std::min<int>(mrect.x + mrect.width, cw.rect.x + cw.rect.width);
            const int iy1 = std::min<int>(mrect.y + mrect.height, cw.rect.y + cw.rect.height);
            if (ix1 <= ix0 || iy1 <= iy0) continue;
            const int64_t inter_area = static_cast<int64_t>(ix1 - ix0) * (iy1 - iy0);
            if (inter_area * 100 >= thresh_area) {
                mask |= (1u << idx);
                break;
            }
        }
    };
    if (monitors_.empty()) {
        check_mon(Rect{0, 0, screen_width_, screen_height_}, 0);
    } else {
        for (size_t i = 0; i < monitors_.size(); ++i) {
            check_mon(monitors_[i].rect, i);
        }
    }
    if (mask != last_occluded_mask_) {
        last_occluded_mask_ = mask;
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, screen_->root,
                            lunar_occluded_monitors_atom_, XCB_ATOM_CARDINAL, 32,
                            1, &mask);
    }
}

void WindowManager::update_auto_gamemode() {
    static constexpr std::array<const char*, 10> kGamePatterns = {
        "steam_app_", "sober", "minecraft", "lutris", "heroic",
        "wine", "gamescope", "retroarch", "rpcs3", "dolphin",
    };
    bool should_enable = false;
    std::string matched_class;
    if (settings_.auto_game_mode && conn_ && focused_window_ != XCB_WINDOW_NONE) {
        auto it = clients_.find(focused_window_);
        if (it != clients_.end() && it->second.mapped && !it->second.minimized &&
            it->second.fullscreen && client_on_desktop(it->second, current_desktop_)) {
            auto ck = xcb_get_property(conn_, 0, focused_window_,
                                       XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 128);
            UniqueMalloc<xcb_get_property_reply_t> rep(
                xcb_get_property_reply(conn_, ck, nullptr));
            if (rep && xcb_get_property_value_length(rep.get()) > 0) {
                const char* raw = static_cast<const char*>(xcb_get_property_value(rep.get()));
                const int len = xcb_get_property_value_length(rep.get());
                std::string wm_class;
                wm_class.reserve(static_cast<size_t>(len));
                for (int i = 0; i < len; ++i) {
                    const char ch = raw[i];
                    if (ch == '\0') {
                        if (!wm_class.empty() && wm_class.back() != ' ') wm_class.push_back(' ');
                    } else {
                        wm_class.push_back(ch);
                    }
                }
                while (!wm_class.empty() && wm_class.back() == ' ') wm_class.pop_back();
                std::string low = wm_class;
                for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                for (const char* pat : kGamePatterns) {
                    if (low.find(pat) != std::string::npos) {
                        should_enable = true;
                        matched_class = wm_class;
                        break;
                    }
                }
            }
        }
    }

    if (should_enable && (!auto_gamemode_active_ || auto_gamemode_class_ != matched_class)) {
        auto_gamemode_active_ = true;
        auto_gamemode_class_ = matched_class;
        spawn_gamemode(true, matched_class);
    } else if (!should_enable && auto_gamemode_active_) {
        auto_gamemode_active_ = false;
        auto_gamemode_class_.clear();
        spawn_gamemode(false, {});
    }
}

uint32_t WindowManager::read_root_cardinal_u32(xcb_atom_t atom) const {
    if (!conn_ || !screen_ || atom == XCB_ATOM_NONE) return 0;
    auto c = xcb_get_property(conn_, 0, screen_->root, atom, XCB_ATOM_CARDINAL, 0, 1);
    UniqueMalloc<xcb_get_property_reply_t> r(xcb_get_property_reply(conn_, c, nullptr));
    if (!r || xcb_get_property_value_length(r.get()) < 4) return 0;
    return *static_cast<const uint32_t*>(xcb_get_property_value(r.get()));
}

xcb_window_t WindowManager::read_root_window_prop(xcb_atom_t atom) const {
    if (!conn_ || !screen_ || atom == XCB_ATOM_NONE) return XCB_WINDOW_NONE;
    auto c = xcb_get_property(conn_, 0, screen_->root, atom, XCB_ATOM_WINDOW, 0, 1);
    UniqueMalloc<xcb_get_property_reply_t> r(xcb_get_property_reply(conn_, c, nullptr));
    if (!r || xcb_get_property_value_length(r.get()) < static_cast<int>(sizeof(xcb_window_t))) {
        return XCB_WINDOW_NONE;
    }
    return *static_cast<const xcb_window_t*>(xcb_get_property_value(r.get()));
}

bool WindowManager::read_root_cardinal_bool(xcb_atom_t atom) const {
    return read_root_cardinal_u32(atom) != 0;
}

void WindowManager::finish_apply_wallpaper(bool animate) {
    if (is_desktop_occluded()) {
        animate = false;
    }

    ImageBuffer img = cached_wp_base_;
    draw_desktop_icons(img);
    draw_desktop_rubberband(img);
    draw_desktop_clock(img);

    if (wp_fade_.active) {
        if (wp_fade_.stepped && wp_fade_.blend_pixels.size() == img.pixels.size()) {
            prev_wallpaper_pixels_ = wp_fade_.blend_pixels;
        } else if (wp_fade_.start_pixels.size() == img.pixels.size()) {
            prev_wallpaper_pixels_ = wp_fade_.start_pixels;
        }
    }
    wp_fade_.active = false;
    wp_fade_.stepped = false;

    const float fade_sec = static_cast<float>(std::clamp(settings_.wallpaper_fade_ms, 0, 2000)) / 1000.0f;
    if (animate && fade_sec >= 0.04f &&
        prev_wallpaper_pixels_.size() == img.pixels.size() &&
        prev_wallpaper_pixels_ != img.pixels) {
        wp_fade_.active = true;
        wp_fade_.stepped = false;
        wp_fade_.start_time = std::chrono::steady_clock::now();
        wp_fade_.last_step_time = wp_fade_.start_time - std::chrono::milliseconds(35);
        wp_fade_.duration_sec = fade_sec;
        wp_fade_.start_pixels = prev_wallpaper_pixels_;
        wp_fade_.target_img = std::move(img);
        wp_fade_.blend_pixels = wp_fade_.start_pixels;
        return;
    }

    finalize_root_wallpaper(img);
    img.pixels.clear();
    img.pixels.shrink_to_fit();
    sync_desktop_overlay();
    trim_heap_pages();
}

void WindowManager::apply_wallpaper(bool animate) {
    if (!desktop_windows_.empty()) {
        // Live/desktop window covers the root wallpaper: avoid decoding/allocating
        // full-virtual-screen buffers and SHM segments while hidden behind it.
        if (!wp_fade_.active) {
            cached_wp_base_.pixels.clear();
            cached_wp_base_.pixels.shrink_to_fit();
            cached_wp_base_.width = 0;
            cached_wp_base_.height = 0;
            cached_wp_key_.clear();
            prev_wallpaper_pixels_.clear();
            prev_wallpaper_pixels_.shrink_to_fit();
            desktop_sub_scratch_.pixels.clear();
            desktop_sub_scratch_.pixels.shrink_to_fit();
            shm_blitter_.release(conn_);
            trim_heap_pages();
        }
        sync_desktop_overlay();
        return;
    }

    const std::string wp_path = resolve_wallpaper_path();
    if (wp_path.empty()) return;

    if (monitors_.empty()) {
        monitors_ = query_monitors(conn_, screen_);
    }

    std::string wp_key = wp_path + "|" + std::to_string(screen_width_) + "x" +
                         std::to_string(screen_height_);
    for (const auto& m : monitors_) {
        wp_key += "|" + std::to_string(m.rect.x) + "," + std::to_string(m.rect.y) + "," +
                  std::to_string(m.rect.width) + "x" + std::to_string(m.rect.height);
    }

    if (cached_wp_key_ == wp_key &&
        cached_wp_base_.pixels.size() == static_cast<size_t>(screen_width_) * screen_height_) {
        finish_apply_wallpaper(animate);
        return;
    }

    if (animate && wp_worker_.joinable()) {
        {
            std::lock_guard<std::mutex> lk(wp_mtx_);
            ++wp_req_gen_;
            wp_req_.gen = wp_req_gen_;
            wp_req_.wp_path = wp_path;
            wp_req_.wp_key = wp_key;
            wp_req_.screen_w = screen_width_;
            wp_req_.screen_h = screen_height_;
            wp_req_.monitors = monitors_;
            wp_req_.animate = animate;
            wp_req_pending_ = true;
        }
        wp_cv_.notify_one();
        return;
    }

    {
        std::lock_guard<std::mutex> lk(wp_mtx_);
        ++wp_req_gen_;
        wp_req_pending_ = false;
        wp_resp_pending_ = false;
    }

    ImageBuffer base = build_wallpaper_base(wp_path, screen_width_, screen_height_, monitors_);
    if (base.pixels.empty()) return;
    cached_wp_base_ = std::move(base);
    cached_wp_key_ = std::move(wp_key);
    finish_apply_wallpaper(animate);
}

void WindowManager::refresh_desktop_dir_mtime() {
    const std::string ddir = resolve_desktop_dir();
    if (ddir.empty()) {
        last_desktop_dir_mtime_ = 0;
        return;
    }
    struct stat st{};
    if (stat(ddir.c_str(), &st) == 0) {
        last_desktop_dir_mtime_ = st.st_mtime;
    } else {
        last_desktop_dir_mtime_ = 0;
    }
}

void WindowManager::refresh_desktop_surface() {
    if (!desktop_windows_.empty()) {
        sync_desktop_overlay();
        xcb_flush(conn_);
    } else {
        apply_wallpaper(false);
        xcb_flush(conn_);
    }
}

void WindowManager::refresh_desktop_region(int rx, int ry, int rw, int rh) {
    if (!conn_ || !screen_) return;
    if (!desktop_windows_.empty()) {
        sync_desktop_overlay();
        xcb_flush(conn_);
        return;
    }
    const size_t full_px = static_cast<size_t>(screen_width_) * screen_height_;
    if (wp_fade_.active || root_pixmaps_[active_root_pixmap_] == XCB_PIXMAP_NONE ||
        root_gc_ == XCB_NONE ||
        cached_wp_base_.pixels.size() != full_px) {
        apply_wallpaper(false);
        xcb_flush(conn_);
        return;
    }

    const int x0 = std::clamp<int>(rx, 0, screen_width_);
    const int y0 = std::clamp<int>(ry, 0, screen_height_);
    const int x1 = std::clamp<int>(rx + rw, x0, screen_width_);
    const int y1 = std::clamp<int>(ry + rh, y0, screen_height_);
    const int cw = x1 - x0;
    const int ch = y1 - y0;
    if (cw <= 0 || ch <= 0) return;

    desktop_sub_scratch_.width = static_cast<uint16_t>(cw);
    desktop_sub_scratch_.height = static_cast<uint16_t>(ch);
    desktop_sub_scratch_.pixels.resize(static_cast<size_t>(cw) * ch);
    for (int row = 0; row < ch; ++row) {
        std::copy_n(cached_wp_base_.pixels.data() + static_cast<size_t>(y0 + row) * screen_width_ + x0,
                    cw, desktop_sub_scratch_.pixels.data() + static_cast<size_t>(row) * cw);
    }

    draw_desktop_icons(desktop_sub_scratch_, x0, y0);
    draw_desktop_rubberband(desktop_sub_scratch_, x0, y0);
    draw_desktop_clock(desktop_sub_scratch_, x0, y0);

    if (prev_wallpaper_pixels_.size() == full_px) {
        for (int row = 0; row < ch; ++row) {
            std::copy_n(desktop_sub_scratch_.pixels.data() + static_cast<size_t>(row) * cw,
                        cw, prev_wallpaper_pixels_.data() + static_cast<size_t>(y0 + row) * screen_width_ + x0);
        }
    }

    shm_blitter_.upload_subrect(conn_, screen_, root_pixmaps_[active_root_pixmap_], root_gc_,
                                desktop_sub_scratch_.width, desktop_sub_scratch_.height,
                                static_cast<int16_t>(x0), static_cast<int16_t>(y0),
                                0, 0, desktop_sub_scratch_.width, desktop_sub_scratch_.height,
                                desktop_sub_scratch_.pixels);
    xcb_clear_area(conn_, 0, screen_->root,
                   static_cast<int16_t>(x0), static_cast<int16_t>(y0),
                   static_cast<uint16_t>(cw), static_cast<uint16_t>(ch));
    xcb_flush(conn_);
}

Rect WindowManager::desktop_rubberband_bbox() const noexcept {
    if (!desktop_rubberband_active_) return Rect{};
    const int x0 = std::min(rubberband_start_x_, rubberband_cur_x_) - 3;
    const int y0 = std::min(rubberband_start_y_, rubberband_cur_y_) - 3;
    const int x1 = std::max(rubberband_start_x_, rubberband_cur_x_) + 3;
    const int y1 = std::max(rubberband_start_y_, rubberband_cur_y_) + 3;
    return Rect{
        static_cast<int16_t>(x0),
        static_cast<int16_t>(y0),
        static_cast<uint16_t>(std::max(0, x1 - x0)),
        static_cast<uint16_t>(std::max(0, y1 - y0))
    };
}

Rect WindowManager::desktop_drag_bbox() const noexcept {
    if (!desktop_drag_active_ || desktop_drag_idx_ < 0 ||
        static_cast<size_t>(desktop_drag_idx_) >= desktop_items_.size()) {
        return Rect{};
    }
    int start_x = 0, start_y = 0, cell_w = 88, cell_h = 96, icon_sz = 44, max_rows = 1, max_cols = 1;
    desktop_icon_layout(start_x, start_y, cell_w, cell_h, icon_sz, max_rows, max_cols);
    const auto& anchor = desktop_items_[desktop_drag_idx_];
    const int dcol = (desktop_drag_hover_col_ >= 0) ? (desktop_drag_hover_col_ - anchor.grid_col) : 0;
    const int drow = (desktop_drag_hover_row_ >= 0) ? (desktop_drag_hover_row_ - anchor.grid_row) : 0;

    int x0 = 1 << 28, y0 = 1 << 28, x1 = -(1 << 28), y1 = -(1 << 28);
    auto accum = [&](int rx, int ry, int rw, int rh) {
        x0 = std::min(x0, rx);
        y0 = std::min(y0, ry);
        x1 = std::max(x1, rx + rw);
        y1 = std::max(y1, ry + rh);
    };

    const std::vector<int> active_grp =
        desktop_drag_group_.empty() ? std::vector<int>{desktop_drag_idx_} : desktop_drag_group_;
    for (int gidx : active_grp) {
        if (gidx < 0 || static_cast<size_t>(gidx) >= desktop_items_.size()) continue;
        const auto& gitem = desktop_items_[gidx];
        const int gx = static_cast<int>(desktop_drag_cur_x_) - cell_w / 2 +
                       (gitem.grid_col - anchor.grid_col) * cell_w;
        const int gy = static_cast<int>(desktop_drag_cur_y_) - cell_h / 2 +
                       (gitem.grid_row - anchor.grid_row) * cell_h;
        accum(gx - 2, gy - 2, cell_w + 4, cell_h + 4);
        if (desktop_drag_hover_col_ >= 0 && desktop_drag_hover_row_ >= 0) {
            const int tc = std::clamp(gitem.grid_col + dcol, 0, max_cols - 1);
            const int tr = std::clamp(gitem.grid_row + drow, 0, max_rows - 1);
            accum(start_x + tc * cell_w - 2, start_y + tr * cell_h - 2, cell_w + 4, cell_h + 4);
        }
    }
    if (x1 <= x0 || y1 <= y0) return Rect{};
    return Rect{
        static_cast<int16_t>(x0), static_cast<int16_t>(y0),
        static_cast<uint16_t>(x1 - x0), static_cast<uint16_t>(y1 - y0)
    };
}

void WindowManager::reload_desktop_icons() {
    desktop_items_ = load_desktop_items(app_registry_);
    assign_desktop_item_grid_slots();
    refresh_desktop_dir_mtime();
    const int n_items = static_cast<int>(desktop_items_.size());
    for (auto it = selected_desktop_icons_.begin(); it != selected_desktop_icons_.end(); ) {
        if (*it < 0 || *it >= n_items) it = selected_desktop_icons_.erase(it);
        else ++it;
    }
    if (selected_desktop_icon_ >= n_items) {
        selected_desktop_icon_ = selected_desktop_icons_.empty() ? -1 : *selected_desktop_icons_.begin();
    }
    desktop_drag_group_.clear();
    refresh_desktop_surface();
}

void WindowManager::load_window_rules() {
    window_rules_.clear();
    const std::filesystem::path p = lunar_config_dir() / "window_rules.ini";
    std::ifstream in(p);
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        const std::string s = detail::trim_ws(line);
        if (s.empty() || s[0] == '#' || s[0] == ';') continue;
        // Format: match|desktop|borderless|fullscreen|maximized|opacity
        std::vector<std::string> cols;
        size_t pos = 0;
        while (pos <= s.size()) {
            const size_t sep = s.find('|', pos);
            if (sep == std::string::npos) {
                cols.push_back(detail::trim_ws(s.substr(pos)));
                break;
            }
            cols.push_back(detail::trim_ws(s.substr(pos, sep - pos)));
            pos = sep + 1;
        }
        if (cols.empty() || cols[0].empty()) continue;
        WindowRule r;
        r.match = detail::lower_ascii(cols[0]);
        if (cols.size() > 1 && !cols[1].empty()) {
            const std::string dl = detail::lower_ascii(cols[1]);
            if (dl == "sticky" || dl == "all") {
                r.sticky = true;
            } else {
                const int d = std::atoi(dl.c_str());
                if (d >= 1) {
                    r.desktop = std::min(d, 100) - 1;
                }
            }
        }
        if (cols.size() > 2 && !cols[2].empty() && cols[2] != "-") {
            r.has_borderless = true;
            r.borderless = detail::parse_bool_val(cols[2], false);
        }
        if (cols.size() > 3 && !cols[3].empty()) {
            r.fullscreen = detail::parse_bool_val(cols[3], false);
        }
        if (cols.size() > 4 && !cols[4].empty()) {
            r.maximized = detail::parse_bool_val(cols[4], false);
        }
        if (cols.size() > 5 && !cols[5].empty()) {
            const float op = static_cast<float>(std::atof(cols[5].c_str()));
            if (op > 1.0f && op <= 100.0f) {
                r.opacity = std::clamp(op / 100.0f, 0.20f, 1.0f);
            } else if (op >= 0.20f && op <= 1.0f) {
                r.opacity = op;
            }
        }
        window_rules_.push_back(std::move(r));
    }
}

void WindowManager::set_num_desktops(uint32_t next_desks) {
    next_desks = std::clamp<uint32_t>(next_desks, 1u, 100u);
    if (next_desks == num_desktops_) return;
    num_desktops_ = next_desks;
    settings_.workspaces = static_cast<int>(num_desktops_);
    for (auto& [w, cw] : clients_) {
        if (cw.desktop != kStickyDesktop && cw.desktop >= num_desktops_) {
            cw.desktop = num_desktops_ - 1;
            if (ewmh_initialized_) {
                xcb_ewmh_set_wm_desktop(&ewmh_, w, cw.desktop);
            }
            if (current_desktop_ == num_desktops_ - 1 && !cw.minimized &&
                (!cw.mapped || cw.parked_offscreen)) {
                unpark_client_onscreen(w, cw);
                if (cw.frame != XCB_WINDOW_NONE) {
                    xcb_map_window(conn_, cw.frame);
                }
                cw.mapped = true;
                set_icccm_wm_state(w, 1 /*NormalState*/);
                update_wm_state_property(w, cw);
                draw_titlebar(cw);
                stacking_dirty_ = true;
            }
        }
    }
    if (current_desktop_ >= num_desktops_) {
        switch_desktop(num_desktops_ - 1);
    }
    if (ewmh_initialized_) {
        xcb_ewmh_set_number_of_desktops(&ewmh_, screen_idx_, num_desktops_);
        update_desktop_names();
    }
    recompute_workarea();
    grab_keys();
    xcb_flush(conn_);
}

void WindowManager::reload_settings() {
    settings_ = load_lunar_settings();
    load_window_rules();
    apply_root_cursor();
    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    set_num_desktops(static_cast<uint32_t>(std::clamp(settings_.workspaces, 1, 100)));

    const uint32_t focused_px = accent_primary_rgb(settings_.accent_color);
    const uint32_t unfocused_px = theme::kBorderUnfocused;

    for (auto& [w, cw] : clients_) {
        const bool want_dec = cw.rule_borderless_set ? !cw.rule_borderless : should_decorate(w);
        if (want_dec != cw.decorated) {
            cw.decorated = want_dec;
            if (!cw.fullscreen && !cw.maximized) {
                if (want_dec) {
                    cw.rect.height = static_cast<uint16_t>(
                        std::min<int>(screen_height_, static_cast<int>(cw.rect.height) + kTitlebarHeight));
                } else {
                    cw.rect.height = static_cast<uint16_t>(
                        std::max<int>(kMinClientHeight, static_cast<int>(cw.rect.height) - kTitlebarHeight));
                }
                clamp_rect_to_workarea(cw.rect);
            }
        }
        const uint16_t eff_bw = effective_border_width(cw);
        if (cw.frame != XCB_WINDOW_NONE) {
            const uint32_t col = (eff_bw == 0)
                                     ? 0x161b24u
                                     : ((w == focused_window_) ? focused_px : unfocused_px);
            xcb_change_window_attributes(conn_, cw.frame, XCB_CW_BORDER_PIXEL, &col);
            if (!cw.fullscreen) {
                configure_client_rect(w, cw.rect, eff_bw);
            }
            if (eff_bw == 0) {
                xcb_clear_area(conn_, 0, cw.frame, 0, 0, 0, 0);
            }
        }
    }
    if (snap_preview_win_ != XCB_WINDOW_NONE) {
        const uint32_t snap_vals[] = {accent_tint_rgb(settings_.accent_color), focused_px};
        xcb_change_window_attributes(conn_, snap_preview_win_,
                                     XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL, snap_vals);
    }

    assign_desktop_item_grid_slots();
    redraw_all_titlebars();
    dock_edge_revealed_ = false;
    docks_stacked_below_clients_ = false;
    stacking_dirty_ = true;
    recompute_workarea();
    apply_wallpaper(false);
    grab_keys();
    update_auto_gamemode();
    xcb_flush(conn_);
}

void WindowManager::desktop_icon_layout(int& start_x, int& start_y, int& cell_w, int& cell_h,
                                        int& icon_sz, int& max_rows, int& max_cols) const noexcept {
    const Rect pmon = primary_monitor(monitors_).rect;
    const Rect wa = strut_workarea_for_monitor(pmon);
    const int wa_top = std::max(static_cast<int>(pmon.y), static_cast<int>(wa.y));
    const int wa_bot = std::min(static_cast<int>(pmon.y) + pmon.height,
                                static_cast<int>(wa.y) + wa.height);
    const int wa_right = std::min(static_cast<int>(pmon.x) + pmon.width,
                                  static_cast<int>(wa.x) + wa.width);
    icon_sz = std::clamp(settings_.desktop_icon_size, 36, 64);
    cell_w = icon_sz + 44;
    cell_h = icon_sz + 52;
    start_x = pmon.x + 20;
    start_y = std::max(static_cast<int>(pmon.y) + 20, wa_top + 16);
    const int avail_h = std::max(cell_h, wa_bot - start_y - 14);
    const int avail_w = std::max(cell_w, wa_right - start_x - 20);
    max_rows = std::max(1, avail_h / cell_h);
    max_cols = std::max(1, avail_w / cell_w);
}

void WindowManager::assign_desktop_item_grid_slots() {
    int start_x = 0, start_y = 0, cell_w = 88, cell_h = 96, icon_sz = 44, max_rows = 1, max_cols = 1;
    desktop_icon_layout(start_x, start_y, cell_w, cell_h, icon_sz, max_rows, max_cols);

    std::set<std::pair<int, int>> occupied;
    std::vector<size_t> unplaced;
    for (size_t i = 0; i < desktop_items_.size(); ++i) {
        auto& item = desktop_items_[i];
        if (item.grid_col >= 0 && item.grid_col < max_cols &&
            item.grid_row >= 0 && item.grid_row < max_rows &&
            occupied.insert({item.grid_col, item.grid_row}).second) {
            continue;
        }
        item.grid_col = -1;
        item.grid_row = -1;
        unplaced.push_back(i);
    }

    int next_col = 0;
    int next_row = 0;
    for (size_t idx : unplaced) {
        while (occupied.contains({next_col, next_row})) {
            ++next_row;
            if (next_row >= max_rows) {
                next_row = 0;
                ++next_col;
            }
        }
        desktop_items_[idx].grid_col = next_col;
        desktop_items_[idx].grid_row = next_row;
        occupied.insert({next_col, next_row});
    }
}

Rect WindowManager::desktop_cell_rect(int col, int row) const noexcept {
    int start_x = 0, start_y = 0, cell_w = 88, cell_h = 96, icon_sz = 44, max_rows = 1, max_cols = 1;
    desktop_icon_layout(start_x, start_y, cell_w, cell_h, icon_sz, max_rows, max_cols);
    return Rect{
        static_cast<int16_t>(start_x + col * cell_w),
        static_cast<int16_t>(start_y + row * cell_h),
        static_cast<uint16_t>(cell_w),
        static_cast<uint16_t>(cell_h)
    };
}

std::pair<int, int> WindowManager::desktop_slot_at(int16_t x, int16_t y) const noexcept {
    int start_x = 0, start_y = 0, cell_w = 88, cell_h = 96, icon_sz = 44, max_rows = 1, max_cols = 1;
    desktop_icon_layout(start_x, start_y, cell_w, cell_h, icon_sz, max_rows, max_cols);
    const int col = std::clamp((static_cast<int>(x) - start_x) / std::max(1, cell_w), 0, max_cols - 1);
    const int row = std::clamp((static_cast<int>(y) - start_y) / std::max(1, cell_h), 0, max_rows - 1);
    return {col, row};
}

int WindowManager::hit_test_desktop_icon(int16_t x, int16_t y) const {
    if (!settings_.show_desktop_icons || desktop_items_.empty()) return -1;
    int start_x = 0, start_y = 0, cell_w = 88, cell_h = 96, icon_sz = 44, max_rows = 1, max_cols = 1;
    desktop_icon_layout(start_x, start_y, cell_w, cell_h, icon_sz, max_rows, max_cols);

    for (size_t i = 0; i < desktop_items_.size(); ++i) {
        const auto& item = desktop_items_[i];
        if (item.grid_col < 0 || item.grid_row < 0) continue;
        const int cx = start_x + item.grid_col * cell_w;
        const int cy = start_y + item.grid_row * cell_h;
        if (x >= cx && x < cx + cell_w && y >= cy && y < cy + cell_h) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void WindowManager::write_desktop_context_hint(int16_t root_x, int16_t root_y, int hit_idx) const {
    const auto [col, row] = desktop_slot_at(root_x, root_y);
    const std::string hint_path = "/tmp/lunar-desktop-ctx-" + display_tag_ + ".ini";
    const std::string tmp_path = hint_path + ".tmp";
    std::ofstream out(tmp_path, std::ios::trunc);
    if (!out.is_open()) return;
    out << "col=" << col << '\n'
        << "row=" << row << '\n';
    if (hit_idx >= 0 && static_cast<size_t>(hit_idx) < desktop_items_.size()) {
        const auto& item = desktop_items_[hit_idx];
        const char* kind_str = "app";
        if (item.kind == DesktopItemKind::Folder) kind_str = "folder";
        else if (item.kind == DesktopItemKind::File) kind_str = "file";
        else if (item.kind == DesktopItemKind::DesktopEntry) kind_str = "desktop";
        out << "has_item=1\n"
            << "kind=" << kind_str << '\n'
            << "key=" << item.key << '\n'
            << "name=" << item.name << '\n'
            << "path=" << item.path << '\n'
            << "app_id=" << item.app.id << '\n';
    } else {
        out << "has_item=0\n";
    }
    out.flush();
    std::error_code ec;
    std::filesystem::rename(tmp_path, hint_path, ec);
}

void WindowManager::draw_folder_or_file_icon(ImageBuffer& img, const DesktopItem& item,
                                             int ix, int iy, int icon_sz) const {
    const float s = static_cast<float>(icon_sz);
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);

    if (item.kind == DesktopItemKind::Folder) {
        // Folder back tab + body silhouette
        const float tab_w = s * 0.44f;
        const float tab_h = s * 0.22f;
        const float body_y = static_cast<float>(iy) + s * 0.18f;
        const float body_h = s * 0.72f;
        fill_rounded_rect_aa(img, static_cast<float>(ix) + 2.0f, static_cast<float>(iy) + s * 0.10f,
                             tab_w, tab_h + 6.0f, 5.0f, acc_fill, 0.92f);
        fill_rounded_rect_aa(img, static_cast<float>(ix) + 1.0f, body_y,
                             s - 2.0f, body_h, 7.0f, acc, 0.94f);
        fill_rounded_rect_aa(img, static_cast<float>(ix) + 3.0f, body_y + 4.0f,
                             s - 6.0f, body_h - 6.0f, 5.5f, 0xffffff, 0.16f);
        fill_rect_alpha(img, ix + 6, static_cast<int>(body_y) + 2, std::max(4, icon_sz - 12), 2, 0xffffff, 0.28f);
        return;
    }

    // Crisp rounded document page with dog-ear fold & extension pill
    const float doc_w = s * 0.78f;
    const float doc_h = s * 0.90f;
    const float dx = static_cast<float>(ix) + (s - doc_w) * 0.5f;
    const float dy = static_cast<float>(iy) + (s - doc_h) * 0.5f;
    fill_rounded_rect_aa(img, dx, dy, doc_w, doc_h, 6.0f, 0xe2e8f0, 0.94f);
    stroke_rounded_rect_aa(img, dx + 0.5f, dy + 0.5f, doc_w - 1.0f, doc_h - 1.0f, 6.0f, 1.0f, 0xffffff, 0.45f);
    // Corner fold accent
    const float fold = doc_w * 0.30f;
    fill_rounded_rect_aa(img, dx + doc_w - fold, dy, fold, fold, 3.0f, 0x94a3b8, 0.55f);

    // Subtle text lines on document
    const int lx = static_cast<int>(dx + doc_w * 0.18f);
    const int lw = std::max(6, static_cast<int>(doc_w * 0.58f));
    fill_rect_alpha(img, lx, static_cast<int>(dy + doc_h * 0.36f), lw, 2, 0x475569, 0.65f);
    fill_rect_alpha(img, lx, static_cast<int>(dy + doc_h * 0.50f), lw * 4 / 5, 2, 0x475569, 0.55f);

    std::string ext;
    if (!item.path.empty()) {
        ext = std::filesystem::path(item.path).extension().string();
        if (!ext.empty() && ext.front() == '.') ext.erase(ext.begin());
        for (char& c : ext) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (ext.size() > 4) ext.resize(4);
    }
    if (!ext.empty()) {
        uint32_t pill_col = acc_fill;
        if (ext == "SH" || ext == "PY" || ext == "CPP" || ext == "JS") pill_col = 0x059669;
        else if (ext == "MP4" || ext == "WEBM" || ext == "MKV") pill_col = 0x7c3aed;
        else if (ext == "HTML" || ext == "HTM") pill_col = 0xea580c;
        else if (ext == "PNG" || ext == "JPG" || ext == "SVG") pill_col = 0x0284c7;
        const float pw = doc_w * 0.78f;
        const float ph = std::max(10.0f, s * 0.25f);
        const float px_p = dx + (doc_w - pw) * 0.5f;
        const float py_p = dy + doc_h - ph - 4.0f;
        fill_rounded_rect_aa(img, px_p, py_p, pw, ph, 4.0f, pill_col, 0.95f);
        if (has_title_font_) {
            const int fsz = std::max(8, icon_sz / 6);
            const int tw = title_font_.measure_text(ext, fsz);
            title_font_.draw_text(img, static_cast<int>(px_p + (pw - tw) * 0.5f),
                                  static_cast<int>(py_p + ph * 0.76f), ext, fsz, 0xffffff);
        }
    }
}

void WindowManager::draw_single_desktop_item(ImageBuffer& img, const DesktopItem& item,
                                             int cx, int cy, int cell_w, int cell_h, int icon_sz,
                                             bool selected, bool ghost) {
    const uint32_t acc_prim = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_tint = accent_tint_rgb(settings_.accent_color);

    if (selected || ghost) {
        fill_rounded_rect_aa(img, static_cast<float>(cx + 2), static_cast<float>(cy + 2),
                             static_cast<float>(cell_w - 4), static_cast<float>(cell_h - 4),
                             12.0f, acc_tint, ghost ? 0.56f : 0.72f);
        stroke_rounded_rect_aa(img, static_cast<float>(cx + 2.5f), static_cast<float>(cy + 2.5f),
                               static_cast<float>(cell_w - 5), static_cast<float>(cell_h - 5),
                               12.0f, 1.4f, acc_prim, ghost ? 0.80f : 0.90f);
    }

    const int ix = cx + (cell_w - icon_sz) / 2;
    const int iy = cy + 8;

    if (item.kind == DesktopItemKind::PinnedApp || item.kind == DesktopItemKind::DesktopEntry) {
        app_registry_.draw_app_icon(img, item.app, ix, iy, icon_sz, title_font_);
    } else {
        draw_folder_or_file_icon(img, item, ix, iy, icon_sz);
    }

    if (has_title_font_) {
        const auto lines = title_font_.wrap_text_lines(item.name, 11, cell_w - 8, 2);
        int ly = iy + icon_sz + 18;
        for (const auto& ln : lines) {
            const int tw = title_font_.measure_text(ln, 11);
            const int tx = cx + (cell_w - tw) / 2;
            title_font_.draw_text(img, tx, ly + 1, ln, 11, 0x000000);
            title_font_.draw_text(img, tx + 1, ly + 1, ln, 11, 0x000000);
            title_font_.draw_text(img, tx, ly, ln, 11, 0xf8fafc);
            ly += 14;
        }
    }
}

bool WindowManager::is_desktop_item_selected(int idx) const noexcept {
    return (idx >= 0) && (selected_desktop_icons_.contains(idx) || selected_desktop_icon_ == idx);
}

void WindowManager::draw_desktop_rubberband(ImageBuffer& img, int origin_x, int origin_y) const {
    if (!desktop_rubberband_active_) return;
    const int x0 = std::min(rubberband_start_x_, rubberband_cur_x_);
    const int y0 = std::min(rubberband_start_y_, rubberband_cur_y_);
    const int x1 = std::max(rubberband_start_x_, rubberband_cur_x_);
    const int y1 = std::max(rubberband_start_y_, rubberband_cur_y_);
    const int w = x1 - x0;
    const int h = y1 - y0;
    if (w < 2 || h < 2) return;

    const uint32_t acc_prim = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_tint = accent_tint_rgb(settings_.accent_color);
    const float lx = static_cast<float>(x0 - origin_x);
    const float ly = static_cast<float>(y0 - origin_y);
    const float fw = static_cast<float>(w);
    const float fh = static_cast<float>(h);
    const float rad = std::min<float>(6.0f, std::min(fw, fh) * 0.25f);
    fill_rounded_rect_aa(img, lx, ly, fw, fh, rad, acc_tint, 0.24f);
    if (fw >= 4.0f && fh >= 4.0f) {
        stroke_rounded_rect_aa(img, lx + 0.75f, ly + 0.75f, fw - 1.5f, fh - 1.5f,
                               std::max(1.0f, rad - 0.5f), 1.5f, acc_prim, 0.88f);
    }
}

void WindowManager::draw_desktop_icons(ImageBuffer& img, int origin_x, int origin_y) {
    if (!settings_.show_desktop_icons || desktop_items_.empty()) return;
    const Rect pmon = primary_monitor(monitors_).rect;
    int start_x = 0, start_y = 0, cell_w = 88, cell_h = 96, icon_sz = 44, max_rows = 1, max_cols = 1;
    desktop_icon_layout(start_x, start_y, cell_w, cell_h, icon_sz, max_rows, max_cols);

    const uint32_t acc_prim = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_tint = accent_tint_rgb(settings_.accent_color);

    const bool has_drag = desktop_drag_active_ && desktop_drag_idx_ >= 0 &&
                          static_cast<size_t>(desktop_drag_idx_) < desktop_items_.size() &&
                          desktop_drag_hover_col_ >= 0 && desktop_drag_hover_row_ >= 0;
    const int dcol = has_drag ? (desktop_drag_hover_col_ - desktop_items_[desktop_drag_idx_].grid_col) : 0;
    const int drow = has_drag ? (desktop_drag_hover_row_ - desktop_items_[desktop_drag_idx_].grid_row) : 0;

    if (has_drag) {
        const std::vector<int> active_grp =
            desktop_drag_group_.empty() ? std::vector<int>{desktop_drag_idx_} : desktop_drag_group_;
        for (int gidx : active_grp) {
            if (gidx < 0 || static_cast<size_t>(gidx) >= desktop_items_.size()) continue;
            const int tc = std::clamp(desktop_items_[gidx].grid_col + dcol, 0, max_cols - 1);
            const int tr = std::clamp(desktop_items_[gidx].grid_row + drow, 0, max_rows - 1);
            const int hx = start_x + tc * cell_w - origin_x;
            const int hy = start_y + tr * cell_h - origin_y;
            if (hx + cell_w <= 0 || hx >= static_cast<int>(img.width) ||
                hy + cell_h <= 0 || hy >= static_cast<int>(img.height)) {
                continue;
            }
            fill_rounded_rect_aa(img, static_cast<float>(hx + 2), static_cast<float>(hy + 2),
                                 static_cast<float>(cell_w - 4), static_cast<float>(cell_h - 4),
                                 12.0f, acc_tint, 0.34f);
            stroke_rounded_rect_aa(img, static_cast<float>(hx + 2.5f), static_cast<float>(hy + 2.5f),
                                   static_cast<float>(cell_w - 5), static_cast<float>(cell_h - 5),
                                   12.0f, 1.8f, acc_prim, 0.85f);
        }
    }

    auto is_being_dragged = [&](int idx) -> bool {
        if (!desktop_drag_active_) return false;
        if (idx == desktop_drag_idx_) return true;
        return std::find(desktop_drag_group_.begin(), desktop_drag_group_.end(), idx) != desktop_drag_group_.end();
    };

    for (size_t i = 0; i < desktop_items_.size(); ++i) {
        if (is_being_dragged(static_cast<int>(i))) continue;
        const auto& item = desktop_items_[i];
        if (item.grid_col < 0 || item.grid_row < 0) continue;
        const int cx = start_x + item.grid_col * cell_w - origin_x;
        const int cy = start_y + item.grid_row * cell_h - origin_y;
        if (cx + origin_x + cell_w > pmon.x + static_cast<int>(pmon.width)) continue;
        if (cx + cell_w <= 0 || cx >= static_cast<int>(img.width) ||
            cy + cell_h <= 0 || cy >= static_cast<int>(img.height)) {
            continue;
        }
        draw_single_desktop_item(img, item, cx, cy, cell_w, cell_h, icon_sz,
                                 is_desktop_item_selected(static_cast<int>(i)), false);
    }

    if (desktop_drag_active_ && desktop_drag_idx_ >= 0 &&
        static_cast<size_t>(desktop_drag_idx_) < desktop_items_.size()) {
        const auto& anchor = desktop_items_[desktop_drag_idx_];
        const std::vector<int> active_grp =
            desktop_drag_group_.empty() ? std::vector<int>{desktop_drag_idx_} : desktop_drag_group_;
        for (int gidx : active_grp) {
            if (gidx < 0 || static_cast<size_t>(gidx) >= desktop_items_.size()) continue;
            const auto& gitem = desktop_items_[gidx];
            const int gx = static_cast<int>(desktop_drag_cur_x_) - cell_w / 2 +
                           (gitem.grid_col - anchor.grid_col) * cell_w - origin_x;
            const int gy = static_cast<int>(desktop_drag_cur_y_) - cell_h / 2 +
                           (gitem.grid_row - anchor.grid_row) * cell_h - origin_y;
            if (gx + cell_w <= 0 || gx >= static_cast<int>(img.width) ||
                gy + cell_h <= 0 || gy >= static_cast<int>(img.height)) {
                continue;
            }
            draw_single_desktop_item(img, gitem, gx, gy, cell_w, cell_h, icon_sz, true, true);
        }
    }
}

void WindowManager::draw_desktop_clock(ImageBuffer& img, int origin_x, int origin_y) {
    if (!settings_.show_desktop_clock || !has_title_font_) return;
    const Rect pmon = primary_monitor(monitors_).rect;
    const Rect wa = strut_workarea_for_monitor(pmon);
    const int card_w = 236;
    const int card_h = 88;
    const int right_edge = std::min<int>(pmon.x + pmon.width, wa.x + wa.width);
    const int top_edge = std::max<int>(pmon.y, wa.y);
    const int cx = right_edge - card_w - 22 - origin_x;
    const int cy = top_edge + 20 - origin_y;
    if (cx + origin_x < pmon.x + 120 ||
        cy + origin_y + card_h > pmon.y + static_cast<int>(pmon.height) - 20) {
        return;
    }
    if (cx >= static_cast<int>(img.width) || cy >= static_cast<int>(img.height) ||
        cx + card_w <= 0 || cy + card_h <= 0) {
        return;
    }

    const std::time_t now = std::time(nullptr);
    std::tm tm_now{};
    localtime_r(&now, &tm_now);
    char tbuf[32]{};
    char dbuf[48]{};
    char mbuf[16]{};
    std::strftime(tbuf, sizeof(tbuf), settings_.clock_24h ? "%H:%M" : "%I:%M %p", &tm_now);
    std::strftime(dbuf, sizeof(dbuf), "%A, %b %e", &tm_now);
    std::strftime(mbuf, sizeof(mbuf), "%Y%m%d%H%M", &tm_now);
    last_desktop_clock_min_ = mbuf;

    fill_rounded_rect_aa(img, static_cast<float>(cx), static_cast<float>(cy),
                         static_cast<float>(card_w), static_cast<float>(card_h),
                         16.0f, 0x0b101b, 0.50f);
    stroke_rounded_rect_aa(img, static_cast<float>(cx) + 0.5f, static_cast<float>(cy) + 0.5f,
                           static_cast<float>(card_w - 1), static_cast<float>(card_h - 1),
                           15.5f, 1.0f, 0xffffff, 0.15f);

    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    fill_circle_aa(img, static_cast<float>(cx + 22), static_cast<float>(cy + 34), 4.5f, acc, 0.95f);

    const int time_px = settings_.clock_24h ? 34 : 26;
    const std::string time_str(tbuf);
    const int tw = title_font_.measure_text(time_str, time_px);
    title_font_.draw_text(img, cx + card_w - tw - 18, cy + 45, time_str, time_px, 0xf8fafc);

    const std::string date_str(dbuf);
    const int dw = title_font_.measure_text(date_str, 12);
    title_font_.draw_text(img, cx + card_w - dw - 18, cy + 71, date_str, 12, 0xcbd5e1);
}

void WindowManager::destroy_desktop_overlay() {
    if (!conn_) return;
    overlay_shm_blitter_.release(conn_);
    std::vector<uint32_t>().swap(overlay_pixels_);
    if (desktop_overlay_gc_ != XCB_NONE) {
        xcb_free_gc(conn_, desktop_overlay_gc_);
        desktop_overlay_gc_ = XCB_NONE;
    }
    if (desktop_overlay_win_ != XCB_WINDOW_NONE) {
        xcb_destroy_window(conn_, desktop_overlay_win_);
        desktop_overlay_win_ = XCB_WINDOW_NONE;
    }
    if (desktop_overlay_cmap_ != XCB_NONE) {
        xcb_free_colormap(conn_, desktop_overlay_cmap_);
        desktop_overlay_cmap_ = XCB_NONE;
    }
    desktop_overlay_mapped_ = false;
    desktop_overlay_argb_ = false;
}

void WindowManager::sync_desktop_overlay() {
    if (!conn_ || !screen_) return;
    const bool need_overlay = !desktop_windows_.empty() &&
        ((settings_.show_desktop_icons && !desktop_items_.empty()) ||
         settings_.show_desktop_clock || desktop_rubberband_active_);
    if (!need_overlay) {
        if (desktop_overlay_win_ != XCB_WINDOW_NONE) {
            destroy_desktop_overlay();
            trim_heap_pages();
        }
        return;
    }

    if (monitors_.empty()) {
        monitors_ = query_monitors(conn_, screen_);
    }
    const Rect pmon = primary_monitor(monitors_).rect;
    const bool want_argb = compositor_active_ && (argb32_visual_ != XCB_NONE);

    if (desktop_overlay_win_ != XCB_WINDOW_NONE && desktop_overlay_argb_ != want_argb) {
        destroy_alt_tab();
        destroy_snap_picker();
        destroy_desktop_overlay();
    }

    if (desktop_overlay_win_ == XCB_WINDOW_NONE) {
        desktop_overlay_rect_ = pmon;
        desktop_overlay_argb_ = want_argb;
        desktop_overlay_win_ = xcb_generate_id(conn_);

        if (want_argb) {
            desktop_overlay_cmap_ = xcb_generate_id(conn_);
            xcb_create_colormap(conn_, XCB_COLORMAP_ALLOC_NONE, desktop_overlay_cmap_,
                                screen_->root, argb32_visual_);
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
            const uint32_t vals[] = {0, 0, 1, XCB_EVENT_MASK_EXPOSURE, desktop_overlay_cmap_};
            xcb_create_window(conn_, 32, desktop_overlay_win_, screen_->root,
                              pmon.x, pmon.y, pmon.width, pmon.height, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, argb32_visual_, mask, vals);
        } else {
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
            const uint32_t vals[] = {theme::kRootBg, 0, 1, XCB_EVENT_MASK_EXPOSURE};
            xcb_create_window(conn_, XCB_COPY_FROM_PARENT, desktop_overlay_win_, screen_->root,
                              pmon.x, pmon.y, pmon.width, pmon.height, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, screen_->root_visual, mask, vals);
        }

        desktop_overlay_gc_ = xcb_generate_id(conn_);
        const uint32_t gc_vals[] = {0, 0, 0};
        xcb_create_gc(conn_, desktop_overlay_gc_, desktop_overlay_win_,
                      XCB_GC_FOREGROUND | XCB_GC_BACKGROUND | XCB_GC_GRAPHICS_EXPOSURES, gc_vals);

        if (ewmh_initialized_) {
            xcb_ewmh_set_wm_name(&ewmh_, desktop_overlay_win_, 21, "lunar-desktop-overlay");
        }
        set_window_input_passthrough(conn_, desktop_overlay_win_, true);
    } else if (desktop_overlay_rect_.x != pmon.x || desktop_overlay_rect_.y != pmon.y ||
               desktop_overlay_rect_.width != pmon.width || desktop_overlay_rect_.height != pmon.height) {
        desktop_overlay_rect_ = pmon;
        const uint32_t cfg[] = {
            static_cast<uint32_t>(static_cast<int32_t>(pmon.x)),
            static_cast<uint32_t>(static_cast<int32_t>(pmon.y)),
            pmon.width, pmon.height
        };
        xcb_configure_window(conn_, desktop_overlay_win_,
                             XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                                 XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                             cfg);
    }

    if (!desktop_overlay_mapped_) {
        xcb_map_window(conn_, desktop_overlay_win_);
        desktop_overlay_mapped_ = true;
    }
    stacking_dirty_ = true;
    raise_docks();
    render_desktop_overlay();
}

void WindowManager::render_desktop_overlay() {
    if (!conn_ || !screen_ || desktop_overlay_win_ == XCB_WINDOW_NONE ||
        desktop_overlay_gc_ == XCB_NONE || !desktop_overlay_mapped_) {
        return;
    }
    const Rect pmon = desktop_overlay_rect_;
    const int ow = static_cast<int>(pmon.width);
    const int oh = static_cast<int>(pmon.height);
    if (ow <= 0 || oh <= 0) return;

    overlay_pixels_.assign(static_cast<size_t>(ow) * oh, desktop_overlay_argb_ ? 0u : theme::kRootBg);
    std::vector<xcb_rectangle_t> bound_rects;

    auto render_box = [&](int bx, int by, int bw, int bh, auto&& draw_fn) {
        const int x0 = std::max(0, bx);
        const int y0 = std::max(0, by);
        const int x1 = std::min(ow, bx + bw);
        const int y1 = std::min(oh, by + bh);
        const int rw = x1 - x0;
        const int rh = y1 - y0;
        if (rw <= 0 || rh <= 0) return;

        bound_rects.push_back(xcb_rectangle_t{
            static_cast<int16_t>(x0), static_cast<int16_t>(y0),
            static_cast<uint16_t>(rw), static_cast<uint16_t>(rh)
        });

        const int ox = pmon.x + x0;
        const int oy = pmon.y + y0;
        if (!desktop_overlay_argb_) {
            ImageBuffer flat;
            flat.width = static_cast<uint16_t>(rw);
            flat.height = static_cast<uint16_t>(rh);
            flat.pixels.resize(static_cast<size_t>(rw) * rh);
            for (int row = 0; row < rh; ++row) {
                std::copy_n(overlay_pixels_.data() + static_cast<size_t>(y0 + row) * ow + x0,
                            rw, flat.pixels.data() + static_cast<size_t>(row) * rw);
            }
            draw_fn(flat, ox, oy);
            for (int row = 0; row < rh; ++row) {
                std::copy_n(flat.pixels.data() + static_cast<size_t>(row) * rw,
                            rw, overlay_pixels_.data() + static_cast<size_t>(y0 + row) * ow + x0);
            }
            return;
        }

        ImageBuffer buf_b, buf_w;
        buf_b.width = buf_w.width = static_cast<uint16_t>(rw);
        buf_b.height = buf_w.height = static_cast<uint16_t>(rh);
        buf_b.pixels.assign(static_cast<size_t>(rw) * rh, 0x00000000u);
        buf_w.pixels.assign(static_cast<size_t>(rw) * rh, 0x00FFFFFFu);
        draw_fn(buf_b, ox, oy);
        draw_fn(buf_w, ox, oy);

        for (int row = 0; row < rh; ++row) {
            uint32_t* dst = overlay_pixels_.data() + static_cast<size_t>(y0 + row) * ow + x0;
            const uint32_t* sb = buf_b.pixels.data() + static_cast<size_t>(row) * rw;
            const uint32_t* sw = buf_w.pixels.data() + static_cast<size_t>(row) * rw;
            for (int col = 0; col < rw; ++col) {
                const uint32_t bpx = sb[col];
                const uint32_t wpx = sw[col];
                if (bpx == 0x00000000u && wpx == 0x00FFFFFFu) continue;
                const int rb = static_cast<int>((bpx >> 16) & 0xFF);
                const int gb = static_cast<int>((bpx >> 8) & 0xFF);
                const int bb = static_cast<int>(bpx & 0xFF);
                const int rwc = static_cast<int>((wpx >> 16) & 0xFF);
                const int gwc = static_cast<int>((wpx >> 8) & 0xFF);
                const int bwc = static_cast<int>(wpx & 0xFF);
                const int inv_a = std::clamp(
                    (std::max(0, rwc - rb) + std::max(0, gwc - gb) + std::max(0, bwc - bb) + 1) / 3,
                    0, 255);
                const int a = 255 - inv_a;
                if (a <= 0) continue;
                const uint32_t r = static_cast<uint32_t>(std::min(rb, a));
                const uint32_t g = static_cast<uint32_t>(std::min(gb, a));
                const uint32_t bl = static_cast<uint32_t>(std::min(bb, a));
                const uint32_t d = dst[col];
                if (d == 0u || a >= 255) {
                    dst[col] = (static_cast<uint32_t>(a) << 24) | (r << 16) | (g << 8) | bl;
                } else {
                    const uint32_t da = (d >> 24) & 0xFFu;
                    const uint32_t dr = (d >> 16) & 0xFFu;
                    const uint32_t dg = (d >> 8) & 0xFFu;
                    const uint32_t db = d & 0xFFu;
                    const uint32_t inv_sa = 255u - static_cast<uint32_t>(a);
                    const uint32_t out_a = std::min<uint32_t>(255u, static_cast<uint32_t>(a) + ((da * inv_sa + 127u) / 255u));
                    const uint32_t out_r = std::min<uint32_t>(out_a, r + ((dr * inv_sa + 127u) / 255u));
                    const uint32_t out_g = std::min<uint32_t>(out_a, g + ((dg * inv_sa + 127u) / 255u));
                    const uint32_t out_b = std::min<uint32_t>(out_a, bl + ((db * inv_sa + 127u) / 255u));
                    dst[col] = (out_a << 24) | (out_r << 16) | (out_g << 8) | out_b;
                }
            }
        }
    };

    if (settings_.show_desktop_icons && !desktop_items_.empty()) {
        int start_x = 0, start_y = 0, cell_w = 88, cell_h = 96, icon_sz = 44, max_rows = 1, max_cols = 1;
        desktop_icon_layout(start_x, start_y, cell_w, cell_h, icon_sz, max_rows, max_cols);

        const bool has_drag = desktop_drag_active_ && desktop_drag_idx_ >= 0 &&
                              static_cast<size_t>(desktop_drag_idx_) < desktop_items_.size() &&
                              desktop_drag_hover_col_ >= 0 && desktop_drag_hover_row_ >= 0;
        const int dcol = has_drag ? (desktop_drag_hover_col_ - desktop_items_[desktop_drag_idx_].grid_col) : 0;
        const int drow = has_drag ? (desktop_drag_hover_row_ - desktop_items_[desktop_drag_idx_].grid_row) : 0;
        const std::vector<int> active_grp =
            desktop_drag_group_.empty() ? std::vector<int>{desktop_drag_idx_} : desktop_drag_group_;

        if (has_drag) {
            const uint32_t acc_prim = accent_primary_rgb(settings_.accent_color);
            const uint32_t acc_tint = accent_tint_rgb(settings_.accent_color);
            for (int gidx : active_grp) {
                if (gidx < 0 || static_cast<size_t>(gidx) >= desktop_items_.size()) continue;
                const int tc = std::clamp(desktop_items_[gidx].grid_col + dcol, 0, max_cols - 1);
                const int tr = std::clamp(desktop_items_[gidx].grid_row + drow, 0, max_rows - 1);
                const int hx = start_x + tc * cell_w - pmon.x;
                const int hy = start_y + tr * cell_h - pmon.y;
                render_box(hx, hy, cell_w, cell_h, [&](ImageBuffer& img, int ox, int oy) {
                    const int lx = start_x + tc * cell_w - ox;
                    const int ly = start_y + tr * cell_h - oy;
                    fill_rounded_rect_aa(img, static_cast<float>(lx + 2), static_cast<float>(ly + 2),
                                         static_cast<float>(cell_w - 4), static_cast<float>(cell_h - 4),
                                         12.0f, acc_tint, 0.34f);
                    stroke_rounded_rect_aa(img, static_cast<float>(lx + 2.5f), static_cast<float>(ly + 2.5f),
                                           static_cast<float>(cell_w - 5), static_cast<float>(cell_h - 5),
                                           12.0f, 1.8f, acc_prim, 0.85f);
                });
            }
        }

        auto is_being_dragged = [&](int idx) -> bool {
            if (!desktop_drag_active_) return false;
            if (idx == desktop_drag_idx_) return true;
            return std::find(desktop_drag_group_.begin(), desktop_drag_group_.end(), idx) !=
                   desktop_drag_group_.end();
        };

        for (size_t i = 0; i < desktop_items_.size(); ++i) {
            if (is_being_dragged(static_cast<int>(i))) continue;
            const auto& item = desktop_items_[i];
            if (item.grid_col < 0 || item.grid_row < 0) continue;
            const int bx = start_x + item.grid_col * cell_w - pmon.x;
            const int by = start_y + item.grid_row * cell_h - pmon.y;
            if (bx + cell_w > ow) continue;
            render_box(bx, by, cell_w, cell_h, [&](ImageBuffer& img, int ox, int oy) {
                draw_single_desktop_item(img, item,
                                         start_x + item.grid_col * cell_w - ox,
                                         start_y + item.grid_row * cell_h - oy,
                                         cell_w, cell_h, icon_sz,
                                         is_desktop_item_selected(static_cast<int>(i)), false);
            });
        }

        if (desktop_drag_active_ && desktop_drag_idx_ >= 0 &&
            static_cast<size_t>(desktop_drag_idx_) < desktop_items_.size()) {
            const auto& anchor = desktop_items_[desktop_drag_idx_];
            for (int gidx : active_grp) {
                if (gidx < 0 || static_cast<size_t>(gidx) >= desktop_items_.size()) continue;
                const auto& gitem = desktop_items_[gidx];
                const int gx_abs = static_cast<int>(desktop_drag_cur_x_) - cell_w / 2 +
                                   (gitem.grid_col - anchor.grid_col) * cell_w;
                const int gy_abs = static_cast<int>(desktop_drag_cur_y_) - cell_h / 2 +
                                   (gitem.grid_row - anchor.grid_row) * cell_h;
                render_box(gx_abs - pmon.x, gy_abs - pmon.y, cell_w, cell_h,
                           [&](ImageBuffer& img, int ox, int oy) {
                               draw_single_desktop_item(img, gitem,
                                                        gx_abs - ox, gy_abs - oy,
                                                        cell_w, cell_h, icon_sz, true, true);
                           });
            }
        }
    }

    if (desktop_rubberband_active_) {
        const int rx0 = std::min(rubberband_start_x_, rubberband_cur_x_);
        const int ry0 = std::min(rubberband_start_y_, rubberband_cur_y_);
        const int rx1 = std::max(rubberband_start_x_, rubberband_cur_x_);
        const int ry1 = std::max(rubberband_start_y_, rubberband_cur_y_);
        const int rw = rx1 - rx0 + 4;
        const int rh = ry1 - ry0 + 4;
        render_box(rx0 - 2 - pmon.x, ry0 - 2 - pmon.y, rw, rh,
                   [&](ImageBuffer& img, int ox, int oy) {
                       draw_desktop_rubberband(img, ox, oy);
                   });
    }

    if (settings_.show_desktop_clock && has_title_font_) {
        const Rect wa = strut_workarea_for_monitor(pmon);
        const int card_w = 236;
        const int card_h = 88;
        const int right_edge = std::min<int>(pmon.x + pmon.width, wa.x + wa.width);
        const int top_edge = std::max<int>(pmon.y, wa.y);
        const int bx = right_edge - card_w - 22 - pmon.x;
        const int by = top_edge + 20 - pmon.y;
        render_box(bx, by, card_w, card_h, [&](ImageBuffer& img, int ox, int oy) {
            draw_desktop_clock(img, ox, oy);
        });
    }

    if (!desktop_overlay_argb_) {
        set_window_bounding_rects(conn_, desktop_overlay_win_, bound_rects);
    }

    const uint8_t depth = desktop_overlay_argb_ ? 32 : screen_->root_depth;
    overlay_shm_blitter_.upload_subrect(
        conn_, screen_, desktop_overlay_win_, desktop_overlay_gc_,
        static_cast<uint16_t>(ow), static_cast<uint16_t>(oh),
        0, 0, 0, 0, static_cast<uint16_t>(ow), static_cast<uint16_t>(oh),
        overlay_pixels_, depth);
    // Free 8MB+ staging buffer between rare overlay repaints
    std::vector<uint32_t>().swap(overlay_pixels_);
}

void WindowManager::terminate_session() {
    const pid_t self_pid = getpid();
    const char* xephyr = std::getenv("LUNAR_XEPHYR");
    const bool is_xephyr = (xephyr && *xephyr == '1');
    const std::string uid_s = std::to_string(getuid());
    const std::vector<std::string> pid_files = is_xephyr
        ? std::vector<std::string>{"/tmp/lunar-de-x2.pids", "/tmp/lunar-de-x2-" + uid_s + ".pids"}
        : std::vector<std::string>{"/tmp/lunar-de-pids-" + uid_s + ".txt", "/tmp/lunar-de-pids.txt"};
    std::string line;
    for (const auto& pid_path : pid_files) {
        std::ifstream pids_in(pid_path);
        while (std::getline(pids_in, line)) {
            const long p = std::strtol(line.c_str(), nullptr, 10);
            if (p > 1 && static_cast<pid_t>(p) != self_pid) {
                kill(static_cast<pid_t>(p), SIGTERM);
            }
        }
    }
    const std::string lw_pid_file = "/tmp/lunar-live-wallpaper-" + display_tag_ + ".pid";
    std::ifstream lw_in(lw_pid_file);
    if (std::getline(lw_in, line)) {
        const long lwp = std::strtol(line.c_str(), nullptr, 10);
        if (lwp > 1) {
            kill(static_cast<pid_t>(lwp), SIGTERM);
        }
    }
    if (is_xephyr) {
        std::ifstream x_in("/tmp/lunar-xephyr.pid");
        if (std::getline(x_in, line)) {
            const long xp = std::strtol(line.c_str(), nullptr, 10);
            if (xp > 1) {
                kill(static_cast<pid_t>(xp), SIGTERM);
            }
        }
    }
}

void WindowManager::setup_ewmh() {
    xcb_intern_atom_cookie_t* cookies = xcb_ewmh_init_atoms(conn_, &ewmh_);
    if (!xcb_ewmh_init_atoms_replies(&ewmh_, cookies, nullptr)) {
        std::cerr << "lunar-wm: warning: partial failure initializing EWMH atoms\n";
    }
    ewmh_initialized_ = true;

    wm_check_win_ = xcb_generate_id(conn_);
    const uint32_t check_ev_mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(conn_, XCB_COPY_FROM_PARENT, wm_check_win_, screen_->root,
                      -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
                      XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &check_ev_mask);

    xcb_ewmh_set_supporting_wm_check(&ewmh_, screen_->root, wm_check_win_);
    xcb_ewmh_set_supporting_wm_check(&ewmh_, wm_check_win_, wm_check_win_);
    xcb_ewmh_set_wm_name(&ewmh_, wm_check_win_, 8, "lunar-wm");
    xcb_ewmh_set_wm_pid(&ewmh_, wm_check_win_, static_cast<uint32_t>(getpid()));
    {
        static constexpr char kWmClass[] = "lunar-wm\0LunarWM";
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, wm_check_win_,
                            XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                            sizeof(kWmClass), kWmClass);
    }

    net_wm_state_focused_atom_ = intern_atom(conn_, "_NET_WM_STATE_FOCUSED");
    lunar_bg_input_atom_ = intern_atom(conn_, "_LUNAR_BG_INPUT");
    lunar_bg_focus_gen_atom_ = intern_atom(conn_, "_LUNAR_BG_FOCUS_GEN");
    lunar_user_kbd_atom_ = intern_atom(conn_, "_LUNAR_USER_KBD");
    if (lunar_user_kbd_atom_ != XCB_ATOM_NONE) {
        auto ck = xcb_get_property(conn_, 0, screen_->root, lunar_user_kbd_atom_,
                                   XCB_ATOM_CARDINAL, 0, 3);
        UniqueMalloc<xcb_get_property_reply_t> rep(xcb_get_property_reply(conn_, ck, nullptr));
        if (rep && rep->format == 32 && xcb_get_property_value_length(rep.get()) >= 4) {
            const int n = xcb_get_property_value_length(rep.get()) / 4;
            const uint32_t* vals = reinterpret_cast<const uint32_t*>(xcb_get_property_value(rep.get()));
            if (vals[0] > 3 && vals[0] <= 0xFFFFu) {
                user_kbd_device_id_ = static_cast<uint16_t>(vals[0]);
            }
            if (n >= 3 && vals[1] > 2 && vals[1] <= 0xFFFFu && vals[2] != 0) {
                user_ptr_device_id_ = static_cast<uint16_t>(vals[1]);
                mpx_invis_cursors_[user_ptr_device_id_] = static_cast<xcb_cursor_t>(vals[2]);
            }
        }
    }

    const std::array<xcb_atom_t, 47> raw_supported = {
        ewmh_._NET_SUPPORTED,
        ewmh_._NET_SUPPORTING_WM_CHECK,
        ewmh_._NET_ACTIVE_WINDOW,
        ewmh_._NET_CLIENT_LIST,
        ewmh_._NET_CLIENT_LIST_STACKING,
        ewmh_._NET_WORKAREA,
        ewmh_._NET_NUMBER_OF_DESKTOPS,
        ewmh_._NET_CURRENT_DESKTOP,
        ewmh_._NET_DESKTOP_NAMES,
        ewmh_._NET_WM_NAME,
        ewmh_._NET_WM_PID,
        ewmh_._NET_WM_DESKTOP,
        ewmh_._NET_FRAME_EXTENTS,
        ewmh_._NET_WM_WINDOW_TYPE,
        ewmh_._NET_WM_WINDOW_TYPE_DESKTOP,
        ewmh_._NET_WM_WINDOW_TYPE_DOCK,
        ewmh_._NET_WM_WINDOW_TYPE_TOOLBAR,
        ewmh_._NET_WM_WINDOW_TYPE_MENU,
        ewmh_._NET_WM_WINDOW_TYPE_UTILITY,
        ewmh_._NET_WM_WINDOW_TYPE_SPLASH,
        ewmh_._NET_WM_WINDOW_TYPE_DIALOG,
        ewmh_._NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
        ewmh_._NET_WM_WINDOW_TYPE_POPUP_MENU,
        ewmh_._NET_WM_WINDOW_TYPE_TOOLTIP,
        ewmh_._NET_WM_WINDOW_TYPE_NOTIFICATION,
        ewmh_._NET_WM_WINDOW_TYPE_COMBO,
        ewmh_._NET_WM_WINDOW_TYPE_DND,
        ewmh_._NET_WM_WINDOW_TYPE_NORMAL,
        ewmh_._NET_WM_STRUT_PARTIAL,
        ewmh_._NET_WM_STRUT,
        ewmh_._NET_WM_STATE,
        ewmh_._NET_WM_STATE_MODAL,
        ewmh_._NET_WM_STATE_STICKY,
        ewmh_._NET_WM_STATE_MAXIMIZED_VERT,
        ewmh_._NET_WM_STATE_MAXIMIZED_HORZ,
        ewmh_._NET_WM_STATE_SKIP_TASKBAR,
        ewmh_._NET_WM_STATE_SKIP_PAGER,
        ewmh_._NET_WM_STATE_HIDDEN,
        ewmh_._NET_WM_STATE_FULLSCREEN,
        ewmh_._NET_WM_STATE_ABOVE,
        ewmh_._NET_WM_STATE_DEMANDS_ATTENTION,
        net_wm_state_focused_atom_,
        lunar_bg_input_atom_,
        lunar_bg_focus_gen_atom_,
        ewmh_._NET_CLOSE_WINDOW,
        ewmh_._NET_WM_MOVERESIZE,
        ewmh_._NET_MOVERESIZE_WINDOW,
    };
    std::vector<xcb_atom_t> supported;
    supported.reserve(raw_supported.size());
    for (xcb_atom_t a : raw_supported) {
        if (a != XCB_ATOM_NONE) {
            supported.push_back(a);
        }
    }

    xcb_ewmh_set_supported(&ewmh_, screen_idx_,
                           static_cast<uint32_t>(supported.size()), supported.data());
    xcb_ewmh_set_number_of_desktops(&ewmh_, screen_idx_, num_desktops_);
    update_desktop_names();
    {
        uint32_t existing_desk = 0;
        auto cur_desk_cookie = xcb_ewmh_get_current_desktop(&ewmh_, screen_idx_);
        if (xcb_ewmh_get_current_desktop_reply(&ewmh_, cur_desk_cookie, &existing_desk, nullptr) &&
            existing_desk < num_desktops_) {
            current_desktop_ = existing_desk;
        }
    }
    xcb_ewmh_set_current_desktop(&ewmh_, screen_idx_, current_desktop_);
    xcb_ewmh_set_active_window(&ewmh_, screen_idx_, XCB_WINDOW_NONE);
    xcb_ewmh_set_client_list(&ewmh_, screen_idx_, 0, nullptr);
    xcb_ewmh_set_client_list_stacking(&ewmh_, screen_idx_, 0, nullptr);
}

void WindowManager::update_desktop_names() {
    if (!ewmh_initialized_) return;
    std::string names;
    for (uint32_t i = 0; i < num_desktops_; ++i) {
        names += "Workspace " + std::to_string(i + 1);
        names.push_back('\0');
    }
    xcb_ewmh_set_desktop_names(&ewmh_, screen_idx_,
                               static_cast<uint32_t>(names.size()), names.data());
}

void WindowManager::setup_randr() {
    const xcb_query_extension_reply_t* ext =
        xcb_get_extension_data(conn_, &xcb_randr_id);
    if (ext && ext->present) {
        randr_available_ = true;
        randr_first_event_ = ext->first_event;
        xcb_randr_select_input(conn_, screen_->root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
    }
}

void WindowManager::setup_keys() {
    keysyms_ = xcb_key_symbols_alloc(conn_);
    if (!keysyms_) {
        std::cerr << "lunar-wm: warning: failed to allocate xcb_key_symbols\n";
        return;
    }

    UniqueMalloc<xcb_keycode_t> numlock_codes(
        xcb_key_symbols_get_keycode(keysyms_, XK_Num_Lock));
    if (numlock_codes && numlock_codes.get()[0] != XCB_NO_SYMBOL) {
        numlock_mask_ = detect_numlock_mask(conn_, numlock_codes.get()[0]);
    }

    grab_keys();
}

void WindowManager::rebuild_key_bindings() {
    key_bindings_.clear();
    struct ActionSpec {
        ShortcutAction action;
        const std::string LunarSettings::* member;
        uint32_t min_desktops = 0;
    };
    const std::array<ActionSpec, 39> kSpecs = {{
        {ShortcutAction::Terminal, &LunarSettings::shortcut_terminal, 0},
        {ShortcutAction::RunDialog, &LunarSettings::shortcut_run_dialog, 0},
        {ShortcutAction::AppMenu, &LunarSettings::shortcut_app_menu, 0},
        {ShortcutAction::AppsGrid, &LunarSettings::shortcut_apps_grid, 0},
        {ShortcutAction::Settings, &LunarSettings::shortcut_settings, 0},
        {ShortcutAction::GeminiLive, &LunarSettings::shortcut_gemini_live, 0},
        {ShortcutAction::BackgroundApps, &LunarSettings::shortcut_background_apps, 0},
        {ShortcutAction::ScreenshotArea, &LunarSettings::shortcut_screenshot_area, 0},
        {ShortcutAction::RecordScreen, &LunarSettings::shortcut_record_screen, 0},
        {ShortcutAction::CloseWindow, &LunarSettings::shortcut_close_window, 0},
        {ShortcutAction::CloseWindow, &LunarSettings::shortcut_close_window_alt, 0},
        {ShortcutAction::CycleWindows, &LunarSettings::shortcut_cycle_windows, 0},
        {ShortcutAction::Maximize, &LunarSettings::shortcut_maximize, 0},
        {ShortcutAction::Restore, &LunarSettings::shortcut_restore, 0},
        {ShortcutAction::ToggleMaximize, &LunarSettings::shortcut_toggle_maximize, 0},
        {ShortcutAction::Fullscreen, &LunarSettings::shortcut_fullscreen, 0},
        {ShortcutAction::SnapLeft, &LunarSettings::shortcut_snap_left, 0},
        {ShortcutAction::SnapRight, &LunarSettings::shortcut_snap_right, 0},
        {ShortcutAction::Workspace1, &LunarSettings::shortcut_workspace_1, 1},
        {ShortcutAction::Workspace2, &LunarSettings::shortcut_workspace_2, 2},
        {ShortcutAction::Workspace3, &LunarSettings::shortcut_workspace_3, 3},
        {ShortcutAction::Workspace4, &LunarSettings::shortcut_workspace_4, 4},
        {ShortcutAction::Workspace5, &LunarSettings::shortcut_workspace_5, 5},
        {ShortcutAction::Workspace6, &LunarSettings::shortcut_workspace_6, 6},
        {ShortcutAction::Workspace7, &LunarSettings::shortcut_workspace_7, 7},
        {ShortcutAction::Workspace8, &LunarSettings::shortcut_workspace_8, 8},
        {ShortcutAction::Workspace9, &LunarSettings::shortcut_workspace_9, 9},
        {ShortcutAction::MoveWorkspace1, &LunarSettings::shortcut_move_workspace_1, 1},
        {ShortcutAction::MoveWorkspace2, &LunarSettings::shortcut_move_workspace_2, 2},
        {ShortcutAction::MoveWorkspace3, &LunarSettings::shortcut_move_workspace_3, 3},
        {ShortcutAction::MoveWorkspace4, &LunarSettings::shortcut_move_workspace_4, 4},
        {ShortcutAction::MoveWorkspace5, &LunarSettings::shortcut_move_workspace_5, 5},
        {ShortcutAction::MoveWorkspace6, &LunarSettings::shortcut_move_workspace_6, 6},
        {ShortcutAction::MoveWorkspace7, &LunarSettings::shortcut_move_workspace_7, 7},
        {ShortcutAction::MoveWorkspace8, &LunarSettings::shortcut_move_workspace_8, 8},
        {ShortcutAction::MoveWorkspace9, &LunarSettings::shortcut_move_workspace_9, 9},
        {ShortcutAction::WorkspacePrev, &LunarSettings::shortcut_workspace_prev, 0},
        {ShortcutAction::WorkspaceNext, &LunarSettings::shortcut_workspace_next, 0},
        {ShortcutAction::ExitWm, &LunarSettings::shortcut_exit_wm, 0},
    }};
    for (const auto& sp : kSpecs) {
        if (sp.min_desktops > 0 && num_desktops_ < sp.min_desktops) continue;
        const ParsedShortcut ps = parse_shortcut_spec(settings_.*(sp.member));
        if (ps.valid) {
            key_bindings_.push_back(KeyBinding{sp.action, ps.mods, ps.keysym});
            if (sp.action == ShortcutAction::CycleWindows) {
                key_bindings_.push_back(KeyBinding{
                    ShortcutAction::CycleWindowsPrev,
                    static_cast<uint16_t>(ps.mods | XCB_MOD_MASK_SHIFT),
                    ps.keysym
                });
            }
        }
    }
    if (detail::lower_ascii(detail::trim_ws(settings_.shortcut_gemini_live)) == "super+g") {
        const uint16_t ssg_mods = XCB_MOD_MASK_4 | XCB_MOD_MASK_SHIFT;
        const bool taken = std::any_of(key_bindings_.begin(), key_bindings_.end(), [&](const KeyBinding& b) {
            return b.mods == ssg_mods && b.keysym == XK_g;
        });
        if (!taken) {
            key_bindings_.push_back(KeyBinding{ShortcutAction::GeminiLive, ssg_mods, XK_g});
        }
    }

    // Built-in Lock Screen (Super+L), Clipboard History (Super+V), Workspace Overview (Super+W),
    // and Hardware Volume / Brightness / Media OSD keys (only if not already bound by user).
    auto add_if_free = [&](ShortcutAction act, uint16_t mods, xcb_keysym_t ks) {
        const bool taken = std::any_of(key_bindings_.begin(), key_bindings_.end(), [&](const KeyBinding& b) {
            return b.mods == mods && b.keysym == ks;
        });
        if (!taken) {
            key_bindings_.push_back(KeyBinding{act, mods, ks});
        }
    };
    add_if_free(ShortcutAction::LockScreen, XCB_MOD_MASK_4, XK_l);
    add_if_free(ShortcutAction::ClipboardHistory, XCB_MOD_MASK_4, XK_v);
    add_if_free(ShortcutAction::WorkspaceOverview, XCB_MOD_MASK_4, XK_w);
    add_if_free(ShortcutAction::VolUp, 0, 0x1008FF13u /*XF86AudioRaiseVolume*/);
    add_if_free(ShortcutAction::VolDown, 0, 0x1008FF11u /*XF86AudioLowerVolume*/);
    add_if_free(ShortcutAction::VolMute, 0, 0x1008FF12u /*XF86AudioMute*/);
    add_if_free(ShortcutAction::MediaPlay, 0, 0x1008FF14u /*XF86AudioPlay*/);
    add_if_free(ShortcutAction::MediaNext, 0, 0x1008FF17u /*XF86AudioNext*/);
    add_if_free(ShortcutAction::MediaPrev, 0, 0x1008FF16u /*XF86AudioPrev*/);
    add_if_free(ShortcutAction::BriUp, 0, 0x1008FF02u /*XF86MonBrightnessUp*/);
    add_if_free(ShortcutAction::BriDown, 0, 0x1008FF03u /*XF86MonBrightnessDown*/);
}

void WindowManager::grab_keys() {
    if (!keysyms_) return;
    xcb_ungrab_key(conn_, XCB_GRAB_ANY, screen_->root, XCB_MOD_MASK_ANY);
    rebuild_key_bindings();

    const std::array<uint16_t, 4> lock_variants = {
        0,
        XCB_MOD_MASK_LOCK,
        numlock_mask_,
        static_cast<uint16_t>(XCB_MOD_MASK_LOCK | numlock_mask_),
    };

    auto grab_combo = [&](uint16_t base_mods, xcb_keysym_t ks) {
        UniqueMalloc<xcb_keycode_t> codes(xcb_key_symbols_get_keycode(keysyms_, ks));
        if (!codes) return;
        for (xcb_keycode_t* kc = codes.get(); *kc != XCB_NO_SYMBOL; ++kc) {
            for (uint16_t lm : lock_variants) {
                xcb_grab_key(conn_, 1, screen_->root,
                             static_cast<uint16_t>(base_mods | lm), *kc,
                             XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
            }
        }
    };

    for (const auto& b : key_bindings_) {
        grab_combo(b.mods, b.keysym);
        if (b.keysym == XK_Tab && (b.mods & XCB_MOD_MASK_SHIFT)) {
            grab_combo(b.mods, XK_ISO_Left_Tab);
        }
    }
    grab_combo(0, XK_Super_L);
    grab_combo(0, XK_Super_R);
}

void WindowManager::grab_client_buttons(xcb_window_t win) {
    const std::array<uint16_t, 4> extra_masks = {
        0,
        XCB_MOD_MASK_LOCK,
        numlock_mask_,
        static_cast<uint16_t>(XCB_MOD_MASK_LOCK | numlock_mask_),
    };

    for (uint16_t extra : extra_masks) {
        for (uint8_t btn : {static_cast<uint8_t>(XCB_BUTTON_INDEX_1),
                            static_cast<uint8_t>(XCB_BUTTON_INDEX_3)}) {
            xcb_grab_button(conn_, 0, win,
                            XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                                XCB_EVENT_MASK_POINTER_MOTION,
                            XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                            XCB_WINDOW_NONE, XCB_CURSOR_NONE,
                            btn, static_cast<uint16_t>(XCB_MOD_MASK_4 | extra));
        }
    }
    update_client_click_grab(win);
}

namespace {

struct XcbXiApi {
    using QueryVerFn = uint32_t (*)(xcb_connection_t*, uint16_t, uint16_t);
    using QueryVerReplyFn = void* (*)(xcb_connection_t*, uint32_t, xcb_generic_error_t**);
    using SetClientPtrFn = xcb_void_cookie_t (*)(xcb_connection_t*, xcb_window_t, uint16_t);
    using SetFocusFn = xcb_void_cookie_t (*)(xcb_connection_t*, xcb_window_t, xcb_timestamp_t, uint16_t);
    using ChangeCursorFn = xcb_void_cookie_t (*)(xcb_connection_t*, xcb_window_t, xcb_cursor_t, uint16_t);
    using AllowEventsFn = xcb_void_cookie_t (*)(xcb_connection_t*, xcb_timestamp_t, uint16_t,
                                                uint8_t, uint32_t, xcb_window_t);
    using PassiveGrabFn = uint32_t (*)(xcb_connection_t*, xcb_timestamp_t, xcb_window_t,
                                       xcb_cursor_t, uint32_t, uint16_t, uint16_t, uint16_t,
                                       uint8_t, uint8_t, uint8_t, uint8_t,
                                       const uint32_t*, const uint32_t*);
    using PassiveUngrabFn = xcb_void_cookie_t (*)(xcb_connection_t*, xcb_window_t, uint32_t,
                                                  uint16_t, uint16_t, uint8_t, const uint32_t*);

    void* handle = nullptr;
    QueryVerFn query_version = nullptr;
    QueryVerReplyFn query_version_reply = nullptr;
    SetClientPtrFn set_client_pointer = nullptr;
    SetFocusFn set_focus = nullptr;
    ChangeCursorFn change_cursor = nullptr;
    AllowEventsFn allow_events = nullptr;
    PassiveGrabFn passive_grab = nullptr;
    PassiveUngrabFn passive_ungrab = nullptr;

    static const XcbXiApi& get() {
        static const XcbXiApi api = []() {
            XcbXiApi a;
            a.handle = dlopen("libxcb-xinput.so.0", RTLD_LAZY | RTLD_LOCAL);
            if (!a.handle) {
                a.handle = dlopen("libxcb-xinput.so", RTLD_LAZY | RTLD_LOCAL);
            }
            if (a.handle) {
                a.query_version = reinterpret_cast<QueryVerFn>(
                    dlsym(a.handle, "xcb_input_xi_query_version"));
                a.query_version_reply = reinterpret_cast<QueryVerReplyFn>(
                    dlsym(a.handle, "xcb_input_xi_query_version_reply"));
                a.set_client_pointer = reinterpret_cast<SetClientPtrFn>(
                    dlsym(a.handle, "xcb_input_xi_set_client_pointer"));
                a.set_focus = reinterpret_cast<SetFocusFn>(
                    dlsym(a.handle, "xcb_input_xi_set_focus"));
                a.change_cursor = reinterpret_cast<ChangeCursorFn>(
                    dlsym(a.handle, "xcb_input_xi_change_cursor"));
                a.allow_events = reinterpret_cast<AllowEventsFn>(
                    dlsym(a.handle, "xcb_input_xi_allow_events"));
                a.passive_grab = reinterpret_cast<PassiveGrabFn>(
                    dlsym(a.handle, "xcb_input_xi_passive_grab_device"));
                a.passive_ungrab = reinterpret_cast<PassiveUngrabFn>(
                    dlsym(a.handle, "xcb_input_xi_passive_ungrab_device"));
            }
            return a;
        }();
        return api;
    }

    bool ready() const noexcept {
        return query_version && query_version_reply && set_client_pointer &&
               allow_events && passive_grab && passive_ungrab;
    }
};

struct XiDeviceEventXcb {
    uint8_t  response_type;
    uint8_t  extension;
    uint16_t sequence;
    uint32_t length;
    uint16_t event_type;
    uint16_t deviceid;
    xcb_timestamp_t time;
    uint32_t detail;
    xcb_window_t root;
    xcb_window_t event;
    xcb_window_t child;
    uint32_t full_sequence;
    int32_t  root_x;
    int32_t  root_y;
    int32_t  event_x;
    int32_t  event_y;
};

constexpr uint16_t kCorePointerDeviceId = 2;
constexpr uint16_t kXiAllMasterDevices = 1;
constexpr uint16_t kXiEvButtonPress = 4;
constexpr uint8_t  kXiGrabTypeButton = 0;
constexpr uint8_t  kXiGrabModeSync = 0;
constexpr uint8_t  kXiGrabModeAsync = 1;
constexpr uint8_t  kXiReplayDevice = 2;

} // namespace

void WindowManager::setup_xinput2() {
    xinput2_available_ = false;
    xi_opcode_ = 0;
    const auto& xi = XcbXiApi::get();
    if (!conn_ || !xi.ready()) return;

    auto ext_cookie = xcb_query_extension(conn_, 15, "XInputExtension");
    UniqueMalloc<xcb_query_extension_reply_t> ext_rep(
        xcb_query_extension_reply(conn_, ext_cookie, nullptr));
    if (!ext_rep || !ext_rep->present) return;

    const uint32_t ver_cookie = xi.query_version(conn_, 2, 2);
    void* ver_rep = xi.query_version_reply(conn_, ver_cookie, nullptr);
    if (!ver_rep) return;
    std::free(ver_rep);

    xi_opcode_ = ext_rep->major_opcode;
    xinput2_available_ = true;
}

void WindowManager::xi_set_client_pointer(xcb_window_t win, uint16_t deviceid) {
    if (!conn_ || !xinput2_available_ || win == XCB_WINDOW_NONE) return;
    const auto& xi = XcbXiApi::get();
    if (xi.set_client_pointer) {
        xi.set_client_pointer(conn_, win, deviceid);
    }
}

void WindowManager::xi_set_focus(xcb_window_t win, uint16_t deviceid) {
    if (!conn_ || !xinput2_available_ || deviceid == 0) return;
    const auto& xi = XcbXiApi::get();
    if (xi.set_focus) {
        xi.set_focus(conn_, win, XCB_CURRENT_TIME, deviceid);
    }
}

void WindowManager::xi_change_cursor(xcb_window_t win, xcb_cursor_t cursor, uint16_t deviceid) {
    if (!conn_ || !xinput2_available_ || win == XCB_WINDOW_NONE || cursor == XCB_NONE ||
        deviceid <= kCorePointerDeviceId) {
        return;
    }
    const auto& xi = XcbXiApi::get();
    if (xi.change_cursor) {
        xi.change_cursor(conn_, win, cursor, deviceid);
    }
}

void WindowManager::hide_mpx_cursors_on_window(xcb_window_t win) {
    if (mpx_invis_cursors_.empty() || win == XCB_WINDOW_NONE) return;
    for (const auto& [ptr_dev, cur] : mpx_invis_cursors_) {
        xi_change_cursor(win, cur, ptr_dev);
    }
}

void WindowManager::hide_mpx_cursors_all() {
    if (mpx_invis_cursors_.empty() || !conn_ || !screen_) return;
    hide_mpx_cursors_on_window(screen_->root);
    for (const auto& [win, cw] : clients_) {
        hide_mpx_cursors_on_window(cw.frame);
        hide_mpx_cursors_on_window(win);
    }
    for (const auto& [dock_win, _st] : docks_) {
        hide_mpx_cursors_on_window(dock_win);
    }
    for (const auto desk_win : desktop_windows_) {
        hide_mpx_cursors_on_window(desk_win);
    }
    xcb_flush(conn_);
}

void WindowManager::set_user_input_focus(xcb_window_t win) {
    if (!conn_) return;
    xcb_set_input_focus(conn_, XCB_INPUT_FOCUS_POINTER_ROOT, win, current_server_time());
    if (user_kbd_device_id_ > 3) {
        xi_set_focus(win, user_kbd_device_id_);
    }
}

xcb_timestamp_t WindowManager::current_server_time() noexcept {
    return (last_event_time_ != XCB_CURRENT_TIME) ? last_event_time_ : 1u;
}

void WindowManager::send_wm_take_focus(xcb_window_t win, xcb_timestamp_t ts) {
    if (!conn_ || win == XCB_WINDOW_NONE || wm_protocols_atom_ == XCB_ATOM_NONE ||
        wm_take_focus_atom_ == XCB_ATOM_NONE) {
        return;
    }
    xcb_client_message_event_t msg{};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = win;
    msg.type = wm_protocols_atom_;
    msg.data.data32[0] = wm_take_focus_atom_;
    msg.data.data32[1] = (ts != XCB_CURRENT_TIME) ? ts : current_server_time();
    xcb_send_event(conn_, 0, win, XCB_EVENT_MASK_NO_EVENT,
                   reinterpret_cast<const char*>(&msg));
}

void WindowManager::refresh_client_hints(xcb_window_t win, ClientWindow& cw) {
    if (!conn_ || win == XCB_WINDOW_NONE) return;

    cw.transient_for = XCB_WINDOW_NONE;
    bool root_transient = false;
    {
        xcb_window_t trans = XCB_WINDOW_NONE;
        auto ck = xcb_icccm_get_wm_transient_for(conn_, win);
        if (xcb_icccm_get_wm_transient_for_reply(conn_, ck, &trans, nullptr) &&
            trans != XCB_WINDOW_NONE && trans != win) {
            if (screen_ && trans == screen_->root) {
                root_transient = true;
            } else {
                cw.transient_for = trans;
            }
        }
    }

    cw.is_splash = false;
    cw.is_dialog = false;
    cw.is_utility = false;
    cw.is_popup = false;
    if (ewmh_initialized_) {
        xcb_ewmh_get_atoms_reply_t types{};
        auto cookie = xcb_ewmh_get_wm_window_type(&ewmh_, win);
        if (xcb_ewmh_get_wm_window_type_reply(&ewmh_, cookie, &types, nullptr)) {
            for (uint32_t i = 0; i < types.atoms_len; ++i) {
                const xcb_atom_t t = types.atoms[i];
                if (t == ewmh_._NET_WM_WINDOW_TYPE_SPLASH) {
                    cw.is_splash = true;
                } else if (t == ewmh_._NET_WM_WINDOW_TYPE_DIALOG) {
                    cw.is_dialog = true;
                } else if (t == ewmh_._NET_WM_WINDOW_TYPE_UTILITY) {
                    cw.is_utility = true;
                } else if (t == ewmh_._NET_WM_WINDOW_TYPE_POPUP_MENU ||
                           t == ewmh_._NET_WM_WINDOW_TYPE_DROPDOWN_MENU ||
                           t == ewmh_._NET_WM_WINDOW_TYPE_MENU ||
                           t == ewmh_._NET_WM_WINDOW_TYPE_TOOLBAR ||
                           t == ewmh_._NET_WM_WINDOW_TYPE_TOOLTIP ||
                           t == ewmh_._NET_WM_WINDOW_TYPE_NOTIFICATION ||
                           t == ewmh_._NET_WM_WINDOW_TYPE_COMBO ||
                           t == ewmh_._NET_WM_WINDOW_TYPE_DND) {
                    cw.is_popup = true;
                }
            }
            xcb_ewmh_get_atoms_reply_wipe(&types);
        }
    }

    cw.accepts_input = true;
    {
        xcb_icccm_wm_hints_t hints{};
        auto ck = xcb_icccm_get_wm_hints(conn_, win);
        if (xcb_icccm_get_wm_hints_reply(conn_, ck, &hints, nullptr)) {
            if (hints.flags & XCB_ICCCM_WM_HINT_INPUT) {
                cw.accepts_input = (hints.input != 0);
            }
            if ((hints.flags & XCB_ICCCM_WM_HINT_X_URGENCY) && win != focused_window_) {
                cw.demands_attention = true;
            }
        }
    }

    cw.supports_take_focus =
        client_supports_protocol(conn_, win, wm_protocols_atom_, wm_take_focus_atom_);

    if (!cw.is_floating) {
        cw.is_floating = (cw.transient_for != XCB_WINDOW_NONE) || root_transient ||
                         cw.is_splash || cw.is_dialog || cw.is_utility || cw.is_popup || cw.modal;
    } else if (cw.transient_for != XCB_WINDOW_NONE || root_transient || cw.is_splash ||
               cw.is_dialog || cw.is_utility || cw.is_popup || cw.modal) {
        cw.is_floating = true;
    }
}

void WindowManager::update_frame_extents(xcb_window_t win, const ClientWindow& cw, uint16_t border_w) {
    if (!ewmh_initialized_ || win == XCB_WINDOW_NONE) return;
    const uint32_t b = static_cast<uint32_t>(border_w);
    const uint32_t top = static_cast<uint32_t>(titlebar_height_for(cw)) + b;
    xcb_ewmh_set_frame_extents(&ewmh_, win, b, b, top, b);
}

bool WindowManager::client_can_focus(const ClientWindow& cw) const noexcept {
    return cw.accepts_input || cw.supports_take_focus;
}

xcb_window_t WindowManager::select_fallback_focus(xcb_window_t closing_win,
                                                  xcb_window_t preferred_parent) const {
    auto valid_target = [&](xcb_window_t w) -> bool {
        if (w == XCB_WINDOW_NONE || w == closing_win) return false;
        auto it = clients_.find(w);
        if (it == clients_.end()) return false;
        const ClientWindow& cw = it->second;
        return client_on_desktop(cw, current_desktop_) && !cw.minimized &&
               (cw.mapped || !cw.parked_offscreen) && client_can_focus(cw);
    };

    xcb_window_t cur_parent = preferred_parent;
    for (int hop = 0; hop < 4 && cur_parent != XCB_WINDOW_NONE; ++hop) {
        if (valid_target(cur_parent)) {
            return cur_parent;
        }
        auto pit = clients_.find(cur_parent);
        if (pit == clients_.end()) break;
        cur_parent = pit->second.transient_for;
    }

    for (xcb_window_t w : focus_mru_) {
        if (valid_target(w)) return w;
    }
    for (auto rit = stacking_order_.rbegin(); rit != stacking_order_.rend(); ++rit) {
        if (valid_target(*rit)) return *rit;
    }
    for (auto rit = client_order_.rbegin(); rit != client_order_.rend(); ++rit) {
        if (valid_target(*rit)) return *rit;
    }
    return XCB_WINDOW_NONE;
}

void WindowManager::reassert_bg_input_focus(xcb_window_t win, ClientWindow& cw) {
    if (!conn_ || !cw.bg_input_active || win == focused_window_) return;
    const xcb_window_t key_target =
        (cw.bg_key_wid != XCB_WINDOW_NONE) ? cw.bg_key_wid : win;
    if (cw.bg_seat_ptr > kCorePointerDeviceId) {
        xi_set_client_pointer(win, cw.bg_seat_ptr);
        if (key_target != win) {
            xi_set_client_pointer(key_target, cw.bg_seat_ptr);
        }
    }
    if (cw.bg_seat_kbd > 3 && (cw.mapped || cw.parked_offscreen)) {
        // Bounce the virtual master keyboard focus (None -> target) strictly AFTER core
        // keyboard FocusOut so Xorg emits genuine server FocusIn + XI_FocusIn (send_event=0)
        // to the background window without affecting the user's active window.
        xi_set_focus(XCB_WINDOW_NONE, cw.bg_seat_kbd);
        xi_set_focus(key_target, cw.bg_seat_kbd);
    }
    ++cw.bg_focus_gen;
    if (lunar_bg_focus_gen_atom_ != XCB_ATOM_NONE) {
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, win,
                            lunar_bg_focus_gen_atom_, XCB_ATOM_CARDINAL,
                            32, 1, &cw.bg_focus_gen);
    }
}

void WindowManager::xi_allow_events(xcb_timestamp_t time, uint16_t deviceid,
                                    uint8_t mode, xcb_window_t grab_win) {
    if (!conn_ || !xinput2_available_) return;
    const auto& xi = XcbXiApi::get();
    if (xi.allow_events) {
        xi.allow_events(conn_, time, deviceid, mode, 0, grab_win);
    }
}

void WindowManager::update_client_click_grab(xcb_window_t win) {
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;

    const bool want_grab = !(win == focused_window_ && win == raised_window_);
    if (cw.click_grabbed == want_grab) return;

    if (xinput2_available_) {
        // Grab ONLY Virtual core pointer (deviceid=2) so lunar-win's secondary MPX
        // virtual master pointer is NEVER intercepted, frozen, or focus-stolen!
        const auto& xi = XcbXiApi::get();
        const std::array<uint32_t, 4> mods = {
            0u,
            static_cast<uint32_t>(XCB_MOD_MASK_LOCK),
            static_cast<uint32_t>(numlock_mask_),
            static_cast<uint32_t>(XCB_MOD_MASK_LOCK | numlock_mask_),
        };
        const uint32_t xi_mask = (1u << kXiEvButtonPress);
        for (uint32_t btn : {1u, 3u}) {
            if (want_grab) {
                const uint32_t grab_seq = xi.passive_grab(
                    conn_, XCB_CURRENT_TIME, win, XCB_CURSOR_NONE,
                    btn, kCorePointerDeviceId,
                    static_cast<uint16_t>(mods.size()), 1,
                    kXiGrabTypeButton, kXiGrabModeSync,
                    kXiGrabModeAsync, 0, &xi_mask, mods.data());
                xcb_discard_reply(conn_, grab_seq);
            } else {
                xi.passive_ungrab(conn_, win, btn, kCorePointerDeviceId,
                                  static_cast<uint16_t>(mods.size()),
                                  kXiGrabTypeButton, mods.data());
            }
        }
        cw.click_grabbed = want_grab;
        return;
    }

    const std::array<uint16_t, 4> extra_masks = {
        0,
        XCB_MOD_MASK_LOCK,
        numlock_mask_,
        static_cast<uint16_t>(XCB_MOD_MASK_LOCK | numlock_mask_),
    };
    for (uint16_t extra : extra_masks) {
        for (uint8_t btn : {static_cast<uint8_t>(XCB_BUTTON_INDEX_1),
                            static_cast<uint8_t>(XCB_BUTTON_INDEX_3)}) {
            if (want_grab) {
                xcb_grab_button(conn_, 0, win,
                                XCB_EVENT_MASK_BUTTON_PRESS,
                                XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC,
                                XCB_WINDOW_NONE, XCB_CURSOR_NONE,
                                btn, extra);
            } else {
                xcb_ungrab_button(conn_, btn, win, extra);
            }
        }
    }
    cw.click_grabbed = want_grab;
}

void WindowManager::raise_client(xcb_window_t win) {
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    const xcb_window_t raise_win =
        (it->second.frame != XCB_WINDOW_NONE) ? it->second.frame : win;

    if (win == raised_window_ && it->second.fullscreen && !stacking_dirty_) {
        update_client_click_grab(win);
        return;
    }

    const auto fs_frames = collect_tier3_fullscreen_frames();
    if (!it->second.fullscreen && !fs_frames.empty()) {
        const xcb_window_t ceiling =
            !docks_.empty() ? docks_.begin()->first : fs_frames.front();
        const uint32_t below_vals[] = {ceiling, XCB_STACK_MODE_BELOW};
        xcb_configure_window(conn_, raise_win,
                             XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE,
                             below_vals);
    } else {
        const uint32_t stack_above = XCB_STACK_MODE_ABOVE;
        xcb_configure_window(conn_, raise_win, XCB_CONFIG_WINDOW_STACK_MODE, &stack_above);
        stacking_dirty_ = true;
    }

    const xcb_window_t prev = raised_window_;
    raised_window_ = win;
    auto sit = std::find(stacking_order_.begin(), stacking_order_.end(), win);
    if (sit != stacking_order_.end()) {
        stacking_order_.erase(sit);
    }
    stacking_order_.push_back(win);

    // Keep mapped transient children and EWMH _NET_WM_STATE_ABOVE windows stacked cleanly on top
    if (!it->second.fullscreen) {
        xcb_window_t top_sibling = raise_win;
        for (xcb_window_t cw_id : client_order_) {
            if (cw_id == win) continue;
            auto cit = clients_.find(cw_id);
            if (cit == clients_.end()) continue;
            const ClientWindow& child = cit->second;
            if (!child.mapped || child.minimized || !client_on_desktop(child, current_desktop_)) {
                continue;
            }
            if (child.transient_for == win || child.above) {
                const xcb_window_t cframe = (child.frame != XCB_WINDOW_NONE) ? child.frame : cw_id;
                const uint32_t above_vals[] = {top_sibling, XCB_STACK_MODE_ABOVE};
                xcb_configure_window(conn_, cframe,
                                     XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE,
                                     above_vals);
                top_sibling = cframe;
                auto csit = std::find(stacking_order_.begin(), stacking_order_.end(), cw_id);
                if (csit != stacking_order_.end()) {
                    stacking_order_.erase(csit);
                }
                stacking_order_.push_back(cw_id);
                stacking_dirty_ = true;
            }
        }
    }

    update_client_list();
    if (prev != XCB_WINDOW_NONE && prev != win) {
        update_client_click_grab(prev);
    }
    update_client_click_grab(win);
}

void WindowManager::scan_existing_windows() {
    auto tree_cookie = xcb_query_tree(conn_, screen_->root);
    UniqueMalloc<xcb_query_tree_reply_t> tree(
        xcb_query_tree_reply(conn_, tree_cookie, nullptr));
    if (!tree) return;

    xcb_window_t* children = xcb_query_tree_children(tree.get());
    const int len = xcb_query_tree_children_length(tree.get());

    std::vector<std::pair<xcb_window_t, bool>> normal_candidates;
    for (int i = 0; i < len; ++i) {
        xcb_window_t w = children[i];
        if (w == wm_check_win_ || w == desktop_overlay_win_) continue;

        auto attr_cookie = xcb_get_window_attributes(conn_, w);
        UniqueMalloc<xcb_get_window_attributes_reply_t> attr(
            xcb_get_window_attributes_reply(conn_, attr_cookie, nullptr));
        if (!attr || attr->override_redirect) {
            continue;
        }
        bool start_minimized = false;
        if (attr->map_state != XCB_MAP_STATE_VIEWABLE) {
            if (attr->map_state != XCB_MAP_STATE_UNMAPPED || wm_state_atom_ == XCB_ATOM_NONE) {
                continue;
            }
            auto st_cookie = xcb_get_property(conn_, 0, w, wm_state_atom_, XCB_GET_PROPERTY_TYPE_ANY, 0, 2);
            UniqueMalloc<xcb_get_property_reply_t> st_rep(
                xcb_get_property_reply(conn_, st_cookie, nullptr));
            if (!st_rep || st_rep->format != 32 || xcb_get_property_value_length(st_rep.get()) < 4) {
                continue;
            }
            const uint32_t wm_st = *static_cast<const uint32_t*>(xcb_get_property_value(st_rep.get()));
            if (wm_st != 3u /*IconicState*/) {
                continue;
            }
            start_minimized = true;
        }
        if (is_desktop_window(w)) {
            if (!start_minimized) manage_desktop(w);
        } else if (is_widget_window(w)) {
            if (!start_minimized) manage_widget(w);
        } else if (is_dock_window(w)) {
            if (!start_minimized) manage_dock(w);
        } else {
            normal_candidates.emplace_back(w, start_minimized);
        }
    }

    for (const auto& [w, start_min] : normal_candidates) {
        manage_client(w, start_min);
    }
}

int WindowManager::run() {
    running_ = 1;
    restart_requested_ = 0;
    const int xfd = xcb_get_file_descriptor(conn_);
    std::time_t last_panel_check = std::time(nullptr);
    auto prev_tick = std::chrono::steady_clock::now();
    bool drag_watchdog_active = false;
    auto drag_watchdog_since = prev_tick;
    auto last_drag_watchdog_poll = prev_tick;
    UniqueMalloc<xcb_generic_event_t> next_ev;

    while (running_) {
        UniqueMalloc<xcb_generic_event_t> pending_motion;
        while (xcb_generic_event_t* raw_ev =
                   next_ev ? next_ev.release() : xcb_poll_for_event(conn_)) {
            if ((raw_ev->response_type & ~0x80) == XCB_MOTION_NOTIFY) {
                pending_motion.reset(raw_ev);
                continue;
            }
            if (pending_motion) {
                handle_event(pending_motion.get());
                pending_motion.reset();
            }
            UniqueMalloc<xcb_generic_event_t> ev(raw_ev);
            handle_event(ev.get());
        }
        if (pending_motion) {
            handle_event(pending_motion.get());
        }

        const auto tick_now = std::chrono::steady_clock::now();
        const float dt = std::clamp(
            std::chrono::duration<float>(tick_now - prev_tick).count(),
            0.001f, 0.05f);
        prev_tick = tick_now;
        step_animations(dt);
        xcb_flush(conn_);

        if (xcb_connection_has_error(conn_)) {
            std::cerr << "lunar-wm: X connection lost\n";
            return 1;
        }
        if (!running_) break;

        if (std::chrono::duration_cast<std::chrono::milliseconds>(tick_now - last_cm_check_).count() >= 1500) {
            last_cm_check_ = tick_now;
            const bool next_cm = is_compositor_active(conn_, screen_idx_);
            if (next_cm) {
                picom_spawn_attempts_ = 0;
            }
            if (next_cm != compositor_active_) {
                compositor_active_ = next_cm;
                if (!desktop_windows_.empty()) {
                    sync_desktop_overlay();
                    xcb_flush(conn_);
                }
            }
            if (!compositor_active_ && running_ && !restart_requested_) {
                ensure_compositor_alive();
            }
        }

        if (docks_.empty() && running_ && !restart_requested_) {
            const std::time_t now = std::time(nullptr);
            if (now - last_panel_check >= 2) {
                last_panel_check = now;
                if (!is_panel_alive()) {
                    ensure_panel_alive();
                }
            }
        }
        {
            const std::time_t now_s = std::time(nullptr);
            if (now_s != last_desktop_dir_check_sec_) {
                last_desktop_dir_check_sec_ = now_s;
                const std::string ddir = resolve_desktop_dir();
                if (!ddir.empty()) {
                    struct stat dst{};
                    const std::time_t cur_mt = (stat(ddir.c_str(), &dst) == 0) ? dst.st_mtime : 0;
                    if (cur_mt != last_desktop_dir_mtime_ &&
                        !desktop_drag_active_ && !desktop_drag_pending_) {
                        reload_desktop_icons();
                    }
                }
            }
            if (settings_.show_desktop_clock && !wp_fade_.active &&
                now_s != last_desktop_clock_sec_) {
                last_desktop_clock_sec_ = now_s;
                std::tm tm_now{};
                localtime_r(&now_s, &tm_now);
                char mbuf[16]{};
                std::strftime(mbuf, sizeof(mbuf), "%Y%m%d%H%M", &tm_now);
                if (last_desktop_clock_min_ != mbuf) {
                    const Rect pmon = primary_monitor(monitors_).rect;
                    const Rect wa = strut_workarea_for_monitor(pmon);
                    const int right_edge = std::min<int>(pmon.x + pmon.width, wa.x + wa.width);
                    const int top_edge = std::max<int>(pmon.y, wa.y);
                    const int clk_x = right_edge - 236 - 22;
                    const int clk_y = top_edge + 20;
                    refresh_desktop_region(clk_x - 2, clk_y - 2, 240, 92);
                }
            }
        }
        poll_dock_edge_reveal();
        tick_snap_picker();

        const bool any_drag_state =
            (drag_mode_ != DragMode::None || desktop_drag_pending_ || desktop_drag_active_ ||
             desktop_rubberband_pending_ || desktop_rubberband_active_);
        if (!any_drag_state) {
            drag_watchdog_active = false;
        } else if (!drag_watchdog_active) {
            drag_watchdog_active = true;
            drag_watchdog_since = tick_now;
            last_drag_watchdog_poll = tick_now;
        } else if (tick_now - drag_watchdog_since > std::chrono::milliseconds(800) &&
                   tick_now - last_drag_watchdog_poll >= std::chrono::milliseconds(400)) {
            last_drag_watchdog_poll = tick_now;
            xcb_query_pointer_reply_t* qp = xcb_query_pointer_reply(
                conn_, xcb_query_pointer(conn_, screen_->root), nullptr);
            if (qp) {
                const uint16_t btns =
                    XCB_BUTTON_MASK_1 | XCB_BUTTON_MASK_2 | XCB_BUTTON_MASK_3;
                if ((qp->mask & btns) == 0) {
                    const bool had_desktop_overlay = desktop_drag_active_ || desktop_rubberband_active_;
                    if (drag_window_ != XCB_WINDOW_NONE) {
                        auto dit = clients_.find(drag_window_);
                        if (dit != clients_.end() && dit->second.frame != XCB_WINDOW_NONE) {
                            set_window_opacity(conn_, net_wm_opacity_atom_, dit->second.frame,
                                               dit->second.rule_opacity);
                        }
                    }
                    hide_snap_preview();
                    xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
                    drag_mode_ = DragMode::None;
                    drag_window_ = XCB_WINDOW_NONE;
                    desktop_drag_pending_ = false;
                    desktop_drag_active_ = false;
                    desktop_rubberband_pending_ = false;
                    desktop_rubberband_active_ = false;
                    drag_watchdog_active = false;
                    if (had_desktop_overlay) {
                        refresh_desktop_surface();
                    }
                    xcb_flush(conn_);
                }
                free(qp);
            }
        }

        next_ev.reset(xcb_poll_for_queued_event(conn_));
        if (next_ev) {
            continue;
        }

        struct pollfd fds[2]{};
        fds[0].fd = xfd;
        fds[0].events = POLLIN;
        nfds_t nfds = 1;
        if (wp_wake_pipe_[0] >= 0) {
            fds[1].fd = wp_wake_pipe_[0];
            fds[1].events = POLLIN;
            nfds = 2;
        }
        int poll_ms = has_active_animations()
                          ? 14
                          : ((settings_.windows_cover_taskbar && !docks_.empty()) ? 120 : 1000);
        if (max_hover_win_ != XCB_WINDOW_NONE || snap_picker_visible_) {
            poll_ms = std::min(poll_ms, 40);
        }
        int ret = poll(fds, nfds, poll_ms);
        if (ret < 0 && errno != EINTR) {
            break;
        }
        if (nfds == 2 && (fds[1].revents & POLLIN)) {
            drain_wp_worker_results();
        }
    }
    if (!restart_requested_) {
        terminate_session();
    }
    return 0;
}

void WindowManager::handle_event(xcb_generic_event_t* event) {
    const uint8_t type = event->response_type & ~0x80;

    switch (type) {
    case XCB_KEY_PRESS:
        if (const auto ts = reinterpret_cast<const xcb_key_press_event_t*>(event)->time;
            ts != XCB_CURRENT_TIME) {
            last_event_time_ = ts;
        }
        break;
    case XCB_KEY_RELEASE:
        if (const auto ts = reinterpret_cast<const xcb_key_release_event_t*>(event)->time;
            ts != XCB_CURRENT_TIME) {
            last_event_time_ = ts;
        }
        break;
    case XCB_BUTTON_PRESS:
        if (const auto ts = reinterpret_cast<const xcb_button_press_event_t*>(event)->time;
            ts != XCB_CURRENT_TIME) {
            last_event_time_ = ts;
        }
        break;
    case XCB_BUTTON_RELEASE:
        if (const auto ts = reinterpret_cast<const xcb_button_release_event_t*>(event)->time;
            ts != XCB_CURRENT_TIME) {
            last_event_time_ = ts;
        }
        break;
    case XCB_MOTION_NOTIFY:
        if (const auto ts = reinterpret_cast<const xcb_motion_notify_event_t*>(event)->time;
            ts != XCB_CURRENT_TIME) {
            last_event_time_ = ts;
        }
        break;
    case XCB_ENTER_NOTIFY:
        if (const auto ts = reinterpret_cast<const xcb_enter_notify_event_t*>(event)->time;
            ts != XCB_CURRENT_TIME) {
            last_event_time_ = ts;
        }
        break;
    case XCB_LEAVE_NOTIFY:
        if (const auto ts = reinterpret_cast<const xcb_leave_notify_event_t*>(event)->time;
            ts != XCB_CURRENT_TIME) {
            last_event_time_ = ts;
        }
        break;
    case XCB_PROPERTY_NOTIFY:
        if (const auto ts = reinterpret_cast<const xcb_property_notify_event_t*>(event)->time;
            ts != XCB_CURRENT_TIME) {
            last_event_time_ = ts;
        }
        break;
    case XCB_GE_GENERIC: {
        const auto* ge = reinterpret_cast<const xcb_ge_generic_event_t*>(event);
        if (xinput2_available_ && ge->extension == xi_opcode_ &&
            ge->event_type == kXiEvButtonPress) {
            const auto ts = reinterpret_cast<const XiDeviceEventXcb*>(ge)->time;
            if (ts != XCB_CURRENT_TIME) {
                last_event_time_ = ts;
            }
        }
        break;
    }
    default:
        break;
    }

    if (randr_available_ && type == randr_first_event_ + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
        on_randr_screen_change();
        return;
    }

    switch (type) {
    case 0: {
        const auto* err = reinterpret_cast<const xcb_generic_error_t*>(event);
        if (err->error_code != XCB_WINDOW && err->error_code != XCB_DRAWABLE &&
            err->error_code != XCB_MATCH) {
            std::cerr << "lunar-wm: X11 error code=" << static_cast<int>(err->error_code)
                      << " major=" << static_cast<int>(err->major_code)
                      << " minor=" << static_cast<int>(err->minor_code) << '\n';
        }
        break;
    }
    case XCB_MAP_REQUEST:
        on_map_request(reinterpret_cast<const xcb_map_request_event_t*>(event));
        break;
    case XCB_CONFIGURE_REQUEST:
        on_configure_request(reinterpret_cast<const xcb_configure_request_event_t*>(event));
        break;
    case XCB_DESTROY_NOTIFY:
        on_destroy_notify(reinterpret_cast<const xcb_destroy_notify_event_t*>(event));
        break;
    case XCB_UNMAP_NOTIFY:
        on_unmap_notify(reinterpret_cast<const xcb_unmap_notify_event_t*>(event));
        break;
    case XCB_ENTER_NOTIFY:
        on_enter_notify(reinterpret_cast<const xcb_enter_notify_event_t*>(event));
        break;
    case XCB_LEAVE_NOTIFY:
        on_leave_notify(reinterpret_cast<const xcb_leave_notify_event_t*>(event));
        break;
    case XCB_EXPOSE:
        on_expose(reinterpret_cast<const xcb_expose_event_t*>(event));
        break;
    case XCB_BUTTON_PRESS:
        on_button_press(reinterpret_cast<const xcb_button_press_event_t*>(event));
        break;
    case XCB_MOTION_NOTIFY:
        on_motion_notify(reinterpret_cast<const xcb_motion_notify_event_t*>(event));
        break;
    case XCB_BUTTON_RELEASE:
        on_button_release(reinterpret_cast<const xcb_button_release_event_t*>(event));
        break;
    case XCB_KEY_PRESS:
        on_key_press(reinterpret_cast<const xcb_key_press_event_t*>(event));
        break;
    case XCB_KEY_RELEASE:
        on_key_release(reinterpret_cast<const xcb_key_release_event_t*>(event));
        break;
    case XCB_PROPERTY_NOTIFY:
        on_property_notify(reinterpret_cast<const xcb_property_notify_event_t*>(event));
        break;
    case XCB_CLIENT_MESSAGE:
        on_client_message(reinterpret_cast<const xcb_client_message_event_t*>(event));
        break;
    case XCB_CONFIGURE_NOTIFY:
        on_configure_notify(reinterpret_cast<const xcb_configure_notify_event_t*>(event));
        break;
    case XCB_MAPPING_NOTIFY: {
        auto* map_ev = reinterpret_cast<xcb_mapping_notify_event_t*>(event);
        if (keysyms_) {
            xcb_refresh_keyboard_mapping(keysyms_, map_ev);
            grab_keys();
        }
        break;
    }
    case XCB_GE_GENERIC: {
        const auto* ge = reinterpret_cast<const xcb_ge_generic_event_t*>(event);
        if (xinput2_available_ && ge->extension == xi_opcode_ &&
            ge->event_type == kXiEvButtonPress) {
            on_xi_button_press(ge);
        }
        break;
    }
    default:
        break;
    }
}

bool WindowManager::is_desktop_window(xcb_window_t win) const {
    if (!ewmh_initialized_) return false;
    xcb_ewmh_get_atoms_reply_t types{};
    auto cookie = xcb_ewmh_get_wm_window_type(&ewmh_, win);
    if (xcb_ewmh_get_wm_window_type_reply(&ewmh_, cookie, &types, nullptr)) {
        bool desktop = false;
        for (uint32_t i = 0; i < types.atoms_len; ++i) {
            if (types.atoms[i] == ewmh_._NET_WM_WINDOW_TYPE_DESKTOP) {
                desktop = true;
                break;
            }
        }
        xcb_ewmh_get_atoms_reply_wipe(&types);
        if (desktop) return true;
    }
    return false;
}

bool WindowManager::is_widget_window(xcb_window_t win) const {
    if (!conn_ || lunar_widget_win_atom_ == XCB_ATOM_NONE) return false;
    auto ck = xcb_get_property(conn_, 0, win, lunar_widget_win_atom_, XCB_ATOM_CARDINAL, 0, 1);
    UniqueMalloc<xcb_get_property_reply_t> rep(xcb_get_property_reply(conn_, ck, nullptr));
    if (!rep || xcb_get_property_value_length(rep.get()) < 4) return false;
    return *static_cast<const uint32_t*>(xcb_get_property_value(rep.get())) != 0;
}

bool WindowManager::is_dock_window(xcb_window_t win) const {
    if (!ewmh_initialized_) return false;
    xcb_ewmh_get_atoms_reply_t types{};
    auto cookie = xcb_ewmh_get_wm_window_type(&ewmh_, win);
    if (xcb_ewmh_get_wm_window_type_reply(&ewmh_, cookie, &types, nullptr)) {
        bool dock = false;
        for (uint32_t i = 0; i < types.atoms_len; ++i) {
            if (types.atoms[i] == ewmh_._NET_WM_WINDOW_TYPE_DOCK) {
                dock = true;
                break;
            }
        }
        xcb_ewmh_get_atoms_reply_wipe(&types);
        if (dock) return true;
    }
    Strut s{};
    return read_window_strut(win, s);
}

bool WindowManager::should_decorate(xcb_window_t win) const {
    if (!settings_.show_window_titlebars) return false;
    if (ewmh_initialized_) {
        xcb_ewmh_get_atoms_reply_t types{};
        auto cookie = xcb_ewmh_get_wm_window_type(&ewmh_, win);
        if (xcb_ewmh_get_wm_window_type_reply(&ewmh_, cookie, &types, nullptr)) {
            bool suppress = false;
            for (uint32_t i = 0; i < types.atoms_len; ++i) {
                const xcb_atom_t t = types.atoms[i];
                if (t == ewmh_._NET_WM_WINDOW_TYPE_DESKTOP ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_SPLASH ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_UTILITY ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_TOOLBAR ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_MENU ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_NOTIFICATION ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_TOOLTIP ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_DROPDOWN_MENU ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_POPUP_MENU ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_COMBO ||
                    t == ewmh_._NET_WM_WINDOW_TYPE_DND) {
                    suppress = true;
                    break;
                }
            }
            xcb_ewmh_get_atoms_reply_wipe(&types);
            if (suppress) return false;
        }
    }

    if (gtk_frame_extents_atom_ != XCB_ATOM_NONE) {
        auto gc = xcb_get_property(conn_, 0, win, gtk_frame_extents_atom_, XCB_ATOM_CARDINAL, 0, 4);
        UniqueMalloc<xcb_get_property_reply_t> gr(xcb_get_property_reply(conn_, gc, nullptr));
        if (gr && xcb_get_property_value_length(gr.get()) >= 16) {
            const auto* vals = static_cast<const uint32_t*>(xcb_get_property_value(gr.get()));
            if (vals[0] > 0 || vals[1] > 0 || vals[2] > 0 || vals[3] > 0) {
                return false;
            }
        }
    }

    if (motif_wm_hints_atom_ != XCB_ATOM_NONE) {
        auto mc = xcb_get_property(conn_, 0, win, motif_wm_hints_atom_, XCB_GET_PROPERTY_TYPE_ANY, 0, 5);
        UniqueMalloc<xcb_get_property_reply_t> mr(xcb_get_property_reply(conn_, mc, nullptr));
        if (mr && xcb_get_property_value_length(mr.get()) >= 12) {
            const auto* hints = static_cast<const uint32_t*>(xcb_get_property_value(mr.get()));
            constexpr uint32_t kMwmHintsDecorations = 1u << 1;
            if ((hints[0] & kMwmHintsDecorations) && hints[2] == 0) {
                return false;
            }
        }
    }
    return true;
}

bool WindowManager::read_window_strut(xcb_window_t win, Strut& out) const {
    if (!ewmh_initialized_) return false;

    xcb_ewmh_wm_strut_partial_t sp{};
    auto partial_cookie = xcb_ewmh_get_wm_strut_partial(&ewmh_, win);
    if (xcb_ewmh_get_wm_strut_partial_reply(&ewmh_, partial_cookie, &sp, nullptr)) {
        out.left = sp.left;
        out.right = sp.right;
        out.top = sp.top;
        out.bottom = sp.bottom;
        out.left_start_y = sp.left_start_y;
        out.left_end_y = sp.left_end_y;
        out.right_start_y = sp.right_start_y;
        out.right_end_y = sp.right_end_y;
        out.top_start_x = sp.top_start_x;
        out.top_end_x = sp.top_end_x;
        out.bottom_start_x = sp.bottom_start_x;
        out.bottom_end_x = sp.bottom_end_x;
        return (out.left || out.right || out.top || out.bottom);
    }

    xcb_ewmh_get_extents_reply_t ext{};
    auto strut_cookie = xcb_ewmh_get_wm_strut(&ewmh_, win);
    if (xcb_ewmh_get_wm_strut_reply(&ewmh_, strut_cookie, &ext, nullptr)) {
        out.left = ext.left;
        out.right = ext.right;
        out.top = ext.top;
        out.bottom = ext.bottom;
        return (out.left || out.right || out.top || out.bottom);
    }
    return false;
}

std::string WindowManager::read_window_title(xcb_window_t win) const {
    if (ewmh_initialized_) {
        xcb_ewmh_get_utf8_strings_reply_t name_reply{};
        auto cookie = xcb_ewmh_get_wm_name(&ewmh_, win);
        if (xcb_ewmh_get_wm_name_reply(&ewmh_, cookie, &name_reply, nullptr)) {
            std::string t(name_reply.strings, name_reply.strings_len);
            xcb_ewmh_get_utf8_strings_reply_wipe(&name_reply);
            if (!t.empty()) return t;
        }
    }
    xcb_icccm_get_text_property_reply_t icccm_name{};
    auto icccm_cookie = xcb_icccm_get_wm_name(conn_, win);
    if (xcb_icccm_get_wm_name_reply(conn_, icccm_cookie, &icccm_name, nullptr)) {
        std::string t(icccm_name.name, icccm_name.name_len);
        xcb_icccm_get_text_property_reply_wipe(&icccm_name);
        if (!t.empty()) return t;
    }
    return "Window";
}

uint16_t WindowManager::titlebar_height_for(const ClientWindow& cw) const noexcept {
    return (cw.decorated && !cw.fullscreen) ? kTitlebarHeight : 0;
}

int WindowManager::hit_test_titlebar_button(const ClientWindow& cw, int16_t x, int16_t y) const {
    if (!cw.decorated || cw.fullscreen) return 0;
    if (y < 0 || y >= kTitlebarHeight) return 0;

    const int close_x = static_cast<int>(cw.rect.width) - kBtnRightPad - kBtnSize;
    const int max_x = close_x - kBtnGap - kBtnSize;
    const int min_x = max_x - kBtnGap - kBtnSize;

    if (x >= close_x - 3 && x <= close_x + kBtnSize + 3) return 3;
    if (x >= max_x - 3 && x <= max_x + kBtnSize + 3) return 2;
    if (x >= min_x - 3 && x <= min_x + kBtnSize + 3) return 1;
    return 0;
}

void WindowManager::draw_titlebar(ClientWindow& cw) {
    if (!cw.decorated || cw.fullscreen || cw.frame == XCB_WINDOW_NONE ||
        cw.title_gc == XCB_NONE || cw.rect.width == 0) {
        return;
    }

    const bool focused = (cw.window == focused_window_);
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);
    title_scratch_buf_.width = cw.rect.width;
    title_scratch_buf_.height = kTitlebarHeight;
    title_scratch_buf_.pixels.resize(static_cast<size_t>(cw.rect.width) * kTitlebarHeight);

    const uint32_t top_col = focused ? 0x202736u : 0x161b24u;
    const uint32_t bot_col = focused ? 0x181d28u : 0x13171fu;
    const uint32_t r0 = (top_col >> 16) & 0xFF, g0 = (top_col >> 8) & 0xFF, b0 = top_col & 0xFF;
    const uint32_t r1 = (bot_col >> 16) & 0xFF, g1 = (bot_col >> 8) & 0xFF, b1 = bot_col & 0xFF;
    for (int row = 0; row < kTitlebarHeight; ++row) {
        const uint32_t t = static_cast<uint32_t>(row);
        const uint32_t d = static_cast<uint32_t>(kTitlebarHeight - 1);
        const uint32_t rr = (r0 * (d - t) + r1 * t) / d;
        const uint32_t gg = (g0 * (d - t) + g1 * t) / d;
        const uint32_t bb = (b0 * (d - t) + b1 * t) / d;
        const uint32_t px = (rr << 16) | (gg << 8) | bb;
        uint32_t* dst = title_scratch_buf_.pixels.data() + static_cast<size_t>(row) * cw.rect.width;
        std::fill_n(dst, cw.rect.width, px);
    }

    if (focused && settings_.show_window_borders) {
        fill_rect_alpha(title_scratch_buf_, 0, 0, title_scratch_buf_.width, 2, acc, 0.72f);
    } else {
        fill_rect_alpha(title_scratch_buf_, 0, 0, title_scratch_buf_.width, 1, 0xffffff, 0.05f);
    }
    fill_rect_alpha(title_scratch_buf_, 0, kTitlebarHeight - 1, title_scratch_buf_.width, 1, 0xffffff, 0.08f);

    // Title text
    const int close_x = static_cast<int>(cw.rect.width) - kBtnRightPad - kBtnSize;
    const int max_x = close_x - kBtnGap - kBtnSize;
    const int min_x = max_x - kBtnGap - kBtnSize;

    if (has_title_font_ && min_x > 36) {
        const std::string raw_t = cw.title.empty() ? "Window" : cw.title;
        const std::string t = title_font_.ellipsize_text(raw_t, 12, min_x - 24);
        title_font_.draw_text(title_scratch_buf_, 14, kTitlebarHeight / 2 + 4, t, 12,
                              focused ? 0xf8fafc : 0x94a3b8);
    }

    const float cy = static_cast<float>(kTitlebarHeight) * 0.5f;
    const float r = static_cast<float>(kBtnSize) * 0.5f;

    // Minimize button (-)
    {
        const float cx = static_cast<float>(min_x) + r;
        const uint32_t bg = (cw.hover_btn == 1) ? 0x334155 : 0x252c3a;
        fill_circle_aa(title_scratch_buf_, cx, cy, r, bg, 1.0f);
        draw_line_aa(title_scratch_buf_, cx - 4.0f, cy, cx + 4.0f, cy, 1.5f, 0xe2e8f0, 0.92f);
    }

    // Maximize button ([])
    {
        const float cx = static_cast<float>(max_x) + r;
        const uint32_t bg = (cw.hover_btn == 2) ? acc_fill : 0x252c3a;
        fill_circle_aa(title_scratch_buf_, cx, cy, r, bg, 1.0f);
        stroke_rounded_rect_aa(title_scratch_buf_, cx - 4.0f, cy - 4.0f, 8.0f, 8.0f, 1.5f, 1.4f, 0xe2e8f0, 0.92f);
    }

    // Close button (X)
    {
        const float cx = static_cast<float>(close_x) + r;
        const uint32_t bg = (cw.hover_btn == 3) ? 0xef4444 : 0x3b232a;
        fill_circle_aa(title_scratch_buf_, cx, cy, r, bg, 1.0f);
        const uint32_t fg = (cw.hover_btn == 3) ? 0xffffff : 0xfca5a5;
        draw_line_aa(title_scratch_buf_, cx - 3.6f, cy - 3.6f, cx + 3.6f, cy + 3.6f, 1.6f, fg, 0.95f);
        draw_line_aa(title_scratch_buf_, cx + 3.6f, cy - 3.6f, cx - 3.6f, cy + 3.6f, 1.6f, fg, 0.95f);
    }

    shm_blitter_.upload(conn_, screen_, cw.frame, cw.title_gc,
                        title_scratch_buf_.width, title_scratch_buf_.height,
                        title_scratch_buf_.pixels);
}

void WindowManager::redraw_all_titlebars() {
    for (auto& [win, cw] : clients_) {
        (void)win;
        if (cw.decorated && !cw.fullscreen && cw.mapped) {
            draw_titlebar(cw);
        }
    }
}

Rect WindowManager::strut_workarea_for_monitor(const Rect& mon) const noexcept {
    const int mon_x0 = mon.x;
    const int mon_y0 = mon.y;
    const int mon_x1 = mon.x + mon.width;
    const int mon_y1 = mon.y + mon.height;
    int x0 = mon_x0;
    int y0 = mon_y0;
    int x1 = mon_x1;
    int y1 = mon_y1;
    constexpr int kMinWorkareaPx = 64;

    for (const auto& [win, strut] : docks_) {
        (void)win;
        if (strut.top > 0) {
            const int edge_y = static_cast<int>(strut.top);
            const bool overlaps_x = (strut.top_end_x == 0) ||
                (static_cast<int>(strut.top_start_x) < mon_x1 &&
                 static_cast<int>(strut.top_end_x) >= mon_x0);
            if (overlaps_x && edge_y > mon_y0 && edge_y < mon_y1 &&
                (y1 - std::max(y0, edge_y)) >= kMinWorkareaPx) {
                y0 = std::max(y0, edge_y);
            }
        }
        if (strut.bottom > 0) {
            const int edge_y = static_cast<int>(screen_height_) - static_cast<int>(strut.bottom);
            const bool overlaps_x = (strut.bottom_end_x == 0) ||
                (static_cast<int>(strut.bottom_start_x) < mon_x1 &&
                 static_cast<int>(strut.bottom_end_x) >= mon_x0);
            if (overlaps_x && edge_y > mon_y0 && edge_y < mon_y1 &&
                (std::min(y1, edge_y) - y0) >= kMinWorkareaPx) {
                y1 = std::min(y1, edge_y);
            }
        }
        if (strut.left > 0) {
            const int edge_x = static_cast<int>(strut.left);
            const bool overlaps_y = (strut.left_end_y == 0) ||
                (static_cast<int>(strut.left_start_y) < mon_y1 &&
                 static_cast<int>(strut.left_end_y) >= mon_y0);
            if (overlaps_y && edge_x > mon_x0 && edge_x < mon_x1 &&
                (x1 - std::max(x0, edge_x)) >= kMinWorkareaPx) {
                x0 = std::max(x0, edge_x);
            }
        }
        if (strut.right > 0) {
            const int edge_x = static_cast<int>(screen_width_) - static_cast<int>(strut.right);
            const bool overlaps_y = (strut.right_end_y == 0) ||
                (static_cast<int>(strut.right_start_y) < mon_y1 &&
                 static_cast<int>(strut.right_end_y) >= mon_y0);
            if (overlaps_y && edge_x > mon_x0 && edge_x < mon_x1 &&
                (std::min(x1, edge_x) - x0) >= kMinWorkareaPx) {
                x1 = std::min(x1, edge_x);
            }
        }
    }

    return Rect{
        static_cast<int16_t>(x0),
        static_cast<int16_t>(y0),
        static_cast<uint16_t>(std::max<int>(1, x1 - x0)),
        static_cast<uint16_t>(std::max<int>(1, y1 - y0))
    };
}

Rect WindowManager::workarea_for_monitor(const Rect& mon) const noexcept {
    if (settings_.windows_cover_taskbar || settings_.effective_hide_taskbar()) {
        return mon;
    }
    return strut_workarea_for_monitor(mon);
}

Rect WindowManager::workarea_for_rect(const Rect& r) const noexcept {
    if (monitors_.empty()) return workarea_;
    return workarea_for_monitor(monitor_for_rect(monitors_, r));
}

void WindowManager::recompute_workarea() {
    const Rect prev_wa = workarea_;
    monitors_ = query_monitors(conn_, screen_);
    const Rect pmon = primary_monitor(monitors_).rect;
    workarea_ = workarea_for_monitor(pmon);

    if (ewmh_initialized_) {
        xcb_ewmh_geometry_t geom{
            static_cast<uint32_t>(workarea_.x),
            static_cast<uint32_t>(workarea_.y),
            static_cast<uint32_t>(workarea_.width),
            static_cast<uint32_t>(workarea_.height),
        };
        const uint32_t n_desks = std::max<uint32_t>(1u, num_desktops_);
        std::vector<xcb_ewmh_geometry_t> workareas(n_desks, geom);
        xcb_ewmh_set_workarea(&ewmh_, screen_idx_, n_desks, workareas.data());
    }

    for (auto& [win, client] : clients_) {
        const Rect mon = monitors_.empty() ? Rect{0, 0, screen_width_, screen_height_}
                                           : monitor_for_rect(monitors_, client.rect);
        const Rect mon_wa = workarea_for_monitor(mon);
        if (client.fullscreen) {
            client.rect = mon;
            configure_client_rect(win, client.rect, 0);
        } else if (client.maximized) {
            Rect max_rect{
                mon_wa.x,
                mon_wa.y,
                std::max<uint16_t>(kMinClientWidth, mon_wa.width),
                std::max<uint16_t>(kMinClientHeight, mon_wa.height)
            };
            client.rect = max_rect;
            configure_client_rect(win, max_rect, 0);
        } else {
            Rect clamped = client.rect;
            clamp_rect_to_workarea(clamped, client.is_floating);
            if (clamped.x != client.rect.x || clamped.y != client.rect.y ||
                clamped.width != client.rect.width || clamped.height != client.rect.height) {
                client.rect = clamped;
                configure_client_rect(win, clamped, effective_border_width(client));
            }
        }
    }
    raise_docks();
    if (!wp_fade_.active &&
        (prev_wa.x != workarea_.x || prev_wa.y != workarea_.y ||
         prev_wa.width != workarea_.width || prev_wa.height != workarea_.height) &&
        ((settings_.show_desktop_icons && !desktop_items_.empty()) || settings_.show_desktop_clock)) {
        assign_desktop_item_grid_slots();
        refresh_desktop_surface();
    }
}

void WindowManager::clamp_rect_to_workarea(Rect& rect, bool allow_small) const {
    const Rect wa = workarea_for_rect(rect);
    const int bw = static_cast<int>(border_width());
    const int min_w = allow_small ? 1 : static_cast<int>(kMinClientWidth);
    const int min_h = allow_small ? 1 : static_cast<int>(kMinClientHeight);
    const int max_w = std::max<int>(min_w, static_cast<int>(wa.width) - 2 * bw);
    const int max_h = std::max<int>(min_h, static_cast<int>(wa.height) - 2 * bw);

    rect.width = static_cast<uint16_t>(std::clamp<int>(rect.width, min_w, max_w));
    rect.height = static_cast<uint16_t>(std::clamp<int>(rect.height, min_h, max_h));

    const int min_x = wa.x;
    const int min_y = wa.y;
    const int max_x = wa.x + wa.width - (rect.width + 2 * bw);
    const int max_y = wa.y + wa.height - (rect.height + 2 * bw);

    rect.x = static_cast<int16_t>(std::clamp<int>(rect.x, min_x, std::max(min_x, max_x)));
    rect.y = static_cast<int16_t>(std::clamp<int>(rect.y, min_y, std::max(min_y, max_y)));
}

void WindowManager::set_icccm_wm_state(xcb_window_t win, uint32_t state) {
    if (wm_state_atom_ == XCB_ATOM_NONE) return;
    const uint32_t wm_state_data[2] = {state, XCB_WINDOW_NONE};
    xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, win, wm_state_atom_,
                        wm_state_atom_, 32, 2, wm_state_data);
}

void WindowManager::send_configure_notify(const ClientWindow& cw) {
    const uint16_t title_h = titlebar_height_for(cw);
    const uint16_t client_h = (cw.rect.height > title_h)
                                  ? static_cast<uint16_t>(cw.rect.height - title_h)
                                  : 1;
    xcb_configure_notify_event_t ev{};
    ev.response_type = XCB_CONFIGURE_NOTIFY;
    ev.event = cw.window;
    ev.window = cw.window;
    ev.above_sibling = XCB_WINDOW_NONE;
    ev.x = cw.rect.x;
    ev.y = static_cast<int16_t>(cw.rect.y + title_h);
    ev.width = cw.rect.width;
    ev.height = client_h;
    ev.border_width = 0;
    ev.override_redirect = 0;
    xcb_send_event(conn_, 0, cw.window, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&ev));
}

void WindowManager::apply_frame_shape(ClientWindow& cw, uint16_t border_w) {
    if (cw.frame == XCB_WINDOW_NONE) return;
    if (compositor_active_ || border_w == 0) {
        if (cw.has_xshape) {
            apply_rounded_shape(conn_, cw.frame, cw.rect.width, cw.rect.height, 0);
            cw.has_xshape = false;
        }
        return;
    }
    apply_rounded_shape(conn_, cw.frame,
                        static_cast<uint16_t>(cw.rect.width + 2 * border_w),
                        static_cast<uint16_t>(cw.rect.height + 2 * border_w),
                        12, static_cast<int16_t>(-static_cast<int16_t>(border_w)));
    cw.has_xshape = true;
}

void WindowManager::configure_client_rect(xcb_window_t win, const Rect& rect, uint16_t border_w) {
    if (border_w == UINT16_MAX) border_w = border_width();
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;

    const uint16_t title_h = titlebar_height_for(cw);
    const uint16_t client_h = (rect.height > title_h)
                                  ? static_cast<uint16_t>(rect.height - title_h)
                                  : 1;

    if (cw.frame != XCB_WINDOW_NONE) {
        const int32_t fx = cw.parked_offscreen ? -16384 : static_cast<int32_t>(rect.x);
        const uint32_t frame_vals[] = {
            static_cast<uint32_t>(fx),
            static_cast<uint32_t>(static_cast<int32_t>(rect.y)),
            static_cast<uint32_t>(rect.width),
            static_cast<uint32_t>(rect.height),
            static_cast<uint32_t>(border_w)
        };
        const uint16_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                              XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
                              XCB_CONFIG_WINDOW_BORDER_WIDTH;
        xcb_configure_window(conn_, cw.frame, mask, frame_vals);

        const uint32_t bpx = (border_w == 0)
            ? 0x161b24u
            : ((win == focused_window_) ? accent_primary_rgb(settings_.accent_color) : theme::kBorderUnfocused);
        xcb_change_window_attributes(conn_, cw.frame, XCB_CW_BORDER_PIXEL, &bpx);

        const uint32_t client_vals[] = {
            0u,
            static_cast<uint32_t>(title_h),
            static_cast<uint32_t>(rect.width),
            static_cast<uint32_t>(client_h),
            0u
        };
        xcb_configure_window(conn_, win, mask, client_vals);

        cw.rect = rect;
        apply_frame_shape(cw, border_w);
        update_frame_extents(win, cw, border_w);
        draw_titlebar(cw);
        send_configure_notify(cw);
    }
}

std::vector<xcb_window_t> WindowManager::collect_tier3_fullscreen_frames() const {
    std::vector<xcb_window_t> out;
    auto mon_key = [this](const Rect& r) -> std::pair<int16_t, int16_t> {
        if (monitors_.empty()) return {0, 0};
        const Rect m = monitor_for_rect(monitors_, r);
        return {m.x, m.y};
    };

    bool has_focused_normal = false;
    std::pair<int16_t, int16_t> focused_mon{0, 0};
    if (focused_window_ != XCB_WINDOW_NONE) {
        auto fit = clients_.find(focused_window_);
        if (fit != clients_.end() && !fit->second.fullscreen &&
            fit->second.mapped && !fit->second.minimized &&
            client_on_desktop(fit->second, current_desktop_)) {
            has_focused_normal = true;
            focused_mon = mon_key(fit->second.rect);
        }
    }

    xcb_window_t focused_fs_target = XCB_WINDOW_NONE;
    for (xcb_window_t w : client_order_) {
        auto it = clients_.find(w);
        if (it == clients_.end()) continue;
        const ClientWindow& cw = it->second;
        if (!cw.fullscreen || !cw.mapped || cw.minimized || !client_on_desktop(cw, current_desktop_)) {
            continue;
        }
        if (has_focused_normal && mon_key(cw.rect) == focused_mon) {
            continue;
        }
        const xcb_window_t target = (cw.frame != XCB_WINDOW_NONE) ? cw.frame : w;
        if (w == focused_window_) {
            focused_fs_target = target;
        } else {
            out.push_back(target);
        }
    }
    if (focused_fs_target != XCB_WINDOW_NONE) {
        out.push_back(focused_fs_target);
    }
    return out;
}

struct XiCookie {
    unsigned int sequence;
};

struct XiQueryPointerReply {
    uint8_t response_type;
    uint8_t pad0;
    uint16_t sequence;
    uint32_t length;
    xcb_window_t root;
    xcb_window_t child;
    int32_t root_x;
    int32_t root_y;
    int32_t win_x;
    int32_t win_y;
    uint8_t same_screen;
    uint8_t pad1;
    uint16_t buttons_len;
    uint32_t mods[4];
    uint8_t group[4];
};
static_assert(sizeof(XiQueryPointerReply) == 56);

struct XiQueryVersionReply {
    uint8_t response_type;
    uint8_t pad0;
    uint16_t sequence;
    uint32_t length;
    uint16_t major_version;
    uint16_t minor_version;
    uint8_t pad1[20];
};

struct Xi2Loader {
    using FnQueryVersion = XiCookie (*)(xcb_connection_t*, uint16_t, uint16_t);
    using FnQueryVersionReply = XiQueryVersionReply* (*)(xcb_connection_t*, XiCookie, xcb_generic_error_t**);
    using FnQueryPointer = XiCookie (*)(xcb_connection_t*, xcb_window_t, uint16_t);
    using FnQueryPointerReply = XiQueryPointerReply* (*)(xcb_connection_t*, XiCookie, xcb_generic_error_t**);

    void* handle = nullptr;
    FnQueryVersion query_version = nullptr;
    FnQueryVersionReply query_version_reply = nullptr;
    FnQueryPointer query_pointer = nullptr;
    FnQueryPointerReply query_pointer_reply = nullptr;
    xcb_connection_t* inited_conn = nullptr;
    bool loaded = false;

    bool ensure(xcb_connection_t* conn) {
        if (!loaded) {
            loaded = true;
            handle = dlopen("libxcb-xinput.so.0", RTLD_LAZY | RTLD_LOCAL);
            if (!handle) handle = dlopen("libxcb-xinput.so", RTLD_LAZY | RTLD_LOCAL);
            if (handle) {
                auto load_fn = [this](const char* sym, auto& out) {
                    void* ptr = dlsym(handle, sym);
                    if (ptr) std::memcpy(&out, &ptr, sizeof(out));
                };
                load_fn("xcb_input_xi_query_version", query_version);
                load_fn("xcb_input_xi_query_version_reply", query_version_reply);
                load_fn("xcb_input_xi_query_pointer", query_pointer);
                load_fn("xcb_input_xi_query_pointer_reply", query_pointer_reply);
            }
        }
        if (!query_version || !query_version_reply || !query_pointer || !query_pointer_reply) {
            return false;
        }
        if (inited_conn != conn) {
            inited_conn = conn;
            const XiCookie ck = query_version(conn, 2, 0);
            UniqueMalloc<XiQueryVersionReply> vr(query_version_reply(conn, ck, nullptr));
            if (!vr || vr->major_version < 2) {
                query_pointer = nullptr;
                return false;
            }
        }
        return true;
    }
};

Xi2Loader& xi2_loader() {
    static Xi2Loader loader;
    return loader;
}

bool WindowManager::is_core_pointer_near(int16_t root_x, int16_t root_y) const {
    if (!conn_ || !screen_) return true;
    auto& xi2 = xi2_loader();
    if (xi2.ensure(conn_)) {
        const XiCookie xick = xi2.query_pointer(conn_, screen_->root, 2 /*Virtual core pointer*/);
        UniqueMalloc<XiQueryPointerReply> xp(xi2.query_pointer_reply(conn_, xick, nullptr));
        if (xp) {
            const int core_x = static_cast<int>(xp->root_x >> 16);
            const int core_y = static_cast<int>(xp->root_y >> 16);
            return std::abs(core_x - static_cast<int>(root_x)) <= 4 &&
                   std::abs(core_y - static_cast<int>(root_y)) <= 4;
        }
    }
    auto cookie = xcb_query_pointer(conn_, screen_->root);
    UniqueMalloc<xcb_query_pointer_reply_t> qp(
        xcb_query_pointer_reply(conn_, cookie, nullptr));
    if (!qp) return true;
    return std::abs(static_cast<int>(qp->root_x) - static_cast<int>(root_x)) <= 4 &&
           std::abs(static_cast<int>(qp->root_y) - static_cast<int>(root_y)) <= 4;
}

void WindowManager::poll_dock_edge_reveal() {
    if (!settings_.windows_cover_taskbar || docks_.empty() || !conn_ || !screen_) {
        if (dock_edge_revealed_) {
            dock_edge_revealed_ = false;
            stacking_dirty_ = true;
            raise_docks();
            xcb_flush(conn_);
        }
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_edge_poll_).count() < 90) {
        return;
    }
    last_edge_poll_ = now;
    if (drag_mode_ != DragMode::None || desktop_drag_active_ || desktop_rubberband_active_) return;
    if (!collect_tier3_fullscreen_frames().empty()) return;

    auto qpc = xcb_query_pointer(conn_, screen_->root);
    UniqueMalloc<xcb_query_pointer_reply_t> qp(xcb_query_pointer_reply(conn_, qpc, nullptr));
    if (!qp) return;

    const Rect pmon = monitors_.empty()
                          ? Rect{0, 0, screen_width_, screen_height_}
                          : primary_monitor(monitors_).rect;
    const int pmon_x0 = pmon.x;
    const int pmon_x1 = pmon.x + static_cast<int>(pmon.width);
    const int pmon_y0 = pmon.y;
    const int pmon_y1 = pmon.y + static_cast<int>(pmon.height);
    int top_h = 0;
    int bot_h = 0;
    for (const auto& [dwin, strut] : docks_) {
        (void)dwin;
        if (strut.top > 0) {
            const int edge_y = static_cast<int>(strut.top);
            const bool overlaps_x = (strut.top_end_x == 0) ||
                (static_cast<int>(strut.top_start_x) < pmon_x1 &&
                 static_cast<int>(strut.top_end_x) >= pmon_x0);
            if (overlaps_x && edge_y > pmon_y0 && edge_y < pmon_y1) {
                top_h = std::max<int>(top_h, edge_y - pmon_y0);
            }
        }
        if (strut.bottom > 0) {
            const int edge_y = static_cast<int>(screen_height_) - static_cast<int>(strut.bottom);
            const bool overlaps_x = (strut.bottom_end_x == 0) ||
                (static_cast<int>(strut.bottom_start_x) < pmon_x1 &&
                 static_cast<int>(strut.bottom_end_x) >= pmon_x0);
            if (overlaps_x && edge_y > pmon_y0 && edge_y < pmon_y1) {
                bot_h = std::max<int>(bot_h, pmon_y1 - edge_y);
            }
        }
    }
    const bool is_top_bar =
        (top_h > 0 && bot_h == 0) ||
        (top_h == 0 && bot_h == 0 &&
         (settings_.panel_layout == "top" || settings_.panel_layout == "taskbar-top"));
    const int thickness = std::max<int>(36, is_top_bar ? top_h : bot_h);

    const int py = static_cast<int>(qp->root_y);
    const int px = static_cast<int>(qp->root_x);
    const bool in_mon_x = (px >= pmon.x && px < pmon.x + static_cast<int>(pmon.width));
    const bool at_edge = in_mon_x && (is_top_bar
        ? (py >= pmon.y && py <= pmon.y + 3)
        : (py >= pmon.y + static_cast<int>(pmon.height) - 3 &&
           py <= pmon.y + static_cast<int>(pmon.height)));

    bool next_rev = dock_edge_revealed_;
    if (!dock_edge_revealed_) {
        if (at_edge) next_rev = true;
    } else {
        const bool in_dock_zone = in_mon_x && (is_top_bar
            ? (py >= pmon.y && py <= pmon.y + thickness + 14)
            : (py >= pmon.y + static_cast<int>(pmon.height) - thickness - 14 &&
               py <= pmon.y + static_cast<int>(pmon.height)));
        if (!in_dock_zone && !panel_popup_open_) {
            next_rev = false;
        }
    }

    if (next_rev != dock_edge_revealed_) {
        dock_edge_revealed_ = next_rev;
        stacking_dirty_ = true;
        raise_docks();
        xcb_flush(conn_);
    }
}

void WindowManager::raise_docks() {
    auto restack_desktop_layers = [&]() {
        const uint32_t stack_below = XCB_STACK_MODE_BELOW;
        // Bottom -> Top: desktop_windows_ < desktop_overlay_win_ < widget_windows_ < normal clients
        for (xcb_window_t wwin : widget_windows_) {
            xcb_configure_window(conn_, wwin, XCB_CONFIG_WINDOW_STACK_MODE, &stack_below);
        }
        const bool has_overlay =
            desktop_overlay_mapped_ && desktop_overlay_win_ != XCB_WINDOW_NONE;
        if (has_overlay) {
            xcb_configure_window(conn_, desktop_overlay_win_,
                                 XCB_CONFIG_WINDOW_STACK_MODE, &stack_below);
        }
        if (desktop_windows_.empty()) return;
        for (xcb_window_t dwin : desktop_windows_) {
            if (has_overlay) {
                const uint32_t below_overlay[] = {desktop_overlay_win_, XCB_STACK_MODE_BELOW};
                xcb_configure_window(conn_, dwin,
                                     XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE,
                                     below_overlay);
            } else {
                xcb_configure_window(conn_, dwin, XCB_CONFIG_WINDOW_STACK_MODE, &stack_below);
            }
        }
    };

    if (stacking_dirty_) {
        restack_desktop_layers();
    }

    const auto fs_frames = collect_tier3_fullscreen_frames();
    if (!fs_frames.empty() && !panel_popup_open_) {
        if (!stacking_dirty_ && docks_stacked_below_fs_ == fs_frames.front()) {
            return;
        }
        const uint32_t stack_above = XCB_STACK_MODE_ABOVE;
        for (xcb_window_t target : fs_frames) {
            xcb_configure_window(conn_, target, XCB_CONFIG_WINDOW_STACK_MODE, &stack_above);
        }
        for (const auto& [dock_win, strut] : docks_) {
            (void)strut;
            const uint32_t below_vals[] = {fs_frames.front(), XCB_STACK_MODE_BELOW};
            xcb_configure_window(conn_, dock_win,
                                 XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE,
                                 below_vals);
        }
        docks_stacked_below_fs_ = fs_frames.front();
        docks_stacked_below_clients_ = false;
        stacking_dirty_ = false;
        return;
    }

    if (settings_.windows_cover_taskbar && !dock_edge_revealed_ && !panel_popup_open_) {
        bool any_visible = false;
        for (const auto& [win, cw] : clients_) {
            (void)win;
            if (!cw.minimized && cw.mapped && client_on_desktop(cw, current_desktop_)) {
                any_visible = true;
                break;
            }
        }
        if (any_visible) {
            if (stacking_dirty_ || !docks_stacked_below_clients_) {
                const uint32_t stack_below = XCB_STACK_MODE_BELOW;
                for (const auto& [dock_win, strut] : docks_) {
                    (void)strut;
                    xcb_configure_window(conn_, dock_win, XCB_CONFIG_WINDOW_STACK_MODE, &stack_below);
                }
                // Keep live wallpaper + desktop overlay strictly underneath docks
                restack_desktop_layers();
                docks_stacked_below_clients_ = true;
            }
            docks_stacked_below_fs_ = XCB_WINDOW_NONE;
            stacking_dirty_ = false;
            return;
        }
    }

    const uint32_t stack_above = XCB_STACK_MODE_ABOVE;
    if (panel_popup_open_ && panel_popup_win_ != XCB_WINDOW_NONE && panel_popup_fullscreen_) {
        // Keep fullscreen app overview strictly above docks/taskbars
        xcb_configure_window(conn_, panel_popup_win_, XCB_CONFIG_WINDOW_STACK_MODE, &stack_above);
        const uint32_t below_popup[] = {panel_popup_win_, XCB_STACK_MODE_BELOW};
        for (const auto& [dock_win, strut] : docks_) {
            (void)strut;
            xcb_configure_window(conn_, dock_win,
                                 XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE,
                                 below_popup);
        }
    } else {
        for (const auto& [dock_win, strut] : docks_) {
            (void)strut;
            xcb_configure_window(conn_, dock_win, XCB_CONFIG_WINDOW_STACK_MODE, &stack_above);
        }
        if (panel_popup_open_ && panel_popup_win_ != XCB_WINDOW_NONE) {
            xcb_configure_window(conn_, panel_popup_win_, XCB_CONFIG_WINDOW_STACK_MODE, &stack_above);
        }
    }
    docks_stacked_below_fs_ = XCB_WINDOW_NONE;
    docks_stacked_below_clients_ = false;
    stacking_dirty_ = false;
}

void WindowManager::manage_desktop(xcb_window_t win) {
    if (desktop_windows_.contains(win)) return;
    desktop_windows_.insert(win);
    // Live/desktop window covers root wallpaper: release WM root wallpaper buffers & SHM
    if (!wp_fade_.active) {
        cached_wp_base_.pixels.clear();
        cached_wp_base_.pixels.shrink_to_fit();
        cached_wp_base_.width = 0;
        cached_wp_base_.height = 0;
        cached_wp_key_.clear();
        prev_wallpaper_pixels_.clear();
        prev_wallpaper_pixels_.shrink_to_fit();
        desktop_sub_scratch_.pixels.clear();
        desktop_sub_scratch_.pixels.shrink_to_fit();
        shm_blitter_.release(conn_);
        trim_heap_pages();
    }

    const uint32_t ev_mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(conn_, win, XCB_CW_EVENT_MASK, &ev_mask);

    int16_t dx = 0;
    int16_t dy = 0;
    uint16_t dw = screen_width_;
    uint16_t dh = screen_height_;
    auto geom_cookie = xcb_get_geometry(conn_, win);
    UniqueMalloc<xcb_get_geometry_reply_t> geom(
        xcb_get_geometry_reply(conn_, geom_cookie, nullptr));
    if (geom && geom->width > 1 && geom->height > 1) {
        dx = geom->x;
        dy = geom->y;
        dw = geom->width;
        dh = geom->height;
    }

    const uint32_t cfg_vals[] = {
        static_cast<uint32_t>(static_cast<int32_t>(dx)),
        static_cast<uint32_t>(static_cast<int32_t>(dy)),
        dw,
        dh,
        0u,
        XCB_STACK_MODE_BELOW
    };
    xcb_configure_window(conn_, win,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                             XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
                             XCB_CONFIG_WINDOW_BORDER_WIDTH | XCB_CONFIG_WINDOW_STACK_MODE,
                         cfg_vals);
    xcb_map_window(conn_, win);

    stacking_dirty_ = true;
    sync_desktop_overlay();
    raise_docks();
    xcb_flush(conn_);
}

void WindowManager::manage_widget(xcb_window_t win) {
    if (widget_windows_.contains(win)) return;
    widget_windows_.insert(win);

    const uint32_t ev_mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(conn_, win, XCB_CW_EVENT_MASK, &ev_mask);

    const uint32_t cfg_vals[] = {0u, XCB_STACK_MODE_BELOW};
    xcb_configure_window(conn_, win,
                         XCB_CONFIG_WINDOW_BORDER_WIDTH | XCB_CONFIG_WINDOW_STACK_MODE,
                         cfg_vals);
    xcb_map_window(conn_, win);

    stacking_dirty_ = true;
    raise_docks();
    xcb_flush(conn_);
}

void WindowManager::manage_dock(xcb_window_t win) {
    Strut strut{};
    read_window_strut(win, strut);
    docks_[win] = strut;

    const uint32_t ev_mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn_, win, XCB_CW_EVENT_MASK, &ev_mask);

    const uint32_t bw = 0;
    xcb_configure_window(conn_, win, XCB_CONFIG_WINDOW_BORDER_WIDTH, &bw);
    xcb_map_window(conn_, win);

    stacking_dirty_ = true;
    recompute_workarea();
    raise_docks();
}

void WindowManager::manage_client(xcb_window_t win, bool start_minimized) {
    if (clients_.contains(win) || docks_.contains(win) ||
        desktop_windows_.contains(win) || widget_windows_.contains(win) ||
        frame_to_client_.contains(win)) {
        return;
    }
    compositor_active_ = is_compositor_active(conn_, screen_idx_);

    auto geom_cookie = xcb_get_geometry(conn_, win);
    UniqueMalloc<xcb_get_geometry_reply_t> geom(
        xcb_get_geometry_reply(conn_, geom_cookie, nullptr));

    ClientWindow cw;
    cw.window = win;
    cw.title = read_window_title(win);
    cw.minimized = start_minimized;
    cw.mapped = false;
    cw.decorated = should_decorate(win);
    refresh_client_hints(win, cw);

    bool want_fs = false;
    bool want_max = false;
    bool want_sticky = false;
    uint32_t initial_desktop = current_desktop_;
    if (ewmh_initialized_) {
        uint32_t existing_desk = 0;
        auto desk_cookie = xcb_ewmh_get_wm_desktop(&ewmh_, win);
        if (xcb_ewmh_get_wm_desktop_reply(&ewmh_, desk_cookie, &existing_desk, nullptr) &&
            (existing_desk == kStickyDesktop || existing_desk < num_desktops_)) {
            initial_desktop = existing_desk;
        } else if (cw.transient_for != XCB_WINDOW_NONE) {
            auto pit = clients_.find(cw.transient_for);
            if (pit != clients_.end()) {
                initial_desktop = pit->second.desktop;
            }
        }

        xcb_ewmh_get_atoms_reply_t states{};
        auto st_cookie = xcb_ewmh_get_wm_state(&ewmh_, win);
        if (xcb_ewmh_get_wm_state_reply(&ewmh_, st_cookie, &states, nullptr)) {
            for (uint32_t i = 0; i < states.atoms_len; ++i) {
                const xcb_atom_t s = states.atoms[i];
                if (s == ewmh_._NET_WM_STATE_FULLSCREEN) {
                    want_fs = true;
                } else if (s == ewmh_._NET_WM_STATE_MAXIMIZED_HORZ ||
                           s == ewmh_._NET_WM_STATE_MAXIMIZED_VERT) {
                    want_max = true;
                } else if (s == ewmh_._NET_WM_STATE_MODAL) {
                    cw.modal = true;
                } else if (s == ewmh_._NET_WM_STATE_ABOVE) {
                    cw.above = true;
                } else if (s == ewmh_._NET_WM_STATE_STICKY) {
                    want_sticky = true;
                } else if (s == ewmh_._NET_WM_STATE_SKIP_TASKBAR) {
                    cw.skip_taskbar = true;
                } else if (s == ewmh_._NET_WM_STATE_SKIP_PAGER) {
                    cw.skip_pager = true;
                } else if (s == ewmh_._NET_WM_STATE_DEMANDS_ATTENTION) {
                    cw.demands_attention = true;
                }
            }
            xcb_ewmh_get_atoms_reply_wipe(&states);
        }
    }

    bool has_us_pos = false;
    {
        xcb_size_hints_t sh{};
        auto sh_cookie = xcb_icccm_get_wm_normal_hints(conn_, win);
        if (xcb_icccm_get_wm_normal_hints_reply(conn_, sh_cookie, &sh, nullptr)) {
            has_us_pos = (sh.flags & XCB_ICCCM_SIZE_HINT_US_POSITION) != 0;
            if ((sh.flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) &&
                (sh.flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) &&
                sh.min_width > 0 && sh.min_height > 0 &&
                sh.min_width == sh.max_width && sh.min_height == sh.max_height) {
                cw.is_floating = true;
            }
        }
    }

    if (cw.modal || cw.is_splash || cw.is_dialog || cw.is_utility || cw.is_popup ||
        cw.transient_for != XCB_WINDOW_NONE) {
        cw.is_floating = true;
    }
    if (want_sticky) {
        initial_desktop = kStickyDesktop;
    }
    cw.desktop = initial_desktop;

    const uint16_t title_h = titlebar_height_for(cw);
    Rect rect{};
    if (geom) {
        rect.x = geom->x;
        rect.y = geom->y;
        rect.width = geom->width > 0 ? geom->width : kDefaultClientWidth;
        const uint32_t raw_h = geom->height > 0 ? geom->height : kDefaultClientHeight;
        rect.height = static_cast<uint16_t>(std::min<uint32_t>(65535u, raw_h + title_h));
    } else {
        rect.width = kDefaultClientWidth;
        rect.height = static_cast<uint16_t>(kDefaultClientHeight + title_h);
    }

    const bool center_floating =
        (cw.is_splash || cw.is_dialog || cw.transient_for != XCB_WINDOW_NONE) && !cw.is_popup;
    if (center_floating && (!has_us_pos || (rect.x <= 0 && rect.y <= 0))) {
        auto pit = (cw.transient_for != XCB_WINDOW_NONE) ? clients_.find(cw.transient_for) : clients_.end();
        if (pit != clients_.end() && !pit->second.parked_offscreen) {
            const Rect& pr = pit->second.rect;
            rect.x = static_cast<int16_t>(
                pr.x + (static_cast<int>(pr.width) - static_cast<int>(rect.width)) / 2);
            rect.y = static_cast<int16_t>(
                pr.y + (static_cast<int>(pr.height) - static_cast<int>(rect.height)) / 2);
        } else {
            Rect ref_wa = workarea_;
            if (focused_window_ != XCB_WINDOW_NONE) {
                auto fit = clients_.find(focused_window_);
                if (fit != clients_.end() && client_on_desktop(fit->second, current_desktop_) &&
                    !fit->second.parked_offscreen) {
                    ref_wa = workarea_for_rect(fit->second.rect);
                }
            }
            rect.x = static_cast<int16_t>(
                ref_wa.x + (static_cast<int>(ref_wa.width) - static_cast<int>(rect.width)) / 2);
            rect.y = static_cast<int16_t>(
                ref_wa.y + (static_cast<int>(ref_wa.height) - static_cast<int>(rect.height)) / 2);
        }
    } else if (!cw.is_floating &&
               ((rect.x <= 0 && rect.y <= 0) ||
                rect.x >= static_cast<int>(screen_width_) ||
                rect.y >= static_cast<int>(screen_height_))) {
        const int16_t step = static_cast<int16_t>((cascade_offset_ % kMaxCascadeSteps) * kCascadeStepPx);
        ++cascade_offset_;
        rect.x = static_cast<int16_t>(workarea_.x + 120 + step);
        rect.y = static_cast<int16_t>(workarea_.y + 36 + step);
    }
    clamp_rect_to_workarea(rect, cw.is_floating);

    const uint16_t init_bw = effective_border_width(cw);
    const uint32_t init_border_px = (init_bw == 0) ? 0x161b24u : theme::kBorderUnfocused;
    const xcb_window_t frame = xcb_generate_id(conn_);
    const uint32_t frame_mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK;
    const uint32_t frame_vals[] = {
        0x1a202c,
        init_border_px,
        XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
            XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS |
            XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION |
            XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW
    };
    xcb_create_window(conn_, XCB_COPY_FROM_PARENT, frame, screen_->root,
                      rect.x, rect.y, rect.width, rect.height, init_bw,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen_->root_visual,
                      frame_mask, frame_vals);

    const xcb_gcontext_t title_gc = xcb_generate_id(conn_);
    const uint32_t gc_vals[] = {0xf1f5f9, 0x1a202c, 0};
    xcb_create_gc(conn_, title_gc, frame,
                  XCB_GC_FOREGROUND | XCB_GC_BACKGROUND | XCB_GC_GRAPHICS_EXPOSURES, gc_vals);

    const uint32_t zero_bw = 0;
    xcb_configure_window(conn_, win, XCB_CONFIG_WINDOW_BORDER_WIDTH, &zero_bw);

    xcb_change_save_set(conn_, XCB_SET_MODE_INSERT, win);
    const uint32_t client_ev_mask =
        XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_FOCUS_CHANGE |
        XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn_, win, XCB_CW_EVENT_MASK, &client_ev_mask);

    xcb_reparent_window(conn_, win, frame, 0, static_cast<int16_t>(title_h));

    cw.frame = frame;
    cw.title_gc = title_gc;
    cw.rect = rect;
    cw.saved_rect = rect;
    clients_[win] = cw;
    frame_to_client_[frame] = win;
    client_order_.push_back(win);
    stacking_order_.push_back(win);

    grab_client_buttons(win);
    if (!mpx_invis_cursors_.empty()) {
        hide_mpx_cursors_on_window(frame);
        hide_mpx_cursors_on_window(win);
    }

    float rule_opacity = 0.0f;
    if (!window_rules_.empty()) {
        std::string hay = detail::lower_ascii(cw.title);
        xcb_icccm_get_wm_class_reply_t cls_rep{};
        auto cls_ck = xcb_icccm_get_wm_class(conn_, win);
        if (xcb_icccm_get_wm_class_reply(conn_, cls_ck, &cls_rep, nullptr)) {
            if (cls_rep.instance_name) {
                hay += ' ';
                hay += detail::lower_ascii(cls_rep.instance_name);
            }
            if (cls_rep.class_name) {
                hay += ' ';
                hay += detail::lower_ascii(cls_rep.class_name);
            }
            xcb_icccm_get_wm_class_reply_wipe(&cls_rep);
        }
        for (const auto& r : window_rules_) {
            if (r.match.empty() || hay.find(r.match) == std::string::npos) continue;
            if (r.sticky) {
                clients_[win].desktop = kStickyDesktop;
            } else if (r.desktop >= 0 && static_cast<uint32_t>(r.desktop) < num_desktops_) {
                clients_[win].desktop = static_cast<uint32_t>(r.desktop);
            }
            if (r.has_borderless && !cw.is_splash && !cw.is_popup) {
                clients_[win].rule_borderless_set = true;
                clients_[win].rule_borderless = r.borderless;
                clients_[win].decorated = !r.borderless;
            }
            if (!clients_[win].is_floating) {
                if (r.fullscreen) want_fs = true;
                if (r.maximized) want_max = true;
            }
            if (r.opacity >= 0.20f && r.opacity <= 1.0f) {
                rule_opacity = r.opacity;
                clients_[win].rule_opacity = r.opacity;
            }
            break;
        }
    }
    if (ewmh_initialized_) {
        xcb_ewmh_set_wm_desktop(&ewmh_, win, clients_[win].desktop);
    }
    if (clients_[win].is_splash || clients_[win].is_popup) {
        want_max = false;
    }

    if (rule_opacity >= 0.20f && rule_opacity <= 1.0f && net_wm_opacity_atom_ != XCB_ATOM_NONE) {
        set_window_opacity(conn_, net_wm_opacity_atom_, frame, rule_opacity);
    }

    if (want_fs) {
        set_fullscreen(win, true);
    } else if (want_max) {
        set_maximized(win, true, false);
    } else {
        configure_client_rect(win, rect, effective_border_width(clients_[win]));
    }

    if (start_minimized) {
        clients_[win].minimized = true;
        clients_[win].mapped = false;
        set_icccm_wm_state(win, 3 /*IconicState*/);
        update_wm_state_property(win, clients_[win]);
    } else {
        xcb_map_window(conn_, win);
        if (client_on_desktop(clients_[win], current_desktop_)) {
            xcb_map_window(conn_, frame);
            clients_[win].mapped = true;
        } else {
            clients_[win].mapped = false;
        }
        set_icccm_wm_state(win, 1 /*NormalState*/);
        update_wm_state_property(win, clients_[win]);
    }

    update_client_list();
    stacking_dirty_ = true;
    if (!start_minimized && client_on_desktop(clients_[win], current_desktop_)) {
        if (client_can_focus(clients_[win])) {
            focus_window(win);
        }
        raise_client(win);
    }
    raise_docks();
    update_occluded_monitors();
}

void WindowManager::unmanage_window(xcb_window_t win, bool destroyed) {
    if (desktop_windows_.erase(win) > 0) {
        stacking_dirty_ = true;
        sync_desktop_overlay();
        if (desktop_windows_.empty()) {
            apply_wallpaper(false);
        }
        raise_docks();
        xcb_flush(conn_);
        return;
    }

    if (widget_windows_.erase(win) > 0) {
        stacking_dirty_ = true;
        raise_docks();
        xcb_flush(conn_);
        return;
    }

    if (docks_.erase(win) > 0) {
        docks_stacked_below_fs_ = XCB_WINDOW_NONE;
        stacking_dirty_ = true;
        recompute_workarea();
        raise_docks();
        return;
    }

    auto it = clients_.find(win);
    if (it == clients_.end()) {
        return;
    }

    const xcb_window_t frame = it->second.frame;
    const xcb_gcontext_t title_gc = it->second.title_gc;
    const Rect rect = it->second.rect;
    const xcb_window_t transient_parent = it->second.transient_for;
    const bool was_fullscreen = it->second.fullscreen;
    const bool was_click_grabbed = it->second.click_grabbed;
    const bool was_bg_input = it->second.bg_input_active;
    if (docks_stacked_below_fs_ == frame || docks_stacked_below_fs_ == win) {
        docks_stacked_below_fs_ = XCB_WINDOW_NONE;
    }
    if (win == snap_picker_target_ || win == max_hover_win_) {
        hide_snap_picker();
        max_hover_win_ = XCB_WINDOW_NONE;
    }
    stacking_dirty_ = true;
    clients_.erase(it);
    for (auto& [cid, other] : clients_) {
        (void)cid;
        if (other.transient_for == win) {
            other.transient_for = transient_parent;
        }
    }
    if (frame != XCB_WINDOW_NONE) {
        frame_to_client_.erase(frame);
        if (!destroyed) {
            const uint32_t zero_mask = 0;
            xcb_change_window_attributes(conn_, win, XCB_CW_EVENT_MASK, &zero_mask);
            if (was_click_grabbed && xinput2_available_) {
                const auto& xi = XcbXiApi::get();
                const std::array<uint32_t, 4> mods = {
                    0u,
                    static_cast<uint32_t>(XCB_MOD_MASK_LOCK),
                    static_cast<uint32_t>(numlock_mask_),
                    static_cast<uint32_t>(XCB_MOD_MASK_LOCK | numlock_mask_),
                };
                for (uint32_t btn : {1u, 3u}) {
                    xi.passive_ungrab(conn_, win, btn, kCorePointerDeviceId,
                                      static_cast<uint16_t>(mods.size()),
                                      kXiGrabTypeButton, mods.data());
                }
            }
            xcb_ungrab_button(conn_, XCB_BUTTON_INDEX_ANY, win, XCB_MOD_MASK_ANY);
            if (was_bg_input) {
                xi_set_client_pointer(win, kCorePointerDeviceId);
            }
            xcb_unmap_window(conn_, win);
            set_icccm_wm_state(win, 0 /*WithdrawnState*/);
            xcb_reparent_window(conn_, win, screen_->root, rect.x, rect.y);
            xcb_change_save_set(conn_, XCB_SET_MODE_DELETE, win);
            xcb_destroy_window(conn_, frame);
            xcb_flush(conn_);
        } else {
            xcb_destroy_window(conn_, frame);
        }
        if (title_gc != XCB_NONE) {
            xcb_free_gc(conn_, title_gc);
        }
    }
    ignore_unmap_.erase(win);
    window_anims_.erase(win);

    if (drag_window_ == win && drag_mode_ != DragMode::None) {
        hide_snap_preview();
        xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
        drag_mode_ = DragMode::None;
        drag_window_ = XCB_WINDOW_NONE;
    }

    std::erase(client_order_, win);
    std::erase(stacking_order_, win);
    std::erase(focus_mru_, win);
    for (auto wit = workspace_last_focus_.begin(); wit != workspace_last_focus_.end(); ) {
        if (wit->second == win) wit = workspace_last_focus_.erase(wit);
        else ++wit;
    }
    if (alt_tab_active_) {
        std::erase(alt_tab_list_, win);
        if (alt_tab_list_.empty()) {
            finish_alt_tab(false);
        } else {
            if (alt_tab_idx_ >= alt_tab_list_.size()) alt_tab_idx_ = 0;
            render_alt_tab();
        }
    }
    update_client_list();

    if (raised_window_ == win) {
        raised_window_ = XCB_WINDOW_NONE;
        if (focused_window_ != XCB_WINDOW_NONE && focused_window_ != win) {
            update_client_click_grab(focused_window_);
        }
    }

    if (focused_window_ == win || focused_window_ == XCB_WINDOW_NONE) {
        focused_window_ = XCB_WINDOW_NONE;
        const xcb_window_t next_focus = select_fallback_focus(win, transient_parent);
        if (next_focus != XCB_WINDOW_NONE) {
            focus_window(next_focus, true);
            raise_client(next_focus);
        } else {
            set_user_input_focus(screen_->root);
            if (ewmh_initialized_) {
                xcb_ewmh_set_active_window(&ewmh_, screen_idx_, XCB_WINDOW_NONE);
            }
        }
    }
    if (was_fullscreen || stacking_dirty_) {
        raise_docks();
    }
    update_occluded_monitors();
    update_auto_gamemode();
    xcb_flush(conn_);
}

void WindowManager::on_map_request(const xcb_map_request_event_t* ev) {
    if (frame_to_client_.contains(ev->window)) return;

    auto attr_cookie = xcb_get_window_attributes(conn_, ev->window);
    UniqueMalloc<xcb_get_window_attributes_reply_t> attr(
        xcb_get_window_attributes_reply(conn_, attr_cookie, nullptr));
    if (attr && attr->override_redirect) {
        xcb_map_window(conn_, ev->window);
        return;
    }

    if (is_desktop_window(ev->window)) {
        manage_desktop(ev->window);
    } else if (is_widget_window(ev->window)) {
        manage_widget(ev->window);
    } else if (is_dock_window(ev->window)) {
        manage_dock(ev->window);
    } else if (clients_.contains(ev->window)) {
        restore_window(ev->window);
    } else {
        manage_client(ev->window);
    }
}

void WindowManager::on_configure_request(const xcb_configure_request_event_t* ev) {
    if (desktop_windows_.contains(ev->window) || widget_windows_.contains(ev->window)) {
        uint16_t req_mask = ev->value_mask & static_cast<uint16_t>(
            ~(XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE));
        uint32_t values[7];
        uint32_t idx = 0;
        if (req_mask & XCB_CONFIG_WINDOW_X) values[idx++] = static_cast<uint32_t>(ev->x);
        if (req_mask & XCB_CONFIG_WINDOW_Y) values[idx++] = static_cast<uint32_t>(ev->y);
        if (req_mask & XCB_CONFIG_WINDOW_WIDTH) values[idx++] = ev->width;
        if (req_mask & XCB_CONFIG_WINDOW_HEIGHT) values[idx++] = ev->height;
        if (req_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) values[idx++] = 0;
        if (req_mask != 0) {
            xcb_configure_window(conn_, ev->window, req_mask, values);
        }
        stacking_dirty_ = true;
        raise_docks();
        return;
    }

    auto it = clients_.find(ev->window);
    if (it == clients_.end()) {
        uint16_t req_mask = ev->value_mask;
        const bool is_dock = docks_.contains(ev->window);
        if (is_dock) {
            req_mask &= static_cast<uint16_t>(
                ~(XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE));
        }
        uint32_t values[7];
        uint32_t idx = 0;
        if (req_mask & XCB_CONFIG_WINDOW_X) values[idx++] = static_cast<uint32_t>(ev->x);
        if (req_mask & XCB_CONFIG_WINDOW_Y) values[idx++] = static_cast<uint32_t>(ev->y);
        if (req_mask & XCB_CONFIG_WINDOW_WIDTH) values[idx++] = ev->width;
        if (req_mask & XCB_CONFIG_WINDOW_HEIGHT) values[idx++] = ev->height;
        if (req_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) values[idx++] = ev->border_width;
        if (req_mask & XCB_CONFIG_WINDOW_SIBLING) values[idx++] = ev->sibling;
        if (req_mask & XCB_CONFIG_WINDOW_STACK_MODE) values[idx++] = ev->stack_mode;
        if (req_mask != 0) {
            xcb_configure_window(conn_, ev->window, req_mask, values);
        }
        if (is_dock) {
            stacking_dirty_ = true;
            raise_docks();
        }
        return;
    }

    ClientWindow& cw = it->second;
    window_anims_.erase(ev->window);
    if (cw.fullscreen) {
        if (cw.frame != XCB_WINDOW_NONE) {
            send_configure_notify(cw);
        }
        if (stacking_dirty_ || docks_stacked_below_fs_ == XCB_WINDOW_NONE) {
            raise_docks();
        }
        return;
    }

    const uint16_t title_h = titlebar_height_for(cw);
    Rect next = cw.rect;
    if (ev->value_mask & XCB_CONFIG_WINDOW_X) next.x = ev->x;
    if (ev->value_mask & XCB_CONFIG_WINDOW_Y) {
        next.y = static_cast<int16_t>(
            std::clamp<int>(static_cast<int>(ev->y) - static_cast<int>(title_h), -32768, 32767));
    }
    if (ev->value_mask & XCB_CONFIG_WINDOW_WIDTH) next.width = ev->width;
    if (ev->value_mask & XCB_CONFIG_WINDOW_HEIGHT) {
        next.height = static_cast<uint16_t>(
            std::min<uint32_t>(65535u, static_cast<uint32_t>(ev->height) + title_h));
    }

    if (cw.maximized) {
        next = cw.rect;
    } else {
        clamp_rect_to_workarea(next, cw.is_floating);
    }
    cw.rect = next;
    configure_client_rect(ev->window, next, effective_border_width(cw));
    raise_docks();
}

void WindowManager::on_destroy_notify(const xcb_destroy_notify_event_t* ev) {
    unmanage_window(ev->window, true);
}

void WindowManager::on_unmap_notify(const xcb_unmap_notify_event_t* ev) {
    if (ev->from_configure) return;
    if (desktop_windows_.contains(ev->window) || widget_windows_.contains(ev->window)) {
        unmanage_window(ev->window, false);
        return;
    }
    if (docks_.contains(ev->window)) {
        unmanage_window(ev->window, false);
        return;
    }
    if (frame_to_client_.contains(ev->window)) return;
    auto it = clients_.find(ev->window);
    if (it == clients_.end()) return;
    const bool is_synthetic = (ev->response_type & 0x80) != 0;
    // Ignore real UnmapNotify emitted on root when reparenting an already-mapped
    // client from root into our frame during in-place WM restarts.
    if (!is_synthetic && ev->event != it->second.frame && it->second.frame != XCB_WINDOW_NONE) {
        return;
    }

    auto ig_it = ignore_unmap_.find(ev->window);
    if (ig_it != ignore_unmap_.end() && ig_it->second > 0) {
        --ig_it->second;
        if (ig_it->second == 0) {
            ignore_unmap_.erase(ig_it);
        }
        return;
    }
    unmanage_window(ev->window, false);
}

void WindowManager::on_enter_notify(const xcb_enter_notify_event_t* ev) {
    if (snap_picker_visible_ && ev->event == snap_picker_win_) {
        snap_picker_pointer_inside_ = true;
        snap_picker_leave_pending_ = false;
    }
    // Click-to-focus: pointer motion / virtual seat motion never steals keyboard focus
}

void WindowManager::on_leave_notify(const xcb_leave_notify_event_t* ev) {
    if (ev->event == snap_picker_win_) {
        snap_picker_pointer_inside_ = false;
        if (snap_picker_hover_zone_ != -1) {
            snap_picker_hover_zone_ = -1;
            if (snap_picker_visible_) {
                render_snap_picker();
                xcb_flush(conn_);
            }
        }
        if (snap_picker_visible_ && max_hover_win_ != snap_picker_target_) {
            snap_picker_leave_pending_ = true;
            snap_picker_leave_since_ = std::chrono::steady_clock::now();
        }
        return;
    }
    auto fit = frame_to_client_.find(ev->event);
    if (fit != frame_to_client_.end()) {
        const xcb_window_t cwin = fit->second;
        if (max_hover_win_ == cwin) {
            max_hover_win_ = XCB_WINDOW_NONE;
        }
        if (snap_picker_visible_ && snap_picker_target_ == cwin &&
            !snap_picker_pointer_inside_ && !snap_picker_leave_pending_) {
            snap_picker_leave_pending_ = true;
            snap_picker_leave_since_ = std::chrono::steady_clock::now();
        }
        auto cit = clients_.find(cwin);
        if (cit != clients_.end() && cit->second.hover_btn != 0) {
            cit->second.hover_btn = 0;
            draw_titlebar(cit->second);
        }
    }
}

void WindowManager::on_expose(const xcb_expose_event_t* ev) {
    if (ev->count > 0) return;
    if (alt_tab_active_ && ev->window == alt_tab_win_) {
        render_alt_tab();
        return;
    }
    if (snap_picker_visible_ && ev->window == snap_picker_win_) {
        render_snap_picker();
        return;
    }
    if (ev->window == desktop_overlay_win_ && desktop_overlay_mapped_) {
        render_desktop_overlay();
        return;
    }
    auto fit = frame_to_client_.find(ev->window);
    if (fit != frame_to_client_.end()) {
        auto cit = clients_.find(fit->second);
        if (cit != clients_.end()) {
            draw_titlebar(cit->second);
        }
    }
}

void WindowManager::on_button_press(const xcb_button_press_event_t* ev) {
    super_tap_pending_ = false;
    has_last_super_tap_ = false;
    const xcb_window_t ev_win = ev->event;

    if (snap_picker_visible_ && ev_win == snap_picker_win_) {
        if (ev->detail == XCB_BUTTON_INDEX_1) {
            const int zone = hit_test_snap_picker_zone(ev->event_x, ev->event_y);
            const xcb_window_t target = snap_picker_target_;
            hide_snap_picker();
            max_hover_win_ = XCB_WINDOW_NONE;
            if (zone >= 0 && target != XCB_WINDOW_NONE) {
                snap_window_to_zone(target, zone);
            }
        } else {
            hide_snap_picker();
            max_hover_win_ = XCB_WINDOW_NONE;
        }
        return;
    }
    if (snap_picker_visible_) {
        hide_snap_picker();
    }
    max_hover_win_ = XCB_WINDOW_NONE;

    if (ev_win == screen_->root) {
        const int hit_idx = hit_test_desktop_icon(ev->root_x, ev->root_y);
        if (ev->detail == XCB_BUTTON_INDEX_3) {
            if (hit_idx >= 0) {
                selected_desktop_icon_ = hit_idx;
                if (!selected_desktop_icons_.contains(hit_idx)) {
                    selected_desktop_icons_.clear();
                    selected_desktop_icons_.insert(hit_idx);
                }
                refresh_desktop_surface();
            } else if (!selected_desktop_icons_.empty() || selected_desktop_icon_ != -1) {
                selected_desktop_icons_.clear();
                selected_desktop_icon_ = -1;
                refresh_desktop_surface();
            }
            write_desktop_context_hint(ev->root_x, ev->root_y, hit_idx);
            send_panel_action(ipc::kPanelOpenContextMenu,
                              static_cast<uint32_t>(ev->root_x),
                              static_cast<uint32_t>(ev->root_y));
        } else if (ev->detail == XCB_BUTTON_INDEX_2 && hit_idx >= 0) {
            if (desktop_items_[hit_idx].kind == DesktopItemKind::PinnedApp) {
                toggle_desktop_icon(app_registry_, desktop_items_[hit_idx].app);
                reload_desktop_icons();
            }
        } else if (ev->detail == XCB_BUTTON_INDEX_1) {
            send_panel_action(ipc::kPanelDismissPopups);
            const bool ctrl_held = (ev->state & XCB_MOD_MASK_CONTROL) != 0;
            const bool shift_held = (ev->state & XCB_MOD_MASK_SHIFT) != 0;
            if (hit_idx >= 0) {
                const bool dbl = (last_desktop_click_idx_ == hit_idx &&
                                  (ev->time - last_desktop_click_time_) < 450);
                last_desktop_click_idx_ = hit_idx;
                last_desktop_click_time_ = ev->time;
                if (ctrl_held && !dbl) {
                    if (selected_desktop_icons_.contains(hit_idx)) {
                        selected_desktop_icons_.erase(hit_idx);
                    } else {
                        selected_desktop_icons_.insert(hit_idx);
                    }
                    selected_desktop_icon_ = selected_desktop_icons_.empty()
                                                 ? -1
                                                 : (selected_desktop_icons_.contains(hit_idx)
                                                        ? hit_idx
                                                        : *selected_desktop_icons_.begin());
                    refresh_desktop_surface();
                    return;
                }
                if (dbl) {
                    selected_desktop_icons_.clear();
                    selected_desktop_icons_.insert(hit_idx);
                    selected_desktop_icon_ = hit_idx;
                    refresh_desktop_surface();
                    last_desktop_click_idx_ = -1;
                    desktop_drag_pending_ = false;
                    desktop_drag_active_ = false;
                    desktop_drag_idx_ = -1;
                    desktop_drag_group_.clear();
                    if ((desktop_items_[hit_idx].kind == DesktopItemKind::PinnedApp ||
                         desktop_items_[hit_idx].kind == DesktopItemKind::DesktopEntry) &&
                        desktop_items_[hit_idx].app.id == "zorin-appearance.desktop") {
                        send_panel_action(ipc::kPanelOpenAppearance);
                    } else {
                        open_desktop_item(desktop_items_[hit_idx]);
                    }
                } else {
                    bool sel_changed = false;
                    if (!selected_desktop_icons_.contains(hit_idx)) {
                        selected_desktop_icons_.clear();
                        selected_desktop_icons_.insert(hit_idx);
                        selected_desktop_icon_ = hit_idx;
                        sel_changed = true;
                    } else if (selected_desktop_icon_ != hit_idx) {
                        selected_desktop_icon_ = hit_idx;
                    }
                    if (sel_changed) {
                        refresh_desktop_surface();
                    }
                    desktop_drag_group_.clear();
                    desktop_drag_group_.push_back(hit_idx);
                    for (int sidx : selected_desktop_icons_) {
                        if (sidx != hit_idx) desktop_drag_group_.push_back(sidx);
                    }
                    desktop_drag_pending_ = true;
                    desktop_drag_active_ = false;
                    desktop_drag_idx_ = hit_idx;
                    desktop_drag_start_x_ = ev->root_x;
                    desktop_drag_start_y_ = ev->root_y;
                    desktop_drag_cur_x_ = ev->root_x;
                    desktop_drag_cur_y_ = ev->root_y;
                    desktop_drag_hover_col_ = desktop_items_[hit_idx].grid_col;
                    desktop_drag_hover_row_ = desktop_items_[hit_idx].grid_row;
                    last_desktop_drag_draw_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(20);
                    auto gp_ck = xcb_grab_pointer(
                        conn_, 0, screen_->root,
                        XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
                        XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                        XCB_WINDOW_NONE, XCB_CURSOR_NONE, ev->time);
                    xcb_discard_reply(conn_, gp_ck.sequence);
                }
            } else {
                last_desktop_click_idx_ = -1;
                Rect cleared_bbox{};
                if (!ctrl_held && !shift_held && !selected_desktop_icons_.empty()) {
                    for (int sidx : selected_desktop_icons_) {
                        if (sidx >= 0 && static_cast<size_t>(sidx) < desktop_items_.size()) {
                            const auto& it = desktop_items_[sidx];
                            if (it.grid_col >= 0 && it.grid_row >= 0) {
                                const Rect cr = desktop_cell_rect(it.grid_col, it.grid_row);
                                cleared_bbox = union_rect_px(cleared_bbox, Rect{
                                    static_cast<int16_t>(cr.x - 2), static_cast<int16_t>(cr.y - 2),
                                    static_cast<uint16_t>(cr.width + 4), static_cast<uint16_t>(cr.height + 4)
                                });
                            }
                        }
                    }
                    selected_desktop_icons_.clear();
                    selected_desktop_icon_ = -1;
                }
                rubberband_base_selection_ = selected_desktop_icons_;
                desktop_rb_prev_sel_ = selected_desktop_icons_;
                desktop_dirty_prev_ = {};
                desktop_rubberband_pending_ = true;
                desktop_rubberband_active_ = false;
                rubberband_start_x_ = ev->root_x;
                rubberband_start_y_ = ev->root_y;
                rubberband_cur_x_ = ev->root_x;
                rubberband_cur_y_ = ev->root_y;
                last_desktop_drag_draw_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(20);
                auto gp_ck = xcb_grab_pointer(
                    conn_, 0, screen_->root,
                    XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
                    XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                    XCB_WINDOW_NONE, XCB_CURSOR_NONE, ev->time);
                xcb_discard_reply(conn_, gp_ck.sequence);
                if (cleared_bbox.width > 0 && cleared_bbox.height > 0) {
                    refresh_desktop_region(cleared_bbox.x, cleared_bbox.y,
                                           cleared_bbox.width, cleared_bbox.height);
                }
            }
        }
        return;
    }

    // Check if click landed on a window frame titlebar
    auto fit = frame_to_client_.find(ev_win);
    if (fit != frame_to_client_.end()) {
        if (!is_core_pointer_near(ev->root_x, ev->root_y)) {
            return;
        }
        const xcb_window_t cwin = fit->second;
        auto cit = clients_.find(cwin);
        if (cit == clients_.end()) return;
        ClientWindow& cw = cit->second;

        send_panel_action(ipc::kPanelDismissPopups);
        focus_window(cwin);
        raise_client(cwin);
        raise_docks();

        if (ev->detail == XCB_BUTTON_INDEX_1) {
            const int btn = hit_test_titlebar_button(cw, ev->event_x, ev->event_y);
            if (btn == 3) {
                close_window(cwin);
                return;
            }
            if (btn == 2) {
                toggle_maximize(cwin);
                return;
            }
            if (btn == 1) {
                minimize_window(cwin);
                return;
            }

            // Double-click titlebar toggles maximize
            if (last_title_click_win_ == cwin && (ev->time - last_title_click_time_) < 300) {
                last_title_click_win_ = XCB_WINDOW_NONE;
                toggle_maximize(cwin);
                return;
            }
            last_title_click_win_ = cwin;
            last_title_click_time_ = ev->time;

            if (!cw.fullscreen) {
                begin_window_move(cwin, ev->root_x, ev->root_y, ev->time);
            }
        }
        return;
    }

    auto it = clients_.find(ev_win);
    if (it == clients_.end()) {
        xcb_allow_events(conn_, XCB_ALLOW_REPLAY_POINTER, ev->time);
        return;
    }

    if (!is_core_pointer_near(ev->root_x, ev->root_y)) {
        xcb_allow_events(conn_, XCB_ALLOW_REPLAY_POINTER, ev->time);
        xi_allow_events(ev->time, kXiAllMasterDevices, kXiReplayDevice, ev_win);
        xcb_flush(conn_);
        return;
    }

    const uint16_t clean_state =
        ev->state & static_cast<uint16_t>(~(XCB_MOD_MASK_LOCK | numlock_mask_));

    if ((clean_state & XCB_MOD_MASK_4) &&
        (ev->detail == XCB_BUTTON_INDEX_1 || ev->detail == XCB_BUTTON_INDEX_3)) {
        if (it->second.fullscreen) {
            focus_window(ev_win);
            if (!(ev_win == raised_window_ && !stacking_dirty_)) {
                raise_client(ev_win);
                raise_docks();
            }
            xcb_allow_events(conn_, XCB_ALLOW_REPLAY_POINTER, ev->time);
            xcb_flush(conn_);
            return;
        }
        xcb_allow_events(conn_, XCB_ALLOW_ASYNC_POINTER, ev->time);
        xcb_flush(conn_);
        if (ev->detail == XCB_BUTTON_INDEX_1) {
            begin_window_move(ev_win, ev->root_x, ev->root_y, ev->time);
        } else {
            begin_window_resize(ev_win, ev->root_x, ev->root_y, 4, ev->time);
        }
        return;
    }

    focus_window(ev_win);
    if (!(ev_win == raised_window_ && it->second.fullscreen && !stacking_dirty_)) {
        raise_client(ev_win);
        raise_docks();
    }
    xcb_allow_events(conn_, XCB_ALLOW_REPLAY_POINTER, ev->time);
    xcb_flush(conn_);
}

void WindowManager::on_xi_button_press(const xcb_ge_generic_event_t* ge) {
    const auto* ev = reinterpret_cast<const XiDeviceEventXcb*>(ge);
    const xcb_window_t ev_win = ev->event;
    if (ev->deviceid != kCorePointerDeviceId) {
        xi_allow_events(ev->time, ev->deviceid, kXiReplayDevice, ev_win);
        xcb_flush(conn_);
        return;
    }
    super_tap_pending_ = false;
    has_last_super_tap_ = false;
    if (snap_picker_visible_ && ev_win != snap_picker_win_) {
        hide_snap_picker();
        max_hover_win_ = XCB_WINDOW_NONE;
    }
    auto it = clients_.find(ev_win);
    if (it != clients_.end()) {
        send_panel_action(ipc::kPanelDismissPopups);
        focus_window(ev_win);
        if (!(ev_win == raised_window_ && it->second.fullscreen && !stacking_dirty_)) {
            raise_client(ev_win);
            raise_docks();
        }
    }
    xi_allow_events(ev->time, ev->deviceid, kXiReplayDevice, ev_win);
    xcb_flush(conn_);
}

void WindowManager::on_motion_notify(const xcb_motion_notify_event_t* ev) {
    if (desktop_rubberband_pending_ || desktop_rubberband_active_) {
        if (!desktop_rubberband_active_ &&
            (std::abs(ev->root_x - rubberband_start_x_) >= 4 ||
             std::abs(ev->root_y - rubberband_start_y_) >= 4)) {
            desktop_rubberband_active_ = true;
            desktop_dirty_prev_ = {};
            desktop_rb_prev_sel_ = selected_desktop_icons_;
        }
        if (desktop_rubberband_active_) {
            rubberband_cur_x_ = ev->root_x;
            rubberband_cur_y_ = ev->root_y;
            const int rx0 = std::min(rubberband_start_x_, rubberband_cur_x_);
            const int ry0 = std::min(rubberband_start_y_, rubberband_cur_y_);
            const int rx1 = std::max(rubberband_start_x_, rubberband_cur_x_);
            const int ry1 = std::max(rubberband_start_y_, rubberband_cur_y_);
            selected_desktop_icons_ = rubberband_base_selection_;
            if (settings_.show_desktop_icons) {
                for (size_t i = 0; i < desktop_items_.size(); ++i) {
                    const auto& item = desktop_items_[i];
                    if (item.grid_col < 0 || item.grid_row < 0) continue;
                    const Rect cr = desktop_cell_rect(item.grid_col, item.grid_row);
                    if (cr.x < rx1 && cr.x + cr.width > rx0 &&
                        cr.y < ry1 && cr.y + cr.height > ry0) {
                        selected_desktop_icons_.insert(static_cast<int>(i));
                    }
                }
            }
            selected_desktop_icon_ =
                selected_desktop_icons_.empty() ? -1 : *selected_desktop_icons_.begin();
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_desktop_drag_draw_).count() >= 16) {
                last_desktop_drag_draw_ = now;
                const Rect cur_rb = desktop_rubberband_bbox();
                Rect dirty = union_rect_px(desktop_dirty_prev_, cur_rb);
                for (size_t i = 0; i < desktop_items_.size(); ++i) {
                    const int idx = static_cast<int>(i);
                    if (selected_desktop_icons_.contains(idx) != desktop_rb_prev_sel_.contains(idx)) {
                        const auto& item = desktop_items_[i];
                        if (item.grid_col >= 0 && item.grid_row >= 0) {
                            const Rect cr = desktop_cell_rect(item.grid_col, item.grid_row);
                            dirty = union_rect_px(dirty, Rect{
                                static_cast<int16_t>(cr.x - 2), static_cast<int16_t>(cr.y - 2),
                                static_cast<uint16_t>(cr.width + 4), static_cast<uint16_t>(cr.height + 4)
                            });
                        }
                    }
                }
                desktop_dirty_prev_ = cur_rb;
                desktop_rb_prev_sel_ = selected_desktop_icons_;
                if (dirty.width > 0 && dirty.height > 0) {
                    refresh_desktop_region(dirty.x, dirty.y, dirty.width, dirty.height);
                }
            }
        }
        return;
    }

    if (desktop_drag_pending_ || desktop_drag_active_) {
        if (!desktop_drag_active_ &&
            (std::abs(ev->root_x - desktop_drag_start_x_) >= 6 ||
             std::abs(ev->root_y - desktop_drag_start_y_) >= 6)) {
            desktop_drag_active_ = true;
            last_desktop_click_idx_ = -1;
            desktop_dirty_prev_ = {};
            const std::vector<int> active_grp =
                desktop_drag_group_.empty() ? std::vector<int>{desktop_drag_idx_} : desktop_drag_group_;
            for (int gidx : active_grp) {
                if (gidx >= 0 && static_cast<size_t>(gidx) < desktop_items_.size()) {
                    const auto& git = desktop_items_[gidx];
                    if (git.grid_col >= 0 && git.grid_row >= 0) {
                        const Rect cr = desktop_cell_rect(git.grid_col, git.grid_row);
                        desktop_dirty_prev_ = union_rect_px(desktop_dirty_prev_, Rect{
                            static_cast<int16_t>(cr.x - 2), static_cast<int16_t>(cr.y - 2),
                            static_cast<uint16_t>(cr.width + 4), static_cast<uint16_t>(cr.height + 4)
                        });
                    }
                }
            }
        }
        if (desktop_drag_active_) {
            desktop_drag_cur_x_ = ev->root_x;
            desktop_drag_cur_y_ = ev->root_y;
            const auto [hcol, hrow] = desktop_slot_at(ev->root_x, ev->root_y);
            desktop_drag_hover_col_ = hcol;
            desktop_drag_hover_row_ = hrow;
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_desktop_drag_draw_).count() >= 16) {
                last_desktop_drag_draw_ = now;
                const Rect cur_drag = desktop_drag_bbox();
                const Rect dirty = union_rect_px(desktop_dirty_prev_, cur_drag);
                desktop_dirty_prev_ = cur_drag;
                if (dirty.width > 0 && dirty.height > 0) {
                    refresh_desktop_region(dirty.x, dirty.y, dirty.width, dirty.height);
                }
            }
        }
        return;
    }

    if (drag_mode_ == DragMode::None) {
        if (snap_picker_visible_ && ev->event == snap_picker_win_) {
            snap_picker_pointer_inside_ = true;
            snap_picker_leave_pending_ = false;
            const int z = hit_test_snap_picker_zone(ev->event_x, ev->event_y);
            if (z != snap_picker_hover_zone_) {
                snap_picker_hover_zone_ = z;
                render_snap_picker();
                xcb_flush(conn_);
            }
            return;
        }
        auto fit = frame_to_client_.find(ev->event);
        if (fit != frame_to_client_.end()) {
            const xcb_window_t cwin = fit->second;
            auto cit = clients_.find(cwin);
            if (cit != clients_.end()) {
                const int next_btn = hit_test_titlebar_button(cit->second, ev->event_x, ev->event_y);
                if (next_btn != cit->second.hover_btn) {
                    cit->second.hover_btn = next_btn;
                    draw_titlebar(cit->second);
                }
                if (next_btn == 2 && !cit->second.fullscreen) {
                    if (max_hover_win_ != cwin) {
                        max_hover_win_ = cwin;
                        max_hover_since_ = std::chrono::steady_clock::now();
                    }
                    if (snap_picker_visible_ && snap_picker_target_ == cwin) {
                        snap_picker_leave_pending_ = false;
                    }
                } else {
                    if (max_hover_win_ == cwin) {
                        max_hover_win_ = XCB_WINDOW_NONE;
                    }
                    if (snap_picker_visible_ && snap_picker_target_ == cwin &&
                        !snap_picker_pointer_inside_ && !snap_picker_leave_pending_) {
                        snap_picker_leave_pending_ = true;
                        snap_picker_leave_since_ = std::chrono::steady_clock::now();
                    }
                }
            }
        }
        return;
    }

    auto it = clients_.find(drag_window_);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;

    const int dx = static_cast<int>(ev->root_x) - static_cast<int>(drag_start_root_x_);
    const int dy = static_cast<int>(ev->root_y) - static_cast<int>(drag_start_root_y_);

    Rect next = drag_start_rect_;
    if (drag_mode_ == DragMode::Move) {
        const Rect cur_wa = workarea_for_monitor(monitor_for_point(monitors_, ev->root_x, ev->root_y));
        drag_target_x_ = static_cast<float>(drag_start_rect_.x + dx);
        drag_target_y_ = static_cast<float>(std::max<int>(cur_wa.y, drag_start_rect_.y + dy));
        update_snap_preview(ev->root_x, ev->root_y);
        return;
    } else if (drag_mode_ == DragMode::Resize) {
        const Rect mon_wa = workarea_for_rect(drag_start_rect_);
        const uint16_t title_h = titlebar_height_for(cw);
        const int min_h = kMinClientHeight + title_h;

        int left = drag_start_rect_.x;
        int top = drag_start_rect_.y;
        int right = drag_start_rect_.x + drag_start_rect_.width;
        int bottom = drag_start_rect_.y + drag_start_rect_.height;

        const bool resize_left = (resize_dir_ == 0 || resize_dir_ == 6 || resize_dir_ == 7);
        const bool resize_right = (resize_dir_ == 2 || resize_dir_ == 3 || resize_dir_ == 4);
        const bool resize_top = (resize_dir_ == 0 || resize_dir_ == 1 || resize_dir_ == 2);
        const bool resize_bottom = (resize_dir_ == 4 || resize_dir_ == 5 || resize_dir_ == 6);

        const int bw = static_cast<int>(border_width());
        if (resize_right) {
            const int max_r = (mon_wa.x + mon_wa.width) - 2 * bw;
            right = std::clamp<int>(right + dx, left + kMinClientWidth, std::max(left + kMinClientWidth, max_r));
        }
        if (resize_left) {
            const int max_left = right - kMinClientWidth;
            const int min_left = std::min(static_cast<int>(mon_wa.x), max_left);
            left = std::clamp<int>(left + dx, min_left, max_left);
        }
        if (resize_bottom) {
            const int max_b = (mon_wa.y + mon_wa.height) - 2 * bw;
            bottom = std::clamp<int>(bottom + dy, top + min_h, std::max(top + min_h, max_b));
        }
        if (resize_top) {
            const int max_top = bottom - min_h;
            const int min_top = std::min(static_cast<int>(mon_wa.y), max_top);
            top = std::clamp<int>(top + dy, min_top, max_top);
        }

        next.x = static_cast<int16_t>(left);
        next.y = static_cast<int16_t>(top);
        next.width = static_cast<uint16_t>(std::max<int>(kMinClientWidth, right - left));
        next.height = static_cast<uint16_t>(std::max<int>(min_h, bottom - top));
        cw.rect = next;

        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_resize_apply_).count() >= 33) {
            last_resize_apply_ = now;
            const uint32_t frame_vals[] = {
                static_cast<uint32_t>(static_cast<int32_t>(next.x)),
                static_cast<uint32_t>(static_cast<int32_t>(next.y)),
                next.width,
                next.height
            };
            xcb_configure_window(conn_, cw.frame,
                                 XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                                     XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                                 frame_vals);
            const uint32_t client_vals[] = {
                next.width,
                static_cast<uint32_t>(std::max<int>(1, static_cast<int>(next.height) - title_h))
            };
            xcb_configure_window(conn_, cw.window,
                                 XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, client_vals);
            draw_titlebar(cw);
        }
        return;
    }
    cw.rect = next;
}

void WindowManager::on_button_release(const xcb_button_release_event_t* ev) {
    if (desktop_rubberband_pending_ || desktop_rubberband_active_) {
        xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
        const bool was_rb = desktop_rubberband_active_;
        const Rect rb_dirty = union_rect_px(desktop_dirty_prev_, desktop_rubberband_bbox());
        desktop_rubberband_pending_ = false;
        desktop_rubberband_active_ = false;
        rubberband_base_selection_.clear();
        desktop_rb_prev_sel_.clear();
        desktop_dirty_prev_ = {};
        if (was_rb) {
            if (rb_dirty.width > 0 && rb_dirty.height > 0) {
                refresh_desktop_region(rb_dirty.x, rb_dirty.y, rb_dirty.width, rb_dirty.height);
            } else {
                refresh_desktop_surface();
            }
        }
        return;
    }

    if (desktop_drag_pending_ || desktop_drag_active_) {
        xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
        const bool was_active = desktop_drag_active_;
        const int didx = desktop_drag_idx_;
        const std::vector<int> drag_group = std::move(desktop_drag_group_);
        desktop_drag_group_.clear();
        desktop_drag_pending_ = false;
        desktop_drag_active_ = false;
        desktop_drag_idx_ = -1;
        desktop_drag_hover_col_ = -1;
        desktop_drag_hover_row_ = -1;
        desktop_dirty_prev_ = {};

        if (was_active && didx >= 0 && static_cast<size_t>(didx) < desktop_items_.size()) {
            const auto [tcol, trow] = desktop_slot_at(ev->root_x, ev->root_y);
            if (drag_group.size() <= 1) {
                int occ_idx = -1;
                for (size_t j = 0; j < desktop_items_.size(); ++j) {
                    if (static_cast<int>(j) == didx) continue;
                    if (desktop_items_[j].grid_col == tcol && desktop_items_[j].grid_row == trow) {
                        occ_idx = static_cast<int>(j);
                        break;
                    }
                }
                if (occ_idx >= 0) {
                    desktop_items_[occ_idx].grid_col = desktop_items_[didx].grid_col;
                    desktop_items_[occ_idx].grid_row = desktop_items_[didx].grid_row;
                }
                desktop_items_[didx].grid_col = tcol;
                desktop_items_[didx].grid_row = trow;
            } else {
                int start_x = 0, start_y = 0, cell_w = 88, cell_h = 96, icon_sz = 44, max_rows = 1, max_cols = 1;
                desktop_icon_layout(start_x, start_y, cell_w, cell_h, icon_sz, max_rows, max_cols);
                const int dcol = tcol - desktop_items_[didx].grid_col;
                const int drow = trow - desktop_items_[didx].grid_row;
                std::set<std::pair<int, int>> occupied;
                std::unordered_set<int> moved_set(drag_group.begin(), drag_group.end());
                for (size_t j = 0; j < desktop_items_.size(); ++j) {
                    if (moved_set.contains(static_cast<int>(j))) continue;
                    if (desktop_items_[j].grid_col >= 0 && desktop_items_[j].grid_row >= 0) {
                        occupied.insert({desktop_items_[j].grid_col, desktop_items_[j].grid_row});
                    }
                }
                for (int gidx : drag_group) {
                    if (gidx < 0 || static_cast<size_t>(gidx) >= desktop_items_.size()) continue;
                    int nc = std::clamp(desktop_items_[gidx].grid_col + dcol, 0, max_cols - 1);
                    int nr = std::clamp(desktop_items_[gidx].grid_row + drow, 0, max_rows - 1);
                    if (occupied.contains({nc, nr})) {
                        bool found = false;
                        for (int dist = 1; dist < std::max(max_cols, max_rows) + 4 && !found; ++dist) {
                            for (int dc = -dist; dc <= dist && !found; ++dc) {
                                for (int dr = -dist; dr <= dist && !found; ++dr) {
                                    const int cc = std::clamp(nc + dc, 0, max_cols - 1);
                                    const int rr = std::clamp(nr + dr, 0, max_rows - 1);
                                    if (!occupied.contains({cc, rr})) {
                                        nc = cc;
                                        nr = rr;
                                        found = true;
                                    }
                                }
                            }
                        }
                    }
                    desktop_items_[gidx].grid_col = nc;
                    desktop_items_[gidx].grid_row = nr;
                    occupied.insert({nc, nr});
                }
            }
            save_desktop_positions(desktop_items_);
            refresh_desktop_surface();
        }
        return;
    }

    if (drag_mode_ != DragMode::None) {
        const xcb_window_t dwin = drag_window_;
        const DragMode dmode = drag_mode_;
        const SnapZone final_snap = snap_zone_;

        hide_snap_preview();
        xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
        drag_mode_ = DragMode::None;
        drag_window_ = XCB_WINDOW_NONE;

        if (dmode == DragMode::Move) {
            auto cit = clients_.find(dwin);
            if (cit != clients_.end()) {
                set_window_opacity(conn_, net_wm_opacity_atom_, cit->second.frame,
                                   cit->second.rule_opacity);
            }
            if (final_snap != SnapZone::None && cit != clients_.end()) {
                const Rect start_from = cit->second.rect;
                const Rect src_mon = monitor_for_rect(monitors_, start_from);
                const Rect dst_mon = monitor_for_point(monitors_, ev->root_x, ev->root_y);
                if (src_mon.x != dst_mon.x || src_mon.y != dst_mon.y ||
                    src_mon.width != dst_mon.width || src_mon.height != dst_mon.height) {
                    // Anchor target monitor before maximizing/snapping
                    cit->second.rect.x = static_cast<int16_t>(snap_mon_wa_.x + 24);
                    cit->second.rect.y = static_cast<int16_t>(snap_mon_wa_.y + 24);
                    if (cit->second.rect.width > snap_mon_wa_.width) {
                        cit->second.rect.width = std::max<uint16_t>(kMinClientWidth, snap_mon_wa_.width);
                    }
                    if (cit->second.rect.height > snap_mon_wa_.height) {
                        cit->second.rect.height = std::max<uint16_t>(kMinClientHeight, snap_mon_wa_.height);
                    }
                }
                if (final_snap == SnapZone::TopMaximize) {
                    set_maximized(dwin, true);
                } else if (final_snap == SnapZone::LeftHalf) {
                    snap_window(dwin, true);
                } else if (final_snap == SnapZone::RightHalf) {
                    snap_window(dwin, false);
                }
                if (auto ait = window_anims_.find(dwin); ait != window_anims_.end()) {
                    ait->second.from = start_from;
                }
            } else if (cit != clients_.end()) {
                Rect target_rect = cit->second.rect;
                target_rect.x = static_cast<int16_t>(std::lround(drag_target_x_));
                target_rect.y = static_cast<int16_t>(std::lround(drag_target_y_));
                if (std::fabs(drag_target_x_ - static_cast<float>(cit->second.rect.x)) > 0.6f ||
                    std::fabs(drag_target_y_ - static_cast<float>(cit->second.rect.y)) > 0.6f) {
                    start_window_animation(dwin, cit->second.rect, target_rect,
                                           effective_border_width(cit->second), 0.11f, true);
                } else {
                    const uint32_t xy[] = {
                        static_cast<uint32_t>(static_cast<int32_t>(target_rect.x)),
                        static_cast<uint32_t>(static_cast<int32_t>(target_rect.y))
                    };
                    xcb_configure_window(conn_, cit->second.frame,
                                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, xy);
                    cit->second.rect = target_rect;
                    send_configure_notify(cit->second);
                }
            }
        } else if (dmode == DragMode::Resize) {
            auto it = clients_.find(dwin);
            if (it != clients_.end() && !it->second.fullscreen) {
                configure_client_rect(dwin, it->second.rect, effective_border_width(it->second));
            }
        }
        raise_docks();
        update_occluded_monitors();
    }
}

void WindowManager::dispatch_shortcut(ShortcutAction action) {
    auto ungrab_then_panel = [&](uint32_t panel_act, uint32_t arg1 = 0) {
        super_tap_pending_ = false;
        super_keycode_ = 0;
        xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
        xcb_flush(conn_);
        send_panel_action(panel_act, arg1);
    };

    switch (action) {
    case ShortcutAction::Terminal:
        spawn_terminal();
        break;
    case ShortcutAction::RunDialog:
        ungrab_then_panel(ipc::kPanelToggleRunDialog);
        break;
    case ShortcutAction::AppMenu:
        ungrab_then_panel(ipc::kPanelToggleAppMenu);
        break;
    case ShortcutAction::AppsGrid:
        ungrab_then_panel(ipc::kPanelToggleGnomeAppGrid);
        break;
    case ShortcutAction::Settings:
        spawn_lunar_tool("lunar-settings");
        break;
    case ShortcutAction::GeminiLive:
        ungrab_then_panel(ipc::kPanelToggleGeminiLive, 1);
        break;
    case ShortcutAction::BackgroundApps:
        ungrab_then_panel(ipc::kPanelToggleBackgroundApps);
        break;
    case ShortcutAction::ScreenshotArea:
        super_tap_pending_ = false;
        super_keycode_ = 0;
        xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
        xcb_flush(conn_);
        spawn_lunar_tool("lunar-capture", "area");
        break;
    case ShortcutAction::RecordScreen:
        super_tap_pending_ = false;
        super_keycode_ = 0;
        xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
        xcb_flush(conn_);
        spawn_lunar_tool("lunar-capture", "record");
        break;
    case ShortcutAction::CloseWindow:
        if (focused_window_ != XCB_WINDOW_NONE) close_window(focused_window_);
        break;
    case ShortcutAction::CycleWindows:
        start_alt_tab(false);
        break;
    case ShortcutAction::CycleWindowsPrev:
        start_alt_tab(true);
        break;
    case ShortcutAction::Maximize:
        if (focused_window_ != XCB_WINDOW_NONE) set_maximized(focused_window_, true);
        break;
    case ShortcutAction::Restore:
        if (focused_window_ != XCB_WINDOW_NONE) set_maximized(focused_window_, false);
        break;
    case ShortcutAction::ToggleMaximize:
        if (focused_window_ != XCB_WINDOW_NONE) toggle_maximize(focused_window_);
        break;
    case ShortcutAction::Fullscreen:
        if (focused_window_ != XCB_WINDOW_NONE) toggle_fullscreen(focused_window_);
        break;
    case ShortcutAction::SnapLeft:
        if (focused_window_ != XCB_WINDOW_NONE) snap_window(focused_window_, true);
        break;
    case ShortcutAction::SnapRight:
        if (focused_window_ != XCB_WINDOW_NONE) snap_window(focused_window_, false);
        break;
    case ShortcutAction::Workspace1:
        if (num_desktops_ > 0) switch_desktop(0);
        break;
    case ShortcutAction::Workspace2:
        if (num_desktops_ > 1) switch_desktop(1);
        break;
    case ShortcutAction::Workspace3:
        if (num_desktops_ > 2) switch_desktop(2);
        break;
    case ShortcutAction::Workspace4:
        if (num_desktops_ > 3) switch_desktop(3);
        break;
    case ShortcutAction::Workspace5:
        if (num_desktops_ > 4) switch_desktop(4);
        break;
    case ShortcutAction::Workspace6:
        if (num_desktops_ > 5) switch_desktop(5);
        break;
    case ShortcutAction::Workspace7:
        if (num_desktops_ > 6) switch_desktop(6);
        break;
    case ShortcutAction::Workspace8:
        if (num_desktops_ > 7) switch_desktop(7);
        break;
    case ShortcutAction::Workspace9:
        if (num_desktops_ > 8) switch_desktop(8);
        break;
    case ShortcutAction::MoveWorkspace1:
        if (num_desktops_ > 0 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 0);
        }
        break;
    case ShortcutAction::MoveWorkspace2:
        if (num_desktops_ > 1 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 1);
        }
        break;
    case ShortcutAction::MoveWorkspace3:
        if (num_desktops_ > 2 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 2);
        }
        break;
    case ShortcutAction::MoveWorkspace4:
        if (num_desktops_ > 3 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 3);
        }
        break;
    case ShortcutAction::MoveWorkspace5:
        if (num_desktops_ > 4 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 4);
        }
        break;
    case ShortcutAction::MoveWorkspace6:
        if (num_desktops_ > 5 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 5);
        }
        break;
    case ShortcutAction::MoveWorkspace7:
        if (num_desktops_ > 6 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 6);
        }
        break;
    case ShortcutAction::MoveWorkspace8:
        if (num_desktops_ > 7 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 7);
        }
        break;
    case ShortcutAction::MoveWorkspace9:
        if (num_desktops_ > 8 && focused_window_ != XCB_WINDOW_NONE) {
            move_client_to_desktop(focused_window_, 8);
        }
        break;
    case ShortcutAction::WorkspacePrev:
        switch_desktop((current_desktop_ + num_desktops_ - 1) % num_desktops_);
        break;
    case ShortcutAction::WorkspaceNext:
        switch_desktop((current_desktop_ + 1) % num_desktops_);
        break;
    case ShortcutAction::LockScreen:
        super_tap_pending_ = false;
        super_keycode_ = 0;
        xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
        xcb_flush(conn_);
        spawn_lunar_tool("lunar-lock");
        break;
    case ShortcutAction::ClipboardHistory:
        super_tap_pending_ = false;
        super_keycode_ = 0;
        xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
        xcb_flush(conn_);
        spawn_lunar_tool("lunar-clip", "popup");
        break;
    case ShortcutAction::WorkspaceOverview:
        super_tap_pending_ = false;
        super_keycode_ = 0;
        xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
        xcb_flush(conn_);
        spawn_lunar_tool("lunar-overview");
        break;
    case ShortcutAction::VolUp:
        spawn_lunar_tool("lunar-osd-action", "vol-up");
        break;
    case ShortcutAction::VolDown:
        spawn_lunar_tool("lunar-osd-action", "vol-down");
        break;
    case ShortcutAction::VolMute:
        spawn_lunar_tool("lunar-osd-action", "vol-mute");
        break;
    case ShortcutAction::BriUp:
        spawn_lunar_tool("lunar-osd-action", "bri-up");
        break;
    case ShortcutAction::BriDown:
        spawn_lunar_tool("lunar-osd-action", "bri-down");
        break;
    case ShortcutAction::MediaPlay:
        spawn_lunar_tool("lunar-osd-action", "media-play");
        break;
    case ShortcutAction::MediaNext:
        spawn_lunar_tool("lunar-osd-action", "media-next");
        break;
    case ShortcutAction::MediaPrev:
        spawn_lunar_tool("lunar-osd-action", "media-prev");
        break;
    case ShortcutAction::ExitWm:
        std::cout << "lunar-wm: exit shortcut pressed, exiting cleanly\n";
        running_ = false;
        break;
    }
}

void WindowManager::on_key_press(const xcb_key_press_event_t* ev) {
    if (!keysyms_) return;
    xcb_keysym_t ks = xcb_key_symbols_get_keysym(keysyms_, ev->detail, 0);

    if (alt_tab_active_) {
        const xcb_keysym_t ks_shifted = xcb_key_symbols_get_keysym(keysyms_, ev->detail, 1);
        const bool shift = (ev->state & XCB_MOD_MASK_SHIFT) != 0;
        const xcb_keysym_t ks_norm =
            (ks >= XK_A && ks <= XK_Z) ? static_cast<xcb_keysym_t>(ks - XK_A + XK_a) : ks;
        if (ks == XK_Escape) {
            finish_alt_tab(false);
            return;
        }
        if (ks == XK_Return || ks == XK_KP_Enter || ks == XK_space) {
            finish_alt_tab(true);
            return;
        }
        if (ks == XK_Tab || ks_shifted == XK_ISO_Left_Tab || ks == XK_ISO_Left_Tab ||
            (alt_tab_keysym_ != 0 && ks_norm == alt_tab_keysym_)) {
            step_alt_tab(shift || ks == XK_ISO_Left_Tab);
            return;
        }
        if (ks == XK_Right || ks == XK_Down) {
            step_alt_tab(false);
            return;
        }
        if (ks == XK_Left || ks == XK_Up) {
            step_alt_tab(true);
            return;
        }
        if (ks == XK_Alt_L || ks == XK_Alt_R || ks == XK_Meta_L || ks == XK_Meta_R ||
            ks == XK_Super_L || ks == XK_Super_R || ks == XK_Control_L || ks == XK_Control_R ||
            ks == XK_Shift_L || ks == XK_Shift_R) {
            return;
        }
        if (!(ev->state & alt_tab_mod_mask_)) {
            finish_alt_tab(true);
        }
        return;
    }

    if (snap_picker_visible_ && ks == XK_Escape) {
        hide_snap_picker();
        max_hover_win_ = XCB_WINDOW_NONE;
        return;
    }

    if (ks == XK_Super_L || ks == XK_Super_R) {
        super_tap_pending_ = true;
        super_keycode_ = ev->detail;
        return;
    }

    if (super_keycode_ != 0 && !(ev->state & XCB_MOD_MASK_4)) {
        super_keycode_ = 0;
    }
    const bool super_held = (super_keycode_ != 0);
    super_tap_pending_ = false;
    has_last_super_tap_ = false;

    uint16_t mods = ev->state &
        (XCB_MOD_MASK_SHIFT | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_4);
    if (super_held) mods |= XCB_MOD_MASK_4;

    auto normalize_ks = [](xcb_keysym_t sym) -> xcb_keysym_t {
        if (sym >= XK_A && sym <= XK_Z) {
            return static_cast<xcb_keysym_t>(sym - XK_A + XK_a);
        }
        if (sym == XK_ISO_Left_Tab) {
            return XK_Tab;
        }
        return sym;
    };

    std::array<xcb_keysym_t, 4> col_syms{};
    for (int col = 0; col < 4; ++col) {
        col_syms[col] = normalize_ks(xcb_key_symbols_get_keysym(keysyms_, ev->detail, col));
    }

    for (const auto& b : key_bindings_) {
        if (b.mods != mods) continue;
        for (xcb_keysym_t sym : col_syms) {
            if (sym != XCB_NO_SYMBOL && sym == b.keysym) {
                dispatch_shortcut(b.action);
                return;
            }
        }
    }
}

void WindowManager::on_key_release(const xcb_key_release_event_t* ev) {
    if (!keysyms_) return;
    const xcb_keysym_t ks = xcb_key_symbols_get_keysym(keysyms_, ev->detail, 0);
    if (alt_tab_active_) {
        uint16_t released_mod = 0;
        if (ks == XK_Alt_L || ks == XK_Alt_R || ks == XK_Meta_L || ks == XK_Meta_R) {
            released_mod = XCB_MOD_MASK_1;
        } else if (ks == XK_Super_L || ks == XK_Super_R) {
            released_mod = XCB_MOD_MASK_4;
        } else if (ks == XK_Control_L || ks == XK_Control_R) {
            released_mod = XCB_MOD_MASK_CONTROL;
        } else if (ks == XK_Shift_L || ks == XK_Shift_R) {
            released_mod = XCB_MOD_MASK_SHIFT;
        }
        if ((released_mod & alt_tab_mod_mask_) != 0) {
            finish_alt_tab(true);
            return;
        }
    }
    if (ks == XK_Super_L || ks == XK_Super_R || ev->detail == super_keycode_) {
        const bool was_tap = super_tap_pending_;
        super_tap_pending_ = false;
        super_keycode_ = 0;
        if (was_tap) {
            if (settings_.super_opens_fullscreen_grid) {
                has_last_super_tap_ = false;
                send_panel_action(ipc::kPanelToggleGnomeAppGrid);
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            const auto elapsed_ms = has_last_super_tap_
                ? std::chrono::duration_cast<std::chrono::milliseconds>(now - last_super_tap_time_).count()
                : 999999;
            if (has_last_super_tap_ && elapsed_ms <= 450) {
                has_last_super_tap_ = false;
                send_panel_action(ipc::kPanelOpenGnomeAppGrid);
            } else {
                last_super_tap_time_ = now;
                has_last_super_tap_ = true;
                send_panel_action(ipc::kPanelToggleAppMenu, 1);
            }
        }
    }
}

void WindowManager::on_property_notify(const xcb_property_notify_event_t* ev) {
    if (ev->window == screen_->root &&
        ((lunar_popup_open_atom_ != XCB_ATOM_NONE && ev->atom == lunar_popup_open_atom_) ||
         (lunar_popup_win_atom_ != XCB_ATOM_NONE && ev->atom == lunar_popup_win_atom_))) {
        const uint32_t popup_mode = read_root_cardinal_u32(lunar_popup_open_atom_);
        const bool next_open = (popup_mode != 0);
        const bool next_fs = (popup_mode == 2);
        const xcb_window_t next_win = read_root_window_prop(lunar_popup_win_atom_);
        if (next_open != panel_popup_open_ || next_fs != panel_popup_fullscreen_ ||
            next_win != panel_popup_win_) {
            panel_popup_open_ = next_open;
            panel_popup_fullscreen_ = next_fs;
            panel_popup_win_ = next_win;
            stacking_dirty_ = true;
            raise_docks();
            xcb_flush(conn_);
        }
        return;
    }
    if (!ewmh_initialized_) return;
    if (ev->atom == ewmh_._NET_WM_STRUT_PARTIAL || ev->atom == ewmh_._NET_WM_STRUT ||
        ev->atom == ewmh_._NET_WM_WINDOW_TYPE) {
        if (!clients_.contains(ev->window) &&
            (docks_.contains(ev->window) || is_dock_window(ev->window))) {
            Strut s{};
            read_window_strut(ev->window, s);
            docks_[ev->window] = s;
            recompute_workarea();
        }
        return;
    }

    if (ev->atom == ewmh_._NET_WM_NAME || ev->atom == XCB_ATOM_WM_NAME) {
        auto it = clients_.find(ev->window);
        if (it != clients_.end()) {
            it->second.title = read_window_title(ev->window);
            draw_titlebar(it->second);
        }
        return;
    }

    if (ev->atom == XCB_ATOM_WM_TRANSIENT_FOR || ev->atom == XCB_ATOM_WM_HINTS ||
        ev->atom == wm_protocols_atom_ || ev->atom == ewmh_._NET_WM_WINDOW_TYPE) {
        auto it = clients_.find(ev->window);
        if (it != clients_.end()) {
            const bool prev_floating = it->second.is_floating;
            refresh_client_hints(ev->window, it->second);
            if (it->second.is_floating != prev_floating) {
                stacking_dirty_ = true;
            }
            update_wm_state_property(ev->window, it->second);
        }
    }
}

void WindowManager::on_client_message(const xcb_client_message_event_t* ev) {
    if (!ewmh_initialized_) return;

    if (ev->type == ewmh_._NET_ACTIVE_WINDOW) {
        if (ev->data.data32[1] != XCB_CURRENT_TIME) {
            last_event_time_ = ev->data.data32[1];
        }
        if (clients_.contains(ev->window)) {
            restore_window(ev->window);
            focus_window(ev->window, true);
            xcb_flush(conn_);
        } else if (widget_windows_.contains(ev->window)) {
            set_user_input_focus(ev->window);
            xcb_flush(conn_);
        }
    } else if ((wm_protocols_atom_ != XCB_ATOM_NONE && ev->type == wm_protocols_atom_ &&
                wm_take_focus_atom_ != XCB_ATOM_NONE &&
                static_cast<xcb_atom_t>(ev->data.data32[0]) == wm_take_focus_atom_) ||
               (wm_take_focus_atom_ != XCB_ATOM_NONE && ev->type == wm_take_focus_atom_)) {
        if (ev->data.data32[1] != XCB_CURRENT_TIME) {
            last_event_time_ = ev->data.data32[1];
        }
        auto it = clients_.find(ev->window);
        if (it != clients_.end()) {
            if (it->second.minimized || !client_on_desktop(it->second, current_desktop_)) {
                restore_window(ev->window);
            } else {
                focus_window(ev->window, true);
                raise_client(ev->window);
                raise_docks();
            }
            xcb_flush(conn_);
        }
    } else if (ev->type == ewmh_._NET_CLOSE_WINDOW) {
        if (clients_.contains(ev->window)) {
            close_window(ev->window);
        }
    } else if (ev->type == ewmh_._NET_CURRENT_DESKTOP) {
        switch_desktop(ev->data.data32[0]);
    } else if (ev->type == ewmh_._NET_NUMBER_OF_DESKTOPS) {
        const uint32_t req = ev->data.data32[0];
        if (req >= 1) {
            set_num_desktops(std::clamp<uint32_t>(req, 1u, 100u));
            save_lunar_settings(settings_);
        }
    } else if (ev->type == ewmh_._NET_WM_DESKTOP && clients_.contains(ev->window)) {
        move_client_to_desktop(ev->window, ev->data.data32[0], false);
    } else if (ev->type == wm_change_state_atom_ && clients_.contains(ev->window)) {
        if (ev->data.data32[0] == 3 /*IconicState*/) {
            minimize_window(ev->window);
        }
    } else if (ev->type == lunar_wm_action_atom_) {
        if (ev->data.data32[0] == ipc::kWmExit) {
            std::cout << "lunar-wm: exit requested via panel action\n";
            running_ = 0;
        } else if (ev->data.data32[0] == ipc::kWmRestart) {
            std::cout << "lunar-wm: restart requested via panel action\n";
            request_restart();
        } else if (ev->data.data32[0] == ipc::kWmReloadWallpaper) {
            if (!desktop_windows_.empty()) {
                sync_desktop_overlay();
                xcb_flush(conn_);
            } else {
                apply_wallpaper(true);
            }
        } else if (ev->data.data32[0] == ipc::kWmReloadDesktopIcons) {
            reload_desktop_icons();
        } else if (ev->data.data32[0] == ipc::kWmReloadSettings) {
            reload_settings();
        } else if (ev->data.data32[0] == ipc::kWmToggleMinimize) {
            const xcb_window_t target = ev->data.data32[1];
            auto it = clients_.find(target);
            if (it != clients_.end()) {
                if (it->second.minimized) {
                    restore_window(target);
                } else {
                    minimize_window(target);
                }
            }
        } else if (ev->data.data32[0] == ipc::kWmSnapLayout) {
            xcb_window_t target = ev->data.data32[1];
            if (target == XCB_WINDOW_NONE) {
                target = focused_window_;
            }
            const int zone_id = static_cast<int>(ev->data.data32[2]);
            if (target != XCB_WINDOW_NONE && clients_.contains(target)) {
                snap_window_to_zone(target, zone_id);
            }
        }
    } else if (lunar_user_kbd_atom_ != XCB_ATOM_NONE &&
               ev->type == lunar_user_kbd_atom_) {
        const uint32_t v = ev->data.data32[0];
        const uint32_t p = ev->data.data32[1];
        const xcb_cursor_t invis_cur = static_cast<xcb_cursor_t>(ev->data.data32[2]);
        user_kbd_device_id_ = (v > 3 && v <= 0xFFFFu) ? static_cast<uint16_t>(v) : 0;
        if (user_kbd_device_id_ == 0) {
            if (user_ptr_device_id_ > kCorePointerDeviceId) {
                mpx_invis_cursors_.erase(user_ptr_device_id_);
                user_ptr_device_id_ = 0;
            }
        } else {
            if (p > kCorePointerDeviceId && p <= 0xFFFFu && invis_cur != XCB_NONE) {
                const uint16_t next_ptr = static_cast<uint16_t>(p);
                if (user_ptr_device_id_ > kCorePointerDeviceId && user_ptr_device_id_ != next_ptr) {
                    mpx_invis_cursors_.erase(user_ptr_device_id_);
                }
                user_ptr_device_id_ = next_ptr;
                mpx_invis_cursors_[user_ptr_device_id_] = invis_cur;
                hide_mpx_cursors_all();
            }
            const xcb_window_t fwin =
                (focused_window_ != XCB_WINDOW_NONE && clients_.contains(focused_window_))
                    ? focused_window_
                    : screen_->root;
            xi_set_focus(fwin, user_kbd_device_id_);
        }
    } else if (lunar_bg_input_atom_ != XCB_ATOM_NONE &&
               ev->type == lunar_bg_input_atom_ && clients_.contains(ev->window)) {
        const xcb_window_t target = ev->window;
        ClientWindow& cw = clients_[target];
        const bool enable = (ev->data.data32[0] != 0);
        const uint16_t seat_ptr = static_cast<uint16_t>(ev->data.data32[1] & 0xFFFFu);
        const uint16_t seat_kbd = static_cast<uint16_t>(ev->data.data32[2] & 0xFFFFu);
        const xcb_window_t key_wid = static_cast<xcb_window_t>(ev->data.data32[3]);
        const xcb_cursor_t invis_cur = static_cast<xcb_cursor_t>(ev->data.data32[4]);
        if (enable) {
            cw.bg_input_active = true;
            if (seat_ptr > kCorePointerDeviceId) {
                cw.bg_seat_ptr = seat_ptr;
            }
            if (seat_kbd > 3) {
                cw.bg_seat_kbd = seat_kbd;
            }
            if (key_wid != XCB_WINDOW_NONE) {
                cw.bg_key_wid = key_wid;
            }
            if (cw.bg_seat_ptr > kCorePointerDeviceId && invis_cur != XCB_NONE) {
                mpx_invis_cursors_[cw.bg_seat_ptr] = invis_cur;
                hide_mpx_cursors_all();
            }
            if (target != focused_window_ && cw.bg_seat_ptr > kCorePointerDeviceId) {
                xi_set_client_pointer(target, cw.bg_seat_ptr);
                if (cw.bg_key_wid != XCB_WINDOW_NONE && cw.bg_key_wid != target) {
                    xi_set_client_pointer(cw.bg_key_wid, cw.bg_seat_ptr);
                }
            }
            if ((cw.minimized || !client_on_desktop(cw, current_desktop_)) && !cw.parked_offscreen) {
                park_client_offscreen(target, cw);
                set_icccm_wm_state(target, 1 /*NormalState*/);
            }
            update_wm_state_property(target, cw);
        } else {
            const uint16_t old_ptr = cw.bg_seat_ptr;
            cw.bg_input_active = false;
            cw.bg_seat_ptr = 0;
            cw.bg_seat_kbd = 0;
            cw.bg_key_wid = XCB_WINDOW_NONE;
            if (old_ptr > kCorePointerDeviceId) {
                bool still_used = false;
                for (const auto& [cid, other] : clients_) {
                    if (other.bg_input_active && other.bg_seat_ptr == old_ptr) {
                        still_used = true;
                        break;
                    }
                }
                if (!still_used) {
                    mpx_invis_cursors_.erase(old_ptr);
                }
            }
            xi_set_client_pointer(target, kCorePointerDeviceId);
            if (lunar_bg_focus_gen_atom_ != XCB_ATOM_NONE) {
                xcb_delete_property(conn_, target, lunar_bg_focus_gen_atom_);
            }
            if (cw.parked_offscreen) {
                unpark_client_onscreen(target, cw);
                if (cw.minimized) {
                    ++ignore_unmap_[target];
                    xcb_unmap_window(conn_, target);
                    set_icccm_wm_state(target, 3 /*IconicState*/);
                }
                if (cw.minimized || !client_on_desktop(cw, current_desktop_)) {
                    xcb_unmap_window(conn_, cw.frame);
                    cw.mapped = false;
                }
            }
            update_wm_state_property(target, cw);
        }
        xcb_flush(conn_);
    } else if (ev->type == ewmh_._NET_WM_STATE && clients_.contains(ev->window)) {
        const uint32_t action = ev->data.data32[0];
        const std::array<xcb_atom_t, 2> props = {ev->data.data32[1], ev->data.data32[2]};
        auto has_prop = [&](xcb_atom_t a) -> bool {
            return a != XCB_ATOM_NONE && (props[0] == a || props[1] == a);
        };
        auto apply_toggle = [&](bool cur) -> bool {
            return (action == 1) ? true : ((action == 0) ? false : !cur);
        };

        if (has_prop(ewmh_._NET_WM_STATE_FULLSCREEN)) {
            set_fullscreen(ev->window, apply_toggle(clients_[ev->window].fullscreen));
        }
        if (has_prop(ewmh_._NET_WM_STATE_MAXIMIZED_HORZ) ||
            has_prop(ewmh_._NET_WM_STATE_MAXIMIZED_VERT)) {
            const bool want_max = apply_toggle(clients_[ev->window].maximized);
            if (want_max != clients_[ev->window].maximized) {
                set_maximized(ev->window, want_max);
            }
        }
        if (has_prop(ewmh_._NET_WM_STATE_HIDDEN)) {
            if (apply_toggle(clients_[ev->window].minimized)) {
                minimize_window(ev->window);
            } else {
                restore_window(ev->window);
            }
        }
        if (clients_.contains(ev->window)) {
            ClientWindow& cw = clients_[ev->window];
            bool dirty_prop = false;
            if (has_prop(ewmh_._NET_WM_STATE_MODAL)) {
                const bool next = apply_toggle(cw.modal);
                if (next != cw.modal) {
                    cw.modal = next;
                    if (next) cw.is_floating = true;
                    dirty_prop = true;
                }
            }
            if (has_prop(ewmh_._NET_WM_STATE_ABOVE)) {
                const bool next = apply_toggle(cw.above);
                if (next != cw.above) {
                    cw.above = next;
                    dirty_prop = true;
                    stacking_dirty_ = true;
                    if (next && cw.mapped && client_on_desktop(cw, current_desktop_)) {
                        raise_client(ev->window);
                    }
                }
            }
            if (has_prop(ewmh_._NET_WM_STATE_SKIP_TASKBAR)) {
                const bool next = apply_toggle(cw.skip_taskbar);
                if (next != cw.skip_taskbar) {
                    cw.skip_taskbar = next;
                    dirty_prop = true;
                }
            }
            if (has_prop(ewmh_._NET_WM_STATE_SKIP_PAGER)) {
                const bool next = apply_toggle(cw.skip_pager);
                if (next != cw.skip_pager) {
                    cw.skip_pager = next;
                    dirty_prop = true;
                }
            }
            if (has_prop(ewmh_._NET_WM_STATE_DEMANDS_ATTENTION)) {
                const bool next = apply_toggle(cw.demands_attention);
                if (next != cw.demands_attention) {
                    cw.demands_attention = next;
                    dirty_prop = true;
                }
            }
            if (has_prop(ewmh_._NET_WM_STATE_STICKY)) {
                const bool cur_sticky = (cw.desktop == kStickyDesktop);
                const bool next_sticky = apply_toggle(cur_sticky);
                if (next_sticky != cur_sticky) {
                    move_client_to_desktop(ev->window, next_sticky ? kStickyDesktop : current_desktop_, false);
                }
            }
            if (dirty_prop) {
                update_wm_state_property(ev->window, cw);
                raise_docks();
                xcb_flush(conn_);
            }
        }
    } else if (ev->type == ewmh_._NET_MOVERESIZE_WINDOW && clients_.contains(ev->window)) {
        ClientWindow& cw = clients_[ev->window];
        if (!cw.fullscreen && !cw.maximized) {
            const uint32_t flags = ev->data.data32[0];
            const uint16_t title_h = titlebar_height_for(cw);
            Rect next = cw.rect;
            if (flags & (1u << 8)) {
                next.x = static_cast<int16_t>(ev->data.data32[1]);
            }
            if (flags & (1u << 9)) {
                next.y = static_cast<int16_t>(std::clamp<int>(
                    static_cast<int32_t>(ev->data.data32[2]) - static_cast<int>(title_h),
                    -32768, 32767));
            }
            if (flags & (1u << 10)) {
                next.width = static_cast<uint16_t>(std::clamp<uint32_t>(ev->data.data32[3], 1u, 65535u));
            }
            if (flags & (1u << 11)) {
                next.height = static_cast<uint16_t>(std::min<uint32_t>(
                    65535u, std::max<uint32_t>(1u, ev->data.data32[4]) + title_h));
            }
            clamp_rect_to_workarea(next, cw.is_floating);
            window_anims_.erase(ev->window);
            configure_client_rect(ev->window, next, effective_border_width(cw));
            raise_docks();
            xcb_flush(conn_);
        }
    } else if (ev->type == ewmh_._NET_WM_MOVERESIZE && clients_.contains(ev->window)) {
        const int16_t root_x = static_cast<int16_t>(ev->data.data32[0]);
        const int16_t root_y = static_cast<int16_t>(ev->data.data32[1]);
        const uint32_t direction = ev->data.data32[2];
        if (direction == 11) {
            // _NET_WM_MOVERESIZE_CANCEL
            hide_snap_preview();
            if (drag_mode_ != DragMode::None) {
                if (drag_window_ != XCB_WINDOW_NONE) {
                    auto dit = clients_.find(drag_window_);
                    if (dit != clients_.end() && dit->second.frame != XCB_WINDOW_NONE) {
                        set_window_opacity(conn_, net_wm_opacity_atom_, dit->second.frame,
                                           dit->second.rule_opacity);
                    }
                }
                xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
                drag_mode_ = DragMode::None;
                drag_window_ = XCB_WINDOW_NONE;
            }
        } else if (direction == 8 || direction == 10) {
            // _NET_WM_MOVERESIZE_MOVE / _NET_WM_MOVERESIZE_MOVE_KEYBOARD
            begin_window_move(ev->window, root_x, root_y, XCB_CURRENT_TIME);
        } else if (direction <= 7) {
            begin_window_resize(ev->window, root_x, root_y, static_cast<int>(direction),
                                XCB_CURRENT_TIME);
        }
    }
}

void WindowManager::on_configure_notify(const xcb_configure_notify_event_t* ev) {
    if (ev->window == screen_->root && ev->width > 0 && ev->height > 0 &&
        (ev->width != screen_width_ || ev->height != screen_height_)) {
        screen_width_ = ev->width;
        screen_height_ = ev->height;
        monitors_ = query_monitors(conn_, screen_);
        assign_desktop_item_grid_slots();
        apply_wallpaper();
        recompute_workarea();
    }
}

void WindowManager::on_randr_screen_change() {
    auto gcookie = xcb_get_geometry(conn_, screen_->root);
    UniqueMalloc<xcb_get_geometry_reply_t> greply(xcb_get_geometry_reply(conn_, gcookie, nullptr));
    if (greply && greply->width > 0 && greply->height > 0) {
        screen_width_ = greply->width;
        screen_height_ = greply->height;
    } else {
        auto info_cookie = xcb_randr_get_screen_info(conn_, screen_->root);
        UniqueMalloc<xcb_randr_get_screen_info_reply_t> info(
            xcb_randr_get_screen_info_reply(conn_, info_cookie, nullptr));
        if (info) {
            xcb_randr_screen_size_t* sizes = xcb_randr_get_screen_info_sizes(info.get());
            const int num_sizes = xcb_randr_get_screen_info_sizes_length(info.get());
            if (info->sizeID < num_sizes) {
                screen_width_ = sizes[info->sizeID].width;
                screen_height_ = sizes[info->sizeID].height;
            }
        }
    }
    wp_fade_.active = false;
    wp_fade_.stepped = false;
    monitors_ = query_monitors(conn_, screen_);
    last_occluded_mask_ = UINT32_MAX;
    assign_desktop_item_grid_slots();
    apply_wallpaper();
    recompute_workarea();
    if (!desktop_windows_.empty()) {
        sync_desktop_overlay();
    }
    // Re-clamp windows that may have been stranded offscreen after unplugging or shrinking a monitor
    for (auto& [win, cw] : clients_) {
        if (cw.minimized || cw.parked_offscreen) continue;
        Rect target = cw.rect;
        if (cw.fullscreen) {
            target = monitor_for_rect(monitors_, cw.rect);
        } else if (cw.maximized) {
            target = workarea_for_rect(cw.rect);
        } else {
            clamp_rect_to_workarea(target);
        }
        if (target.x != cw.rect.x || target.y != cw.rect.y ||
            target.width != cw.rect.width || target.height != cw.rect.height) {
            window_anims_.erase(win);
            configure_client_rect(win, target);
        }
    }
    update_occluded_monitors();
    xcb_flush(conn_);
}

void WindowManager::start_window_animation(xcb_window_t win, const Rect& from, const Rect& to,
                                           uint16_t end_border, float duration_sec, bool pos_only) {
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    if (!settings_.window_animations ||
        (from.x == to.x && from.y == to.y && from.width == to.width && from.height == to.height)) {
        window_anims_.erase(win);
        configure_client_rect(win, to, end_border);
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    WindowAnim anim;
    anim.from = from;
    anim.to = to;
    anim.end_border = end_border;
    anim.start_time = now;
    anim.last_step_time = now - std::chrono::milliseconds(30);
    anim.duration_sec = std::max(0.05f, duration_sec);
    anim.pos_only = pos_only && (from.width == to.width && from.height == to.height);
    window_anims_[win] = anim;
}

bool WindowManager::has_active_animations() const noexcept {
    if (drag_mode_ == DragMode::Move &&
        (std::fabs(drag_target_x_ - drag_cur_x_) > 0.35f ||
         std::fabs(drag_target_y_ - drag_cur_y_) > 0.35f)) {
        return true;
    }
    return !window_anims_.empty() || snap_anim_.active || wp_fade_.active;
}

bool WindowManager::step_animations(float dt) {
    bool any_dirty = false;
    const auto now = std::chrono::steady_clock::now();

    // 1. Non-blocking root wallpaper crossfade
    if (wp_fade_.active) {
        const float elapsed = std::chrono::duration<float>(now - wp_fade_.start_time).count();
        const float t = std::clamp(elapsed / std::max(0.05f, wp_fade_.duration_sec), 0.0f, 1.0f);
        const int step_ms =
            (static_cast<uint32_t>(screen_width_) * screen_height_ > 2500000u) ? 32 : 20;
        if (t >= 1.0f) {
            wp_fade_.active = false;
            wp_fade_.stepped = false;
            finalize_root_wallpaper(wp_fade_.target_img);
            wp_fade_.start_pixels.clear();
            wp_fade_.start_pixels.shrink_to_fit();
            wp_fade_.blend_pixels.clear();
            wp_fade_.blend_pixels.shrink_to_fit();
            wp_fade_.target_img.pixels.clear();
            wp_fade_.target_img.pixels.shrink_to_fit();
            trim_heap_pages();
            any_dirty = true;
        } else if (std::chrono::duration_cast<std::chrono::milliseconds>(
                       now - wp_fade_.last_step_time).count() >= step_ms) {
            wp_fade_.last_step_time = now;
            const float e = t * t * (3.0f - 2.0f * t);
            const uint32_t a_w = static_cast<uint32_t>(std::lround(e * 256.0f));
            const uint32_t inv_w = 256u - a_w;
            const size_t n = std::min(wp_fade_.start_pixels.size(), wp_fade_.target_img.pixels.size());
            if (wp_fade_.blend_pixels.size() != n) wp_fade_.blend_pixels.resize(n);
            const uint32_t* s0 = wp_fade_.start_pixels.data();
            const uint32_t* s1 = wp_fade_.target_img.pixels.data();
            uint32_t* dst = wp_fade_.blend_pixels.data();
            for (size_t i = 0; i < n; ++i) {
                const uint32_t p0 = s0[i];
                const uint32_t p1 = s1[i];
                const uint32_t rb =
                    (((p0 & 0x00FF00FFu) * inv_w + (p1 & 0x00FF00FFu) * a_w) >> 8) & 0x00FF00FFu;
                const uint32_t g =
                    (((p0 & 0x0000FF00u) * inv_w + (p1 & 0x0000FF00u) * a_w) >> 8) & 0x0000FF00u;
                dst[i] = rb | g;
            }
            publish_root_pixels(wp_fade_.blend_pixels);
            wp_fade_.stepped = true;
            any_dirty = true;
        }
    }

    // 2. Smooth exponential drag tracking during window move (60 Hz paced)
    if (drag_mode_ == DragMode::Move && drag_window_ != XCB_WINDOW_NONE) {
        auto it = clients_.find(drag_window_);
        if (it != clients_.end()) {
            const float dx = drag_target_x_ - drag_cur_x_;
            const float dy = drag_target_y_ - drag_cur_y_;
            if (std::fabs(dx) > 0.35f || std::fabs(dy) > 0.35f) {
                const float k = 1.0f - std::exp(-34.0f * dt);
                drag_cur_x_ += dx * k;
                drag_cur_y_ += dy * k;
                const bool settled_x = std::fabs(drag_target_x_ - drag_cur_x_) <= 0.8f;
                const bool settled_y = std::fabs(drag_target_y_ - drag_cur_y_) <= 0.8f;
                if (settled_x) drag_cur_x_ = drag_target_x_;
                if (settled_y) drag_cur_y_ = drag_target_y_;
                const bool settled = settled_x && settled_y;
                if (settled ||
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - last_move_apply_).count() >= 15) {
                    const int16_t ix = static_cast<int16_t>(std::lround(drag_cur_x_));
                    const int16_t iy = static_cast<int16_t>(std::lround(drag_cur_y_));
                    if (ix != drag_last_sent_x_ || iy != drag_last_sent_y_) {
                        last_move_apply_ = now;
                        drag_last_sent_x_ = ix;
                        drag_last_sent_y_ = iy;
                        const uint32_t vals[] = {
                            static_cast<uint32_t>(static_cast<int32_t>(ix)),
                            static_cast<uint32_t>(static_cast<int32_t>(iy))
                        };
                        xcb_configure_window(conn_, it->second.frame,
                                             XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, vals);
                        it->second.rect.x = ix;
                        it->second.rect.y = iy;
                        any_dirty = true;
                    }
                }
            }
        }
    }

    // 3. Morphing translucent snap preview
    if (snap_anim_.active && snap_preview_win_ != XCB_WINDOW_NONE) {
        const float elapsed = std::chrono::duration<float>(now - snap_anim_.start_time).count();
        const float t = std::clamp(elapsed / std::max(0.05f, snap_anim_.duration_sec), 0.0f, 1.0f);
        const float e = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
        Rect cur{
            static_cast<int16_t>(std::lround(snap_anim_.from.x + (snap_anim_.to.x - snap_anim_.from.x) * e)),
            static_cast<int16_t>(std::lround(snap_anim_.from.y + (snap_anim_.to.y - snap_anim_.from.y) * e)),
            static_cast<uint16_t>(std::max<int>(32, std::lround(snap_anim_.from.width + (static_cast<int>(snap_anim_.to.width) - static_cast<int>(snap_anim_.from.width)) * e))),
            static_cast<uint16_t>(std::max<int>(32, std::lround(snap_anim_.from.height + (static_cast<int>(snap_anim_.to.height) - static_cast<int>(snap_anim_.from.height)) * e)))
        };
        snap_anim_.cur = cur;
        apply_snap_preview_rect(cur);
        if (t >= 1.0f) {
            snap_anim_.active = false;
        }
        any_dirty = true;
    }

    // 4. Per-window ease-out cubic geometry animations
    bool finished_resize = false;
    for (auto it = window_anims_.begin(); it != window_anims_.end();) {
        const xcb_window_t win = it->first;
        WindowAnim& anim = it->second;
        auto cit = clients_.find(win);
        if (cit == clients_.end() || !cit->second.mapped || cit->second.fullscreen) {
            it = window_anims_.erase(it);
            continue;
        }
        ClientWindow& cw = cit->second;
        const float elapsed = std::chrono::duration<float>(now - anim.start_time).count();
        const float t = std::clamp(elapsed / std::max(0.04f, anim.duration_sec), 0.0f, 1.0f);
        const float e = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);

        if (t >= 1.0f) {
            if (anim.pos_only) {
                const uint32_t vals[] = {
                    static_cast<uint32_t>(static_cast<int32_t>(anim.to.x)),
                    static_cast<uint32_t>(static_cast<int32_t>(anim.to.y))
                };
                xcb_configure_window(conn_, cw.frame,
                                     XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, vals);
                cw.rect = anim.to;
                send_configure_notify(cw);
            } else {
                configure_client_rect(win, anim.to, anim.end_border);
                finished_resize = true;
            }
            it = window_anims_.erase(it);
            any_dirty = true;
            continue;
        }

        if (anim.pos_only) {
            const int16_t ix = static_cast<int16_t>(
                std::lround(anim.from.x + (anim.to.x - anim.from.x) * e));
            const int16_t iy = static_cast<int16_t>(
                std::lround(anim.from.y + (anim.to.y - anim.from.y) * e));
            if (ix != cw.rect.x || iy != cw.rect.y) {
                const uint32_t vals[] = {
                    static_cast<uint32_t>(static_cast<int32_t>(ix)),
                    static_cast<uint32_t>(static_cast<int32_t>(iy))
                };
                xcb_configure_window(conn_, cw.frame,
                                     XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, vals);
                cw.rect.x = ix;
                cw.rect.y = iy;
                any_dirty = true;
            }
        } else if (std::chrono::duration_cast<std::chrono::milliseconds>(
                       now - anim.last_step_time).count() >= 15) {
            anim.last_step_time = now;
            const uint16_t title_h = titlebar_height_for(cw);
            Rect cur{
                static_cast<int16_t>(std::lround(anim.from.x + (anim.to.x - anim.from.x) * e)),
                static_cast<int16_t>(std::lround(anim.from.y + (anim.to.y - anim.from.y) * e)),
                static_cast<uint16_t>(std::max<int>(kMinClientWidth, std::lround(anim.from.width + (static_cast<int>(anim.to.width) - static_cast<int>(anim.from.width)) * e))),
                static_cast<uint16_t>(std::max<int>(kMinClientHeight + title_h, std::lround(anim.from.height + (static_cast<int>(anim.to.height) - static_cast<int>(anim.from.height)) * e)))
            };
            const uint32_t fvals[] = {
                static_cast<uint32_t>(static_cast<int32_t>(cur.x)),
                static_cast<uint32_t>(static_cast<int32_t>(cur.y)),
                cur.width,
                cur.height
            };
            xcb_configure_window(conn_, cw.frame,
                                 XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                                     XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                                 fvals);
            const uint32_t cvals[] = {
                cur.width,
                static_cast<uint32_t>(std::max<int>(1, static_cast<int>(cur.height) - title_h))
            };
            xcb_configure_window(conn_, win,
                                 XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, cvals);
            cw.rect = cur;
            draw_titlebar(cw);
            any_dirty = true;
        }
        ++it;
    }

    if (finished_resize) {
        raise_docks();
        update_occluded_monitors();
    }
    return any_dirty;
}

void WindowManager::toggle_maximize(xcb_window_t win) {
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    set_maximized(win, !it->second.maximized);
}

void WindowManager::set_maximized(xcb_window_t win, bool enable, bool animate) {
    (void)animate;
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;
    if (cw.is_splash || cw.is_popup) return;
    window_anims_.erase(win);
    if (cw.fullscreen) {
        set_fullscreen(win, false);
    }
    if (cw.maximized == enable) return;

    if (enable) {
        const Rect mon_wa = workarea_for_rect(cw.rect);
        if (!cw.snapped) {
            cw.saved_rect = cw.rect;
        }
        cw.maximized = true;
        cw.snapped = false;
        const Rect target{
            mon_wa.x,
            mon_wa.y,
            std::max<uint16_t>(kMinClientWidth, mon_wa.width),
            std::max<uint16_t>(kMinClientHeight, mon_wa.height)
        };
        update_wm_state_property(win, cw);
        raise_docks();
        configure_client_rect(win, target, 0);
    } else {
        cw.maximized = false;
        cw.snapped = false;
        Rect target = cw.saved_rect;
        clamp_rect_to_workarea(target);
        update_wm_state_property(win, cw);
        raise_docks();
        configure_client_rect(win, target, border_width());
    }
    update_occluded_monitors();
}

void WindowManager::begin_window_move(xcb_window_t win, int16_t root_x, int16_t root_y,
                                      xcb_timestamp_t time) {
    auto it = clients_.find(win);
    if (it == clients_.end() || it->second.fullscreen) return;
    ClientWindow& cw = it->second;
    window_anims_.erase(win);
    compositor_active_ = is_compositor_active(conn_, screen_idx_);

    raise_client(win);
    focus_window(win);
    raise_docks();
    cw.snapped = false;

    if (cw.maximized) {
        const Rect mon_wa = workarea_for_monitor(monitor_for_point(monitors_, root_x, root_y));
        const float ratio = cw.rect.width > 0
            ? std::clamp(static_cast<float>(root_x - cw.rect.x) / static_cast<float>(cw.rect.width), 0.1f, 0.9f)
            : 0.5f;
        cw.maximized = false;
        Rect restored = cw.saved_rect;
        if (restored.width < kMinClientWidth || restored.height < kMinClientHeight) {
            restored.width = static_cast<uint16_t>(std::max<int>(kMinClientWidth, mon_wa.width * 2 / 3));
            restored.height = static_cast<uint16_t>(std::max<int>(kMinClientHeight, mon_wa.height * 2 / 3));
        }
        restored.x = static_cast<int16_t>(root_x - static_cast<int>(restored.width * ratio));
        restored.y = static_cast<int16_t>(std::max<int>(mon_wa.y, root_y - 14));
        cw.rect = restored;
        configure_client_rect(win, cw.rect, border_width());
        update_wm_state_property(win, cw);
    }

    drag_window_ = win;
    drag_start_root_x_ = root_x;
    drag_start_root_y_ = root_y;
    drag_start_rect_ = cw.rect;
    drag_cur_x_ = static_cast<float>(cw.rect.x);
    drag_cur_y_ = static_cast<float>(cw.rect.y);
    drag_target_x_ = drag_cur_x_;
    drag_target_y_ = drag_cur_y_;
    drag_last_sent_x_ = cw.rect.x;
    drag_last_sent_y_ = cw.rect.y;
    last_move_apply_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(20);
    drag_mode_ = DragMode::Move;
    snap_zone_ = SnapZone::None;

    if (compositor_active_) {
        set_window_opacity(conn_, net_wm_opacity_atom_, cw.frame,
                           std::min(cw.rule_opacity, 0.92f));
    }

    auto gp_ck = xcb_grab_pointer(
        conn_, 0, screen_->root,
        XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
        XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
        XCB_WINDOW_NONE, XCB_CURSOR_NONE, time);
    UniqueMalloc<xcb_grab_pointer_reply_t> gp_rep(
        xcb_grab_pointer_reply(conn_, gp_ck, nullptr));
    if (!gp_rep || gp_rep->status != XCB_GRAB_STATUS_SUCCESS) {
        if (compositor_active_) {
            set_window_opacity(conn_, net_wm_opacity_atom_, cw.frame, cw.rule_opacity);
        }
        drag_mode_ = DragMode::None;
        drag_window_ = XCB_WINDOW_NONE;
    }
}

void WindowManager::begin_window_resize(xcb_window_t win, int16_t root_x, int16_t root_y,
                                        int dir, xcb_timestamp_t time) {
    auto it = clients_.find(win);
    if (it == clients_.end() || it->second.fullscreen) return;
    ClientWindow& cw = it->second;
    window_anims_.erase(win);

    raise_client(win);
    focus_window(win);
    raise_docks();
    cw.snapped = false;

    if (cw.maximized) {
        cw.maximized = false;
        update_wm_state_property(win, cw);
    }

    drag_window_ = win;
    drag_start_root_x_ = root_x;
    drag_start_root_y_ = root_y;
    drag_start_rect_ = cw.rect;
    resize_dir_ = dir;
    drag_mode_ = DragMode::Resize;
    snap_zone_ = SnapZone::None;
    last_resize_apply_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(20);

    auto gp_ck = xcb_grab_pointer(
        conn_, 0, screen_->root,
        XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
        XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
        XCB_WINDOW_NONE, XCB_CURSOR_NONE, time);
    UniqueMalloc<xcb_grab_pointer_reply_t> gp_rep(
        xcb_grab_pointer_reply(conn_, gp_ck, nullptr));
    if (!gp_rep || gp_rep->status != XCB_GRAB_STATUS_SUCCESS) {
        drag_mode_ = DragMode::None;
        drag_window_ = XCB_WINDOW_NONE;
    }
}

Rect WindowManager::snap_rect_for(SnapZone zone, const Rect& mon_wa) const noexcept {
    constexpr int kPad = 8;
    if (zone == SnapZone::TopMaximize) {
        return Rect{
            static_cast<int16_t>(mon_wa.x + kPad),
            static_cast<int16_t>(mon_wa.y + kPad),
            static_cast<uint16_t>(std::max<int>(100, static_cast<int>(mon_wa.width) - 2 * kPad)),
            static_cast<uint16_t>(std::max<int>(100, static_cast<int>(mon_wa.height) - 2 * kPad))
        };
    }
    const uint16_t half_w = static_cast<uint16_t>(
        std::max<int>(100, (static_cast<int>(mon_wa.width) - 3 * kPad) / 2));
    const uint16_t full_h = static_cast<uint16_t>(
        std::max<int>(100, static_cast<int>(mon_wa.height) - 2 * kPad));
    if (zone == SnapZone::LeftHalf) {
        return Rect{static_cast<int16_t>(mon_wa.x + kPad),
                    static_cast<int16_t>(mon_wa.y + kPad), half_w, full_h};
    }
    if (zone == SnapZone::RightHalf) {
        return Rect{static_cast<int16_t>(mon_wa.x + 2 * kPad + half_w),
                    static_cast<int16_t>(mon_wa.y + kPad), half_w, full_h};
    }
    return Rect{};
}

void WindowManager::apply_snap_preview_rect(const Rect& r) {
    if (snap_preview_win_ == XCB_WINDOW_NONE) return;
    const uint32_t cfg[] = {
        static_cast<uint32_t>(static_cast<int32_t>(r.x)),
        static_cast<uint32_t>(static_cast<int32_t>(r.y)),
        static_cast<uint32_t>(std::max<int>(1, static_cast<int>(r.width) - 4)),
        static_cast<uint32_t>(std::max<int>(1, static_cast<int>(r.height) - 4))
    };
    xcb_configure_window(conn_, snap_preview_win_,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                             XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                         cfg);
    if (!compositor_active_) {
        apply_rounded_shape(conn_, snap_preview_win_, r.width, r.height, 12, -2);
        snap_preview_has_xshape_ = true;
    } else if (snap_preview_has_xshape_) {
        apply_rounded_shape(conn_, snap_preview_win_, r.width, r.height, 0);
        snap_preview_has_xshape_ = false;
    }
}

void WindowManager::update_snap_preview(int16_t root_x, int16_t root_y) {
    if (drag_window_ != XCB_WINDOW_NONE) {
        auto dit = clients_.find(drag_window_);
        if (dit != clients_.end() && dit->second.is_floating) {
            hide_snap_preview();
            return;
        }
    }
    const Rect mon_wa = workarea_for_monitor(monitor_for_point(monitors_, root_x, root_y));
    SnapZone next_zone = SnapZone::None;
    constexpr int kEdge = 12;
    if (root_y <= mon_wa.y + kEdge) {
        next_zone = SnapZone::TopMaximize;
    } else if (root_x <= mon_wa.x + kEdge) {
        next_zone = SnapZone::LeftHalf;
    } else if (root_x >= mon_wa.x + static_cast<int>(mon_wa.width) - kEdge) {
        next_zone = SnapZone::RightHalf;
    }

    if (next_zone == snap_zone_ &&
        mon_wa.x == snap_mon_wa_.x && mon_wa.y == snap_mon_wa_.y &&
        mon_wa.width == snap_mon_wa_.width && mon_wa.height == snap_mon_wa_.height) {
        return;
    }
    const SnapZone old_zone = snap_zone_;
    snap_zone_ = next_zone;
    snap_mon_wa_ = mon_wa;

    if (snap_zone_ == SnapZone::None) {
        hide_snap_preview();
        return;
    }

    if (snap_preview_win_ == XCB_WINDOW_NONE) {
        snap_preview_win_ = xcb_generate_id(conn_);
        const uint32_t vals[] = {
            accent_tint_rgb(settings_.accent_color),
            accent_primary_rgb(settings_.accent_color),
            1u
        };
        xcb_create_window(conn_, XCB_COPY_FROM_PARENT, snap_preview_win_, screen_->root,
                          0, 0, 100, 100, 2, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                          screen_->root_visual,
                          XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT, vals);
        if (ewmh_initialized_) {
            xcb_ewmh_set_wm_name(&ewmh_, snap_preview_win_, 18, "lunar-snap-preview");
        }
        set_window_opacity(conn_, net_wm_opacity_atom_, snap_preview_win_, 0.32f);
    }

    const Rect target_r = snap_rect_for(snap_zone_, mon_wa);
    Rect start_r = target_r;
    if (snap_anim_.active) {
        start_r = snap_anim_.cur;
    } else if (old_zone != SnapZone::None) {
        start_r = snap_rect_for(old_zone, mon_wa);
    } else if (auto it = clients_.find(drag_window_); it != clients_.end()) {
        start_r = it->second.rect;
    }

    snap_anim_.active = true;
    snap_anim_.from = start_r;
    snap_anim_.cur = start_r;
    snap_anim_.to = target_r;
    snap_anim_.start_time = std::chrono::steady_clock::now();
    snap_anim_.duration_sec = 0.15f;

    apply_snap_preview_rect(start_r);
    xcb_map_window(conn_, snap_preview_win_);

    auto it = clients_.find(drag_window_);
    if (it != clients_.end() && it->second.frame != XCB_WINDOW_NONE) {
        const uint32_t stack_vals[] = {it->second.frame, XCB_STACK_MODE_BELOW};
        xcb_configure_window(conn_, snap_preview_win_,
                             XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, stack_vals);
    }
    raise_docks();
}

void WindowManager::hide_snap_preview() {
    snap_zone_ = SnapZone::None;
    snap_anim_.active = false;
    if (snap_preview_win_ != XCB_WINDOW_NONE) {
        xcb_unmap_window(conn_, snap_preview_win_);
    }
}

void WindowManager::snap_window(xcb_window_t win, bool left_half) {
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;
    if (cw.is_floating) return;
    window_anims_.erase(win);
    if (cw.fullscreen) {
        set_fullscreen(win, false);
    }
    cw.maximized = false;

    const Rect mon_wa = workarea_for_rect(cw.rect);
    const int bw = static_cast<int>(border_width());
    constexpr int kGap = 8;
    const int avail_w = static_cast<int>(mon_wa.width) - 3 * kGap;
    const int half_w = std::max<int>(kMinClientWidth, avail_w / 2 - 2 * bw);
    const int snap_h = std::max<int>(kMinClientHeight,
        static_cast<int>(mon_wa.height) - 2 * kGap - 2 * bw);

    const Rect target{
        static_cast<int16_t>(left_half ? (mon_wa.x + kGap)
                                       : (mon_wa.x + kGap * 2 + half_w + 2 * bw)),
        static_cast<int16_t>(mon_wa.y + kGap),
        static_cast<uint16_t>(half_w),
        static_cast<uint16_t>(snap_h)
    };
    update_wm_state_property(win, cw);
    raise_docks();
    configure_client_rect(win, target, border_width());
}

namespace {

constexpr uint16_t kSnapPickerW = 264;
constexpr uint16_t kSnapPickerH = 148;

struct SnapPickerZoneBox {
    int zone_id;
    int x;
    int y;
    int w;
    int h;
    const char* label;
};

constexpr std::array<SnapPickerZoneBox, 11> kSnapPickerZones = {{
    // 1. 50 / 50 Split
    {0,  12,  24, 55, 52, "Left 50%"},
    {1,  71,  24, 55, 52, "Right 50%"},
    // 2. 60 / 40 Coding
    {2, 138,  24, 66, 52, "Left 60%"},
    {3, 208,  24, 44, 52, "Right 40%"},
    // 3. Thirds
    {4,  12,  86, 35, 52, "Left Third"},
    {5,  51,  86, 36, 52, "Center Third"},
    {6,  91,  86, 35, 52, "Right Third"},
    // 4. Quad Grid
    {7, 138,  86, 55, 24, "Top-Left"},
    {8, 197,  86, 55, 24, "Top-Right"},
    {9, 138, 114, 55, 24, "Bottom-Left"},
    {10, 197, 114, 55, 24, "Bottom-Right"},
}};

} // namespace

void WindowManager::snap_window_to_zone(xcb_window_t win, int zone_id) {
    if (zone_id < 0 || zone_id > 10) return;
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;
    if (cw.is_floating) return;

    if (cw.minimized) {
        restore_window(win);
    }
    window_anims_.erase(win);
    if (cw.fullscreen) {
        set_fullscreen(win, false);
    }
    if (!cw.maximized && !cw.snapped) {
        cw.saved_rect = cw.rect;
    }
    cw.maximized = false;
    cw.snapped = true;

    const Rect mon = monitors_.empty() ? Rect{0, 0, screen_width_, screen_height_}
                                       : monitor_for_rect(monitors_, cw.rect);
    const Rect wa = strut_workarea_for_monitor(mon);
    const int bw = static_cast<int>(border_width());
    constexpr int kGap = 4;

    const int ux0 = static_cast<int>(wa.x) + kGap;
    const int uy0 = static_cast<int>(wa.y) + kGap;
    const int uw = std::max(1, static_cast<int>(wa.width) - 2 * kGap);
    const int uh = std::max(1, static_cast<int>(wa.height) - 2 * kGap);

    int zx = ux0;
    int zy = uy0;
    int zw = uw;
    int zh = uh;

    switch (zone_id) {
    case 0: { // Left 50%
        const int w0 = (uw - kGap) / 2;
        zx = ux0;
        zw = w0;
        break;
    }
    case 1: { // Right 50%
        const int w0 = (uw - kGap) / 2;
        zx = ux0 + w0 + kGap;
        zw = uw - kGap - w0;
        break;
    }
    case 2: { // Left 60%
        const int w0 = ((uw - kGap) * 60) / 100;
        zx = ux0;
        zw = w0;
        break;
    }
    case 3: { // Right 40%
        const int w0 = ((uw - kGap) * 60) / 100;
        zx = ux0 + w0 + kGap;
        zw = uw - kGap - w0;
        break;
    }
    case 4: { // Left Third
        const int w0 = (uw - 2 * kGap) / 3;
        zx = ux0;
        zw = w0;
        break;
    }
    case 5: { // Center Third
        const int w0 = (uw - 2 * kGap) / 3;
        const int w1 = (uw - 2 * kGap) / 3;
        zx = ux0 + w0 + kGap;
        zw = w1;
        break;
    }
    case 6: { // Right Third
        const int w0 = (uw - 2 * kGap) / 3;
        const int w1 = (uw - 2 * kGap) / 3;
        zx = ux0 + w0 + kGap + w1 + kGap;
        zw = uw - 2 * kGap - w0 - w1;
        break;
    }
    case 7: { // Quad Top-Left
        const int w0 = (uw - kGap) / 2;
        const int h0 = (uh - kGap) / 2;
        zx = ux0;
        zy = uy0;
        zw = w0;
        zh = h0;
        break;
    }
    case 8: { // Quad Top-Right
        const int w0 = (uw - kGap) / 2;
        const int h0 = (uh - kGap) / 2;
        zx = ux0 + w0 + kGap;
        zy = uy0;
        zw = uw - kGap - w0;
        zh = h0;
        break;
    }
    case 9: { // Quad Bottom-Left
        const int w0 = (uw - kGap) / 2;
        const int h0 = (uh - kGap) / 2;
        zx = ux0;
        zy = uy0 + h0 + kGap;
        zw = w0;
        zh = uh - kGap - h0;
        break;
    }
    case 10: { // Quad Bottom-Right
        const int w0 = (uw - kGap) / 2;
        const int h0 = (uh - kGap) / 2;
        zx = ux0 + w0 + kGap;
        zy = uy0 + h0 + kGap;
        zw = uw - kGap - w0;
        zh = uh - kGap - h0;
        break;
    }
    default:
        return;
    }

    const Rect target{
        static_cast<int16_t>(zx),
        static_cast<int16_t>(zy),
        static_cast<uint16_t>(std::max<int>(kMinClientWidth, zw - 2 * bw)),
        static_cast<uint16_t>(std::max<int>(kMinClientHeight, zh - 2 * bw))
    };

    update_wm_state_property(win, cw);
    configure_client_rect(win, target, border_width());
    focus_window(win);
    raise_client(win);
    raise_docks();
    xcb_flush(conn_);
}

int WindowManager::hit_test_snap_picker_zone(int16_t x, int16_t y) const noexcept {
    for (const auto& z : kSnapPickerZones) {
        if (x >= z.x && x < z.x + z.w && y >= z.y && y < z.y + z.h) {
            return z.zone_id;
        }
    }
    return -1;
}

void WindowManager::show_snap_picker(xcb_window_t win) {
    if (!conn_ || !screen_) return;
    auto it = clients_.find(win);
    if (it == clients_.end() || !it->second.decorated || it->second.fullscreen ||
        it->second.is_floating || !it->second.mapped || it->second.minimized) {
        return;
    }
    const ClientWindow& cw = it->second;

    const int close_x = static_cast<int>(cw.rect.width) - kBtnRightPad - kBtnSize;
    const int max_x = close_x - kBtnGap - kBtnSize;
    const int bw = static_cast<int>(effective_border_width(cw));
    const int btn_root_cx = static_cast<int>(cw.rect.x) + bw + max_x + kBtnSize / 2;
    const int btn_root_bottom = static_cast<int>(cw.rect.y) + bw + kTitlebarHeight;

    const Rect mon = monitors_.empty() ? Rect{0, 0, screen_width_, screen_height_}
                                       : monitor_for_rect(monitors_, cw.rect);
    const int min_x = static_cast<int>(mon.x) + 6;
    const int max_px = std::max(min_x, static_cast<int>(mon.x) + static_cast<int>(mon.width) - static_cast<int>(kSnapPickerW) - 6);
    const int min_y = static_cast<int>(mon.y) + 6;
    const int max_py = std::max(min_y, static_cast<int>(mon.y) + static_cast<int>(mon.height) - static_cast<int>(kSnapPickerH) - 6);

    const int16_t px = static_cast<int16_t>(std::clamp(btn_root_cx - static_cast<int>(kSnapPickerW) / 2, min_x, max_px));
    const int16_t py = static_cast<int16_t>(std::clamp(btn_root_bottom + 4, min_y, max_py));

    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    const bool want_argb = compositor_active_ && (argb32_visual_ != XCB_NONE);
    if (snap_picker_win_ != XCB_WINDOW_NONE && ((snap_picker_depth_ == 32) != want_argb)) {
        destroy_snap_picker();
    }

    if (snap_picker_win_ == XCB_WINDOW_NONE) {
        const xcb_visualid_t argb_vis = want_argb ? argb32_visual_ : XCB_NONE;
        snap_picker_win_ = xcb_generate_id(conn_);
        const uint32_t ev_mask = XCB_EVENT_MASK_EXPOSURE |
                                 XCB_EVENT_MASK_POINTER_MOTION |
                                 XCB_EVENT_MASK_BUTTON_PRESS |
                                 XCB_EVENT_MASK_ENTER_WINDOW |
                                 XCB_EVENT_MASK_LEAVE_WINDOW;
        if (argb_vis != XCB_NONE) {
            snap_picker_depth_ = 32;
            snap_picker_cmap_ = xcb_generate_id(conn_);
            xcb_create_colormap(conn_, XCB_COLORMAP_ALLOC_NONE, snap_picker_cmap_, screen_->root, argb_vis);
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
            const uint32_t vals[] = {0, 0, 1, ev_mask, snap_picker_cmap_};
            xcb_create_window(conn_, 32, snap_picker_win_, screen_->root,
                              px, py, kSnapPickerW, kSnapPickerH, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, argb_vis, mask, vals);
        } else {
            snap_picker_depth_ = screen_->root_depth;
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
            const uint32_t vals[] = {0x141923, 0x334155, 1, ev_mask};
            xcb_create_window(conn_, XCB_COPY_FROM_PARENT, snap_picker_win_, screen_->root,
                              px, py, kSnapPickerW, kSnapPickerH, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, screen_->root_visual, mask, vals);
        }
        const char* title = "lunar-snap-picker";
        if (ewmh_initialized_) {
            xcb_ewmh_set_wm_name(&ewmh_, snap_picker_win_, static_cast<uint32_t>(std::strlen(title)), title);
            xcb_atom_t wtype = ewmh_._NET_WM_WINDOW_TYPE_POPUP_MENU;
            xcb_ewmh_set_wm_window_type(&ewmh_, snap_picker_win_, 1, &wtype);
        }
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, snap_picker_win_,
                            XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                            static_cast<uint32_t>(std::strlen(title)), title);

        snap_picker_backbuf_ = xcb_generate_id(conn_);
        xcb_create_pixmap(conn_, snap_picker_depth_, snap_picker_backbuf_, snap_picker_win_,
                          kSnapPickerW, kSnapPickerH);
        snap_picker_gc_ = xcb_generate_id(conn_);
        const uint32_t gc_vals[] = {0};
        xcb_create_gc(conn_, snap_picker_gc_, snap_picker_backbuf_, XCB_GC_GRAPHICS_EXPOSURES, gc_vals);
        apply_rounded_shape(conn_, snap_picker_win_, kSnapPickerW, kSnapPickerH, 10);
    } else {
        const uint32_t pos[] = {
            static_cast<uint32_t>(static_cast<int32_t>(px)),
            static_cast<uint32_t>(static_cast<int32_t>(py))
        };
        xcb_configure_window(conn_, snap_picker_win_, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, pos);
    }

    snap_picker_rect_ = Rect{px, py, kSnapPickerW, kSnapPickerH};
    snap_picker_target_ = win;
    snap_picker_hover_zone_ = -1;
    snap_picker_pointer_inside_ = false;
    snap_picker_leave_pending_ = false;
    snap_picker_visible_ = true;

    const uint32_t stack_above = XCB_STACK_MODE_ABOVE;
    xcb_configure_window(conn_, snap_picker_win_, XCB_CONFIG_WINDOW_STACK_MODE, &stack_above);
    xcb_map_window(conn_, snap_picker_win_);
    render_snap_picker();

    if (keysyms_ && !snap_picker_esc_grabbed_) {
        UniqueMalloc<xcb_keycode_t> codes(xcb_key_symbols_get_keycode(keysyms_, XK_Escape));
        if (codes) {
            const std::array<uint16_t, 4> extra_mods = {
                0,
                XCB_MOD_MASK_LOCK,
                numlock_mask_,
                static_cast<uint16_t>(XCB_MOD_MASK_LOCK | numlock_mask_)
            };
            for (int i = 0; codes.get()[i] != XCB_NO_SYMBOL; ++i) {
                for (uint16_t em : extra_mods) {
                    xcb_grab_key(conn_, 1, screen_->root, em, codes.get()[i],
                                 XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
                }
            }
            snap_picker_esc_grabbed_ = true;
        }
    }
    xcb_flush(conn_);
}

void WindowManager::hide_snap_picker() {
    if (snap_picker_esc_grabbed_ && conn_ && screen_ && keysyms_) {
        UniqueMalloc<xcb_keycode_t> codes(xcb_key_symbols_get_keycode(keysyms_, XK_Escape));
        if (codes) {
            const std::array<uint16_t, 4> extra_mods = {
                0,
                XCB_MOD_MASK_LOCK,
                numlock_mask_,
                static_cast<uint16_t>(XCB_MOD_MASK_LOCK | numlock_mask_)
            };
            for (int i = 0; codes.get()[i] != XCB_NO_SYMBOL; ++i) {
                for (uint16_t em : extra_mods) {
                    xcb_ungrab_key(conn_, codes.get()[i], screen_->root, em);
                }
            }
        }
        snap_picker_esc_grabbed_ = false;
    }
    if (snap_picker_visible_ && conn_ && snap_picker_win_ != XCB_WINDOW_NONE) {
        xcb_unmap_window(conn_, snap_picker_win_);
        xcb_flush(conn_);
    }
    snap_picker_visible_ = false;
    snap_picker_target_ = XCB_WINDOW_NONE;
    snap_picker_hover_zone_ = -1;
    snap_picker_pointer_inside_ = false;
    snap_picker_leave_pending_ = false;
}

void WindowManager::destroy_snap_picker() {
    hide_snap_picker();
    if (!conn_) return;
    if (snap_picker_gc_ != XCB_NONE) {
        xcb_free_gc(conn_, snap_picker_gc_);
        snap_picker_gc_ = XCB_NONE;
    }
    if (snap_picker_backbuf_ != XCB_PIXMAP_NONE) {
        xcb_free_pixmap(conn_, snap_picker_backbuf_);
        snap_picker_backbuf_ = XCB_PIXMAP_NONE;
    }
    if (snap_picker_win_ != XCB_WINDOW_NONE) {
        xcb_destroy_window(conn_, snap_picker_win_);
        snap_picker_win_ = XCB_WINDOW_NONE;
    }
    if (snap_picker_cmap_ != XCB_NONE) {
        xcb_free_colormap(conn_, snap_picker_cmap_);
        snap_picker_cmap_ = XCB_NONE;
    }
}

void WindowManager::render_snap_picker() {
    if (!snap_picker_visible_ || snap_picker_win_ == XCB_WINDOW_NONE ||
        snap_picker_backbuf_ == XCB_PIXMAP_NONE || snap_picker_gc_ == XCB_NONE) {
        return;
    }

    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    snap_picker_canvas_.width = kSnapPickerW;
    snap_picker_canvas_.height = kSnapPickerH;
    snap_picker_canvas_.pixels.assign(static_cast<size_t>(kSnapPickerW) * kSnapPickerH, 0x141923);

    // Subtle glass header sheen & outer rounded border
    fill_rect_alpha(snap_picker_canvas_, 0, 0, kSnapPickerW, 20, 0xffffff, 0.035f);
    stroke_rounded_rect_aa(snap_picker_canvas_, 0.5f, 0.5f,
                           static_cast<float>(kSnapPickerW - 1),
                           static_cast<float>(kSnapPickerH - 1),
                           9.5f, 1.0f, 0x3b475c, 0.90f);

    if (has_title_font_) {
        const char* hdr = "Snap Layouts";
        if (snap_picker_hover_zone_ >= 0 &&
            static_cast<size_t>(snap_picker_hover_zone_) < kSnapPickerZones.size()) {
            hdr = kSnapPickerZones[static_cast<size_t>(snap_picker_hover_zone_)].label;
        }
        title_font_.draw_text(snap_picker_canvas_, 12, 15, hdr, 10,
                              snap_picker_hover_zone_ >= 0 ? 0xf8fafc : 0x94a3b8);
    }

    for (const auto& z : kSnapPickerZones) {
        const bool hovered = (z.zone_id == snap_picker_hover_zone_);
        const uint32_t fill_col = hovered ? acc : 0x263142;
        const float fill_alpha = hovered ? 0.88f : 0.92f;
        const uint32_t stroke_col = hovered ? 0xf8fafc : 0x475569;
        const float stroke_alpha = hovered ? 0.72f : 0.65f;
        fill_rounded_rect_aa(snap_picker_canvas_,
                             static_cast<float>(z.x), static_cast<float>(z.y),
                             static_cast<float>(z.w), static_cast<float>(z.h),
                             4.5f, fill_col, fill_alpha);
        stroke_rounded_rect_aa(snap_picker_canvas_,
                               static_cast<float>(z.x) + 0.5f, static_cast<float>(z.y) + 0.5f,
                               static_cast<float>(z.w - 1), static_cast<float>(z.h - 1),
                               4.0f, 1.0f, stroke_col, stroke_alpha);
    }

    if (snap_picker_depth_ == 32) {
        snap_picker_argb_buf_.resize(snap_picker_canvas_.pixels.size());
        constexpr uint32_t kAlpha = 236u;
        for (size_t i = 0; i < snap_picker_canvas_.pixels.size(); ++i) {
            const uint32_t p = snap_picker_canvas_.pixels[i];
            const uint32_t r = (((p >> 16) & 0xFFu) * kAlpha + 127u) / 255u;
            const uint32_t g = (((p >> 8) & 0xFFu) * kAlpha + 127u) / 255u;
            const uint32_t b = ((p & 0xFFu) * kAlpha + 127u) / 255u;
            snap_picker_argb_buf_[i] = (kAlpha << 24) | (r << 16) | (g << 8) | b;
        }
        xcb_put_image(conn_, XCB_IMAGE_FORMAT_Z_PIXMAP, snap_picker_backbuf_, snap_picker_gc_,
                      kSnapPickerW, kSnapPickerH, 0, 0, 0, 32,
                      static_cast<uint32_t>(snap_picker_argb_buf_.size() * sizeof(uint32_t)),
                      reinterpret_cast<const uint8_t*>(snap_picker_argb_buf_.data()));
    } else {
        upload_pixels_to_drawable(conn_, screen_, snap_picker_backbuf_, snap_picker_gc_,
                                  kSnapPickerW, kSnapPickerH, snap_picker_canvas_.pixels);
    }
    xcb_copy_area(conn_, snap_picker_backbuf_, snap_picker_win_, snap_picker_gc_,
                  0, 0, 0, 0, kSnapPickerW, kSnapPickerH);
}

void WindowManager::tick_snap_picker() {
    const auto now = std::chrono::steady_clock::now();

    if (max_hover_win_ != XCB_WINDOW_NONE) {
        if (drag_mode_ != DragMode::None || alt_tab_active_ || !clients_.contains(max_hover_win_)) {
            max_hover_win_ = XCB_WINDOW_NONE;
        } else if (!snap_picker_visible_ || snap_picker_target_ != max_hover_win_) {
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - max_hover_since_).count() >= 260) {
                show_snap_picker(max_hover_win_);
            }
        }
    }

    if (snap_picker_visible_) {
        if (!clients_.contains(snap_picker_target_) || drag_mode_ != DragMode::None || alt_tab_active_) {
            hide_snap_picker();
            return;
        }
        if (snap_picker_leave_pending_ && !snap_picker_pointer_inside_ &&
            max_hover_win_ != snap_picker_target_) {
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - snap_picker_leave_since_).count() >= 220) {
                hide_snap_picker();
            }
        }
    }
}

void WindowManager::toggle_fullscreen(xcb_window_t win) {
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    set_fullscreen(win, !it->second.fullscreen);
}

void WindowManager::set_fullscreen(xcb_window_t win, bool enable) {
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;
    window_anims_.erase(win);
    if (cw.fullscreen == enable) return;

    if (enable) {
        const Rect mon = monitors_.empty() ? Rect{0, 0, screen_width_, screen_height_}
                                           : monitor_for_rect(monitors_, cw.rect);
        cw.pre_fullscreen_rect = cw.rect;
        cw.fullscreen = true;
        cw.rect = mon;
        stacking_dirty_ = true;
        configure_client_rect(win, cw.rect, 0);
        if (cw.mapped && !cw.minimized && client_on_desktop(cw, current_desktop_)) {
            focus_window(win);
            raise_client(win);
        }
    } else {
        cw.fullscreen = false;
        stacking_dirty_ = true;
        if (docks_stacked_below_fs_ == cw.frame || docks_stacked_below_fs_ == win) {
            docks_stacked_below_fs_ = XCB_WINDOW_NONE;
        }
        if (cw.maximized) {
            const Rect mon_wa = workarea_for_rect(cw.rect);
            cw.rect = Rect{
                mon_wa.x,
                mon_wa.y,
                std::max<uint16_t>(kMinClientWidth, mon_wa.width),
                std::max<uint16_t>(kMinClientHeight, mon_wa.height)
            };
        } else {
            cw.rect = cw.pre_fullscreen_rect;
            clamp_rect_to_workarea(cw.rect);
        }
        configure_client_rect(win, cw.rect, effective_border_width(cw));
    }

    update_wm_state_property(win, cw);
    raise_docks();
    update_occluded_monitors();
    update_auto_gamemode();
}

void WindowManager::minimize_window(xcb_window_t win) {
    auto it = clients_.find(win);
    if (it == clients_.end() || it->second.minimized) return;
    ClientWindow& cw = it->second;
    const bool was_fullscreen = cw.fullscreen;
    if (docks_stacked_below_fs_ == cw.frame || docks_stacked_below_fs_ == win) {
        docks_stacked_below_fs_ = XCB_WINDOW_NONE;
    }
    stacking_dirty_ = true;
    window_anims_.erase(win);
    cw.minimized = true;
    cw.mapped = false;
    if (cw.bg_input_active) {
        park_client_offscreen(win, cw);
        set_icccm_wm_state(win, 1 /*NormalState*/);
    } else {
        ++ignore_unmap_[win];
        xcb_unmap_window(conn_, win);
        xcb_unmap_window(conn_, cw.frame);
        set_icccm_wm_state(win, 3 /*IconicState*/);
    }
    update_wm_state_property(win, cw);

    if (raised_window_ == win) {
        raised_window_ = XCB_WINDOW_NONE;
        if (focused_window_ != XCB_WINDOW_NONE && focused_window_ != win) {
            update_client_click_grab(focused_window_);
        }
    }

    if (focused_window_ == win) {
        focused_window_ = XCB_WINDOW_NONE;
        const xcb_window_t next_focus = select_fallback_focus(win, cw.transient_for);
        if (next_focus != XCB_WINDOW_NONE) {
            focus_window(next_focus, true);
            raise_client(next_focus);
        } else {
            set_user_input_focus(screen_->root);
            if (ewmh_initialized_) {
                xcb_ewmh_set_active_window(&ewmh_, screen_idx_, XCB_WINDOW_NONE);
            }
        }
        if (cw.bg_input_active) {
            reassert_bg_input_focus(win, cw);
        }
    }
    if (was_fullscreen || stacking_dirty_) {
        raise_docks();
    }
    update_occluded_monitors();
    update_auto_gamemode();
    xcb_flush(conn_);
}

void WindowManager::park_client_offscreen(xcb_window_t win, ClientWindow& cw) {
    if (cw.frame != XCB_WINDOW_NONE) {
        const uint32_t xy[] = {
            static_cast<uint32_t>(static_cast<int32_t>(-16384)),
            static_cast<uint32_t>(static_cast<int32_t>(cw.rect.y)),
        };
        xcb_configure_window(conn_, cw.frame, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, xy);
        xcb_map_window(conn_, win);
        xcb_map_window(conn_, cw.frame);
    }
    cw.parked_offscreen = true;
    cw.mapped = false;
}

void WindowManager::unpark_client_onscreen(xcb_window_t /*win*/, ClientWindow& cw) {
    if (!cw.parked_offscreen) return;
    if (cw.frame != XCB_WINDOW_NONE) {
        const uint32_t xy[] = {
            static_cast<uint32_t>(static_cast<int32_t>(cw.rect.x)),
            static_cast<uint32_t>(static_cast<int32_t>(cw.rect.y)),
        };
        xcb_configure_window(conn_, cw.frame, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, xy);
    }
    cw.parked_offscreen = false;
}

void WindowManager::restore_window(xcb_window_t win) {
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;

    if (!client_on_desktop(cw, current_desktop_)) {
        switch_desktop(cw.desktop);
    }
    const bool was_hidden = cw.minimized || !cw.mapped || cw.parked_offscreen;
    if (!was_hidden && cw.fullscreen && win == focused_window_ &&
        win == raised_window_ && !stacking_dirty_) {
        return;
    }
    if (was_hidden) {
        unpark_client_onscreen(win, cw);
        cw.minimized = false;
        cw.mapped = true;
        stacking_dirty_ = true;
        xcb_map_window(conn_, win);
        xcb_map_window(conn_, cw.frame);
        set_icccm_wm_state(win, 1 /*NormalState*/);
        update_wm_state_property(win, cw);
    }
    focus_window(win);
    if (!(win == raised_window_ && cw.fullscreen && !stacking_dirty_)) {
        raise_client(win);
        draw_titlebar(cw);
        raise_docks();
    }

    if (was_hidden && !cw.fullscreen) {
        Rect start_r = cw.rect;
        start_r.y = static_cast<int16_t>(std::min<int>(std::max<int>(0, screen_height_ - 24),
                                                       static_cast<int>(cw.rect.y) + 18));
        if (start_r.y != cw.rect.y) {
            const Rect target_r = cw.rect;
            const uint32_t xy[] = {
                static_cast<uint32_t>(static_cast<int32_t>(start_r.x)),
                static_cast<uint32_t>(static_cast<int32_t>(start_r.y))
            };
            xcb_configure_window(conn_, cw.frame, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, xy);
            cw.rect = start_r;
            start_window_animation(win, start_r, target_r,
                                   effective_border_width(cw), 0.14f, true);
        }
    }
    update_occluded_monitors();
}

void WindowManager::move_client_to_desktop(xcb_window_t win, uint32_t target, bool follow) {
    if (target != kStickyDesktop && target >= num_desktops_) return;
    auto it = clients_.find(win);
    if (it == clients_.end()) return;
    ClientWindow& cw = it->second;
    const uint32_t prev_desk = cw.desktop;
    cw.desktop = target;
    if (ewmh_initialized_) {
        xcb_ewmh_set_wm_desktop(&ewmh_, win, target);
    }

    if (target == kStickyDesktop) {
        if (!cw.minimized && (!cw.mapped || cw.parked_offscreen)) {
            unpark_client_onscreen(win, cw);
            xcb_map_window(conn_, cw.frame);
            cw.mapped = true;
            draw_titlebar(cw);
        }
        focus_window(win);
        raise_client(win);
        raise_docks();
        update_occluded_monitors();
        xcb_flush(conn_);
        return;
    }

    if (prev_desk != target) {
        auto wfit = workspace_last_focus_.find(prev_desk);
        if (wfit != workspace_last_focus_.end() && wfit->second == win) {
            workspace_last_focus_.erase(wfit);
        }
        workspace_last_focus_[target] = win;
    }

    if (follow) {
        switch_desktop(target);
        focus_window(win);
        raise_client(win);
        raise_docks();
        return;
    }

    // Move without switching current desktop
    if (target == current_desktop_) {
        if (!cw.minimized && (!cw.mapped || cw.parked_offscreen)) {
            unpark_client_onscreen(win, cw);
            xcb_map_window(conn_, cw.frame);
            cw.mapped = true;
            draw_titlebar(cw);
        }
    } else {
        if (cw.mapped) {
            if (cw.bg_input_active && !cw.minimized) {
                park_client_offscreen(win, cw);
            } else {
                xcb_unmap_window(conn_, cw.frame);
                cw.mapped = false;
            }
        }
        if (docks_stacked_below_fs_ == cw.frame || docks_stacked_below_fs_ == win) {
            docks_stacked_below_fs_ = XCB_WINDOW_NONE;
        }
        if (raised_window_ == win) {
            raised_window_ = XCB_WINDOW_NONE;
            if (focused_window_ != XCB_WINDOW_NONE && focused_window_ != win) {
                update_client_click_grab(focused_window_);
            }
        }
        if (focused_window_ == win) {
            focused_window_ = XCB_WINDOW_NONE;
            update_wm_state_property(win, cw);
            update_client_click_grab(win);
            const xcb_window_t next_focus = select_fallback_focus(win, cw.transient_for);
            if (next_focus != XCB_WINDOW_NONE) {
                focus_window(next_focus, true);
                raise_client(next_focus);
            } else {
                set_user_input_focus(screen_->root);
                if (ewmh_initialized_) {
                    xcb_ewmh_set_active_window(&ewmh_, screen_idx_, XCB_WINDOW_NONE);
                }
            }
            if (cw.bg_input_active) {
                reassert_bg_input_focus(win, cw);
            }
        } else {
            update_wm_state_property(win, cw);
        }
    }
    stacking_dirty_ = true;
    raise_docks();
    update_occluded_monitors();
    xcb_flush(conn_);
}

void WindowManager::update_wm_state_property(xcb_window_t win, const ClientWindow& cw) {
    if (!ewmh_initialized_) return;
    std::vector<xcb_atom_t> atoms;
    if (cw.modal) atoms.push_back(ewmh_._NET_WM_STATE_MODAL);
    if (cw.desktop == kStickyDesktop) atoms.push_back(ewmh_._NET_WM_STATE_STICKY);
    if (cw.fullscreen) atoms.push_back(ewmh_._NET_WM_STATE_FULLSCREEN);
    if (cw.maximized) {
        atoms.push_back(ewmh_._NET_WM_STATE_MAXIMIZED_VERT);
        atoms.push_back(ewmh_._NET_WM_STATE_MAXIMIZED_HORZ);
    }
    if (cw.skip_taskbar || cw.is_splash || cw.is_popup) {
        atoms.push_back(ewmh_._NET_WM_STATE_SKIP_TASKBAR);
    }
    if (cw.skip_pager || cw.is_splash || cw.is_popup) {
        atoms.push_back(ewmh_._NET_WM_STATE_SKIP_PAGER);
    }
    if (cw.above) atoms.push_back(ewmh_._NET_WM_STATE_ABOVE);
    if (cw.demands_attention) atoms.push_back(ewmh_._NET_WM_STATE_DEMANDS_ATTENTION);
    if (cw.minimized && !cw.bg_input_active) {
        atoms.push_back(ewmh_._NET_WM_STATE_HIDDEN);
    }
    if (net_wm_state_focused_atom_ != XCB_ATOM_NONE &&
        ((win == focused_window_ && !cw.minimized) || cw.bg_input_active)) {
        atoms.push_back(net_wm_state_focused_atom_);
    }
    xcb_ewmh_set_wm_state(&ewmh_, win, static_cast<uint32_t>(atoms.size()),
                          atoms.empty() ? nullptr : atoms.data());
}

void WindowManager::focus_window(xcb_window_t win, bool force) {
    auto it = clients_.find(win);
    if (it == clients_.end() || !it->second.mapped || it->second.minimized ||
        !client_on_desktop(it->second, current_desktop_)) {
        return;
    }

    // Refresh input model hints lazily in case apps (e.g. Unity Editor) update WM_PROTOCOLS after map
    {
        xcb_icccm_wm_hints_t hints{};
        auto ck = xcb_icccm_get_wm_hints(conn_, win);
        if (xcb_icccm_get_wm_hints_reply(conn_, ck, &hints, nullptr) &&
            (hints.flags & XCB_ICCCM_WM_HINT_INPUT)) {
            it->second.accepts_input = (hints.input != 0);
        }
        it->second.supports_take_focus =
            client_supports_protocol(conn_, win, wm_protocols_atom_, wm_take_focus_atom_);
    }

    if (!client_can_focus(it->second)) {
        return;
    }
    if (!force && win == focused_window_) return;

    it->second.demands_attention = false;

    const xcb_window_t prev = focused_window_;
    bool prev_fs = false;
    if (prev != XCB_WINDOW_NONE && prev != win) {
        auto pit = clients_.find(prev);
        if (pit != clients_.end()) {
            prev_fs = pit->second.fullscreen;
            const uint32_t unfocused_px =
                (effective_border_width(pit->second) == 0) ? 0x161b24u : theme::kBorderUnfocused;
            xcb_change_window_attributes(conn_, pit->second.frame, XCB_CW_BORDER_PIXEL, &unfocused_px);
            focused_window_ = win;
            draw_titlebar(pit->second);
            update_wm_state_property(prev, pit->second);
        }
    }

    focused_window_ = win;
    update_wm_state_property(win, it->second);
    std::erase(focus_mru_, win);
    focus_mru_.insert(focus_mru_.begin(), win);
    if (client_on_desktop(it->second, current_desktop_)) {
        workspace_last_focus_[current_desktop_] = win;
    }
    if (prev_fs != it->second.fullscreen) {
        stacking_dirty_ = true;
    }
    if (prev != XCB_WINDOW_NONE && prev != win) {
        update_client_click_grab(prev);
    }
    update_client_click_grab(win);
    const uint16_t cur_eff_bw = effective_border_width(it->second);
    const uint32_t focused_px = (cur_eff_bw == 0) ? 0x161b24u : accent_primary_rgb(settings_.accent_color);
    xcb_change_window_attributes(conn_, it->second.frame, XCB_CW_BORDER_PIXEL, &focused_px);
    if (cur_eff_bw == 0 && it->second.frame != XCB_WINDOW_NONE) {
        const uint32_t zero_bw = 0;
        xcb_configure_window(conn_, it->second.frame, XCB_CONFIG_WINDOW_BORDER_WIDTH, &zero_bw);
    }
    draw_titlebar(it->second);
    // Restore ClientPointer to Virtual core pointer (2) when user focuses window
    // manually so real mouse/keyboard immediately work if lunar-win had bound an MPX seat.
    xi_set_client_pointer(win, kCorePointerDeviceId);
    if (it->second.bg_key_wid != XCB_WINDOW_NONE && it->second.bg_key_wid != win) {
        xi_set_client_pointer(it->second.bg_key_wid, kCorePointerDeviceId);
    }

    if (it->second.accepts_input) {
        set_user_input_focus(win);
    } else if (user_kbd_device_id_ > 3) {
        // Globally Active ICCCM window handles core input focus itself via WM_TAKE_FOCUS;
        // keep lunar-user XI2 keyboard aligned so Chromium/Electron bindings stay consistent.
        xi_set_focus(win, user_kbd_device_id_);
    }
    if (!mpx_invis_cursors_.empty()) {
        hide_mpx_cursors_on_window(it->second.frame);
        hide_mpx_cursors_on_window(win);
    }

    // Strictly AFTER core keyboard leaves `prev` (causing Xorg to emit CoreFocusOut + XI_FocusOut
    // on `prev`), immediately rebind `prev`'s ClientPointer and bounce its virtual MPX master
    // keyboard so background scripts / games (Sober, SDL3, Unity, GLFW, GTK3) immediately regain
    // genuine server FocusIn + XI_FocusIn without disturbing the newly focused foreground window.
    if (prev != XCB_WINDOW_NONE && prev != win) {
        auto pit = clients_.find(prev);
        if (pit != clients_.end() && pit->second.bg_input_active) {
            reassert_bg_input_focus(prev, pit->second);
        }
    }

    if (it->second.supports_take_focus) {
        send_wm_take_focus(win, current_server_time());
    }

    if (ewmh_initialized_) {
        xcb_ewmh_set_active_window(&ewmh_, screen_idx_, win);
    }
    if (stacking_dirty_ && docks_stacked_below_fs_ != XCB_WINDOW_NONE && !it->second.fullscreen) {
        raise_docks();
    }
    update_auto_gamemode();
}

void WindowManager::switch_desktop(uint32_t target) {
    if (target >= num_desktops_ || target == current_desktop_) return;
    if (alt_tab_active_) {
        finish_alt_tab(false);
    }

    const uint32_t prev_desktop = current_desktop_;
    const xcb_window_t prev_raised = raised_window_;
    const xcb_window_t prev_focused = focused_window_;
    if (prev_focused != XCB_WINDOW_NONE) {
        auto pfit = clients_.find(prev_focused);
        if (pfit != clients_.end() && client_on_desktop(pfit->second, prev_desktop) &&
            !pfit->second.minimized) {
            workspace_last_focus_[prev_desktop] = prev_focused;
        }
    }

    current_desktop_ = target;
    stacking_dirty_ = true;
    docks_stacked_below_fs_ = XCB_WINDOW_NONE;
    raised_window_ = XCB_WINDOW_NONE;
    if (prev_raised != XCB_WINDOW_NONE) {
        update_client_click_grab(prev_raised);
    }

    for (xcb_window_t win : client_order_) {
        auto it = clients_.find(win);
        if (it == clients_.end()) continue;
        ClientWindow& cw = it->second;
        if (client_on_desktop(cw, current_desktop_)) {
            if (!cw.minimized && (!cw.mapped || cw.parked_offscreen)) {
                unpark_client_onscreen(win, cw);
                xcb_map_window(conn_, cw.frame);
                cw.mapped = true;
                draw_titlebar(cw);
            }
        } else {
            if (cw.mapped) {
                if (cw.bg_input_active && !cw.minimized) {
                    park_client_offscreen(win, cw);
                } else {
                    xcb_unmap_window(conn_, cw.frame);
                    cw.mapped = false;
                }
            }
        }
    }

    // Restore per-workspace focus history (prefer saved focus on target workspace, else top MRU)
    xcb_window_t new_focus = XCB_WINDOW_NONE;
    auto hist_it = workspace_last_focus_.find(current_desktop_);
    if (hist_it != workspace_last_focus_.end()) {
        auto cit = clients_.find(hist_it->second);
        if (cit != clients_.end() && client_on_desktop(cit->second, current_desktop_) &&
            !cit->second.minimized) {
            new_focus = hist_it->second;
        }
    }
    if (new_focus == XCB_WINDOW_NONE) {
        for (xcb_window_t w : focus_mru_) {
            auto cit = clients_.find(w);
            if (cit != clients_.end() && client_on_desktop(cit->second, current_desktop_) &&
                !cit->second.minimized) {
                new_focus = w;
                break;
            }
        }
    }
    if (new_focus == XCB_WINDOW_NONE) {
        for (auto rit = client_order_.rbegin(); rit != client_order_.rend(); ++rit) {
            auto cit = clients_.find(*rit);
            if (cit != clients_.end() && client_on_desktop(cit->second, current_desktop_) &&
                !cit->second.minimized) {
                new_focus = *rit;
                break;
            }
        }
    }

    if (ewmh_initialized_) {
        xcb_ewmh_set_current_desktop(&ewmh_, screen_idx_, current_desktop_);
    }

    if (new_focus != XCB_WINDOW_NONE) {
        if (new_focus == focused_window_) {
            // Sticky window stayed focused across workspaces; ensure it stays raised
            raise_client(new_focus);
        } else {
            focus_window(new_focus);
            raise_client(new_focus);
        }
    } else {
        focused_window_ = XCB_WINDOW_NONE;
        if (prev_focused != XCB_WINDOW_NONE) {
            update_client_click_grab(prev_focused);
        }
        set_user_input_focus(screen_->root);
        if (ewmh_initialized_) {
            xcb_ewmh_set_active_window(&ewmh_, screen_idx_, XCB_WINDOW_NONE);
        }
        if (prev_focused != XCB_WINDOW_NONE) {
            auto pfit = clients_.find(prev_focused);
            if (pfit != clients_.end() && pfit->second.bg_input_active) {
                reassert_bg_input_focus(prev_focused, pfit->second);
            }
        }
    }
    raise_docks();
    update_occluded_monitors();
    update_auto_gamemode();
    xcb_flush(conn_);
}

void WindowManager::cycle_focus() {
    start_alt_tab(false);
}

int WindowManager::match_client_app_index(xcb_window_t win, const std::string& title) const {
    auto lower_s = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    std::string inst_l;
    std::string cls_l;
    xcb_icccm_get_wm_class_reply_t wm_cls{};
    if (xcb_icccm_get_wm_class_reply(conn_, xcb_icccm_get_wm_class(conn_, win), &wm_cls, nullptr)) {
        if (wm_cls.instance_name) inst_l = lower_s(wm_cls.instance_name);
        if (wm_cls.class_name) cls_l = lower_s(wm_cls.class_name);
        xcb_icccm_get_wm_class_reply_wipe(&wm_cls);
    }
    const std::string title_l = lower_s(title);

    int best_idx = -1;
    int best_score = 0;
    const auto& apps = app_registry_.apps();
    for (size_t i = 0; i < apps.size(); ++i) {
        const auto& a = apps[i];
        int sc = 0;
        const std::string awm = lower_s(a.wm_class);
        const std::string aid = lower_s(a.id);
        const std::string aname = lower_s(a.name);
        if (!cls_l.empty() && !awm.empty() && cls_l == awm) sc = 100;
        else if (!inst_l.empty() && !awm.empty() && inst_l == awm) sc = 95;
        else if (!cls_l.empty() && cls_l == aid) sc = 90;
        else if (!inst_l.empty() && inst_l == aid) sc = 85;
        else if (!cls_l.empty() && !aname.empty() && aname.find(cls_l) != std::string::npos) sc = 65;
        else if (!inst_l.empty() && !aname.empty() && aname.find(inst_l) != std::string::npos) sc = 60;
        else if (!title_l.empty() && !aname.empty() && title_l.find(aname) != std::string::npos) sc = 45;
        if (sc > best_score) {
            best_score = sc;
            best_idx = static_cast<int>(i);
        }
    }
    return best_idx;
}

void WindowManager::destroy_alt_tab() {
    if (alt_tab_active_ && conn_) {
        xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
        xcb_flush(conn_);
    }
    alt_tab_active_ = false;
    alt_tab_list_.clear();
    alt_tab_idx_ = 0;
    if (!conn_) return;
    if (alt_tab_gc_ != XCB_NONE) {
        xcb_free_gc(conn_, alt_tab_gc_);
        alt_tab_gc_ = XCB_NONE;
    }
    if (alt_tab_backbuf_ != XCB_PIXMAP_NONE) {
        xcb_free_pixmap(conn_, alt_tab_backbuf_);
        alt_tab_backbuf_ = XCB_PIXMAP_NONE;
    }
    if (alt_tab_win_ != XCB_WINDOW_NONE) {
        xcb_destroy_window(conn_, alt_tab_win_);
        alt_tab_win_ = XCB_WINDOW_NONE;
    }
    if (alt_tab_cmap_ != XCB_NONE) {
        xcb_free_colormap(conn_, alt_tab_cmap_);
        alt_tab_cmap_ = XCB_NONE;
    }
    alt_tab_w_ = 0;
    alt_tab_h_ = 0;
}

void WindowManager::start_alt_tab(bool reverse) {
    if (alt_tab_active_) {
        step_alt_tab(reverse);
        return;
    }

    // Build MRU list of windows on current workspace (unminimized first, then minimized)
    alt_tab_list_.clear();
    auto push_unique = [&](xcb_window_t w) {
        if (std::find(alt_tab_list_.begin(), alt_tab_list_.end(), w) == alt_tab_list_.end()) {
            alt_tab_list_.push_back(w);
        }
    };
    if (focused_window_ != XCB_WINDOW_NONE) {
        auto fit = clients_.find(focused_window_);
        if (fit != clients_.end() && client_on_desktop(fit->second, current_desktop_) &&
            !fit->second.minimized) {
            push_unique(focused_window_);
        }
    }
    for (xcb_window_t w : focus_mru_) {
        auto it = clients_.find(w);
        if (it != clients_.end() && client_on_desktop(it->second, current_desktop_) &&
            !it->second.minimized) {
            push_unique(w);
        }
    }
    for (auto rit = client_order_.rbegin(); rit != client_order_.rend(); ++rit) {
        auto it = clients_.find(*rit);
        if (it != clients_.end() && client_on_desktop(it->second, current_desktop_) &&
            !it->second.minimized) {
            push_unique(*rit);
        }
    }
    for (auto rit = client_order_.rbegin(); rit != client_order_.rend(); ++rit) {
        auto it = clients_.find(*rit);
        if (it != clients_.end() && client_on_desktop(it->second, current_desktop_) &&
            it->second.minimized) {
            push_unique(*rit);
        }
    }

    if (alt_tab_list_.empty()) return;

    {
        const ParsedShortcut ps = parse_shortcut_spec(settings_.shortcut_cycle_windows);
        uint16_t mod = ps.valid
            ? static_cast<uint16_t>(ps.mods & (XCB_MOD_MASK_1 | XCB_MOD_MASK_4 | XCB_MOD_MASK_CONTROL))
            : static_cast<uint16_t>(XCB_MOD_MASK_1);
        if (mod == 0 && ps.valid && (ps.mods & XCB_MOD_MASK_SHIFT)) {
            mod = XCB_MOD_MASK_SHIFT;
        }
        alt_tab_mod_mask_ = (mod != 0) ? mod : static_cast<uint16_t>(XCB_MOD_MASK_1);
        alt_tab_keysym_ = ps.valid ? ps.keysym : static_cast<xcb_keysym_t>(XK_Tab);
    }

    alt_tab_active_ = true;
    if (alt_tab_list_.size() >= 2) {
        alt_tab_idx_ = reverse ? (alt_tab_list_.size() - 1) : 1;
    } else {
        alt_tab_idx_ = 0;
    }

    const Rect mon = primary_monitor(monitors_).rect;
    const int n_vis = std::min<int>(static_cast<int>(alt_tab_list_.size()), 6);
    const int tile_w = 148;
    const int tile_gap = 12;
    const int pad_x = 20;
    const int desired_w = pad_x * 2 + n_vis * tile_w + std::max(0, n_vis - 1) * tile_gap;
    const uint16_t win_w = static_cast<uint16_t>(std::clamp<int>(desired_w, 260, std::max<int>(260, mon.width - 60)));
    const uint16_t win_h = 192;
    const int16_t win_x = static_cast<int16_t>(mon.x + (static_cast<int>(mon.width) - win_w) / 2);
    const int16_t win_y = static_cast<int16_t>(mon.y + (static_cast<int>(mon.height) - win_h) / 2);

    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    const bool want_argb = compositor_active_ && (argb32_visual_ != XCB_NONE);
    if (alt_tab_win_ != XCB_WINDOW_NONE && ((alt_tab_depth_ == 32) != want_argb)) {
        if (alt_tab_gc_ != XCB_NONE) {
            xcb_free_gc(conn_, alt_tab_gc_);
            alt_tab_gc_ = XCB_NONE;
        }
        if (alt_tab_backbuf_ != XCB_PIXMAP_NONE) {
            xcb_free_pixmap(conn_, alt_tab_backbuf_);
            alt_tab_backbuf_ = XCB_PIXMAP_NONE;
        }
        xcb_destroy_window(conn_, alt_tab_win_);
        alt_tab_win_ = XCB_WINDOW_NONE;
        if (alt_tab_cmap_ != XCB_NONE) {
            xcb_free_colormap(conn_, alt_tab_cmap_);
            alt_tab_cmap_ = XCB_NONE;
        }
        alt_tab_w_ = 0;
        alt_tab_h_ = 0;
    }

    if (alt_tab_win_ == XCB_WINDOW_NONE) {
        const xcb_visualid_t argb_vis = want_argb ? argb32_visual_ : XCB_NONE;
        alt_tab_win_ = xcb_generate_id(conn_);
        const uint32_t ev_mask = XCB_EVENT_MASK_EXPOSURE;
        if (argb_vis != XCB_NONE) {
            alt_tab_depth_ = 32;
            alt_tab_cmap_ = xcb_generate_id(conn_);
            xcb_create_colormap(conn_, XCB_COLORMAP_ALLOC_NONE, alt_tab_cmap_, screen_->root, argb_vis);
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
            const uint32_t vals[] = {0, 0, 1, ev_mask, alt_tab_cmap_};
            xcb_create_window(conn_, 32, alt_tab_win_, screen_->root,
                              win_x, win_y, win_w, win_h, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, argb_vis, mask, vals);
        } else {
            alt_tab_depth_ = screen_->root_depth;
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
            const uint32_t vals[] = {0x141923, 0x334155, 1, ev_mask};
            xcb_create_window(conn_, XCB_COPY_FROM_PARENT, alt_tab_win_, screen_->root,
                              win_x, win_y, win_w, win_h, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, screen_->root_visual, mask, vals);
        }
        const char* title = "lunar-alt-tab";
        if (ewmh_initialized_) {
            xcb_ewmh_set_wm_name(&ewmh_, alt_tab_win_, static_cast<uint32_t>(std::strlen(title)), title);
            xcb_atom_t wtype = ewmh_._NET_WM_WINDOW_TYPE_DIALOG;
            xcb_ewmh_set_wm_window_type(&ewmh_, alt_tab_win_, 1, &wtype);
        }
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, alt_tab_win_,
                            XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                            static_cast<uint32_t>(std::strlen(title)), title);
    }

    if (alt_tab_w_ != win_w || alt_tab_h_ != win_h || alt_tab_backbuf_ == XCB_PIXMAP_NONE) {
        if (alt_tab_gc_ != XCB_NONE) {
            xcb_free_gc(conn_, alt_tab_gc_);
            alt_tab_gc_ = XCB_NONE;
        }
        if (alt_tab_backbuf_ != XCB_PIXMAP_NONE) {
            xcb_free_pixmap(conn_, alt_tab_backbuf_);
            alt_tab_backbuf_ = XCB_PIXMAP_NONE;
        }
        alt_tab_w_ = win_w;
        alt_tab_h_ = win_h;
        alt_tab_backbuf_ = xcb_generate_id(conn_);
        xcb_create_pixmap(conn_, alt_tab_depth_, alt_tab_backbuf_, alt_tab_win_, alt_tab_w_, alt_tab_h_);
        alt_tab_gc_ = xcb_generate_id(conn_);
        uint32_t gc_vals[] = {0};
        xcb_create_gc(conn_, alt_tab_gc_, alt_tab_backbuf_, XCB_GC_GRAPHICS_EXPOSURES, gc_vals);
    }

    const uint32_t cfg_vals[] = {
        static_cast<uint32_t>(static_cast<int32_t>(win_x)),
        static_cast<uint32_t>(static_cast<int32_t>(win_y)),
        alt_tab_w_,
        alt_tab_h_,
        XCB_STACK_MODE_ABOVE
    };
    xcb_configure_window(conn_, alt_tab_win_,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                             XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
                             XCB_CONFIG_WINDOW_STACK_MODE,
                         cfg_vals);
    if (!compositor_active_) {
        apply_rounded_shape(conn_, alt_tab_win_, alt_tab_w_, alt_tab_h_, 12, 0);
    }

    auto grab_ck = xcb_grab_keyboard(conn_, 1, screen_->root, XCB_CURRENT_TIME,
                                     XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
    UniqueMalloc<xcb_grab_keyboard_reply_t> grab_rep(
        xcb_grab_keyboard_reply(conn_, grab_ck, nullptr));
    if (!grab_rep || grab_rep->status != XCB_GRAB_STATUS_SUCCESS) {
        alt_tab_active_ = false;
        destroy_alt_tab();
        xcb_flush(conn_);
        return;
    }

    xcb_map_window(conn_, alt_tab_win_);
    render_alt_tab();
    xcb_flush(conn_);
}

void WindowManager::step_alt_tab(bool reverse) {
    if (!alt_tab_active_ || alt_tab_list_.empty()) return;
    const size_t n = alt_tab_list_.size();
    if (reverse) {
        alt_tab_idx_ = (alt_tab_idx_ + n - 1) % n;
    } else {
        alt_tab_idx_ = (alt_tab_idx_ + 1) % n;
    }
    render_alt_tab();
    xcb_flush(conn_);
}

void WindowManager::finish_alt_tab(bool commit) {
    if (!alt_tab_active_) return;
    xcb_window_t chosen = XCB_WINDOW_NONE;
    if (commit && alt_tab_idx_ < alt_tab_list_.size()) {
        chosen = alt_tab_list_[alt_tab_idx_];
    }
    alt_tab_active_ = false;
    alt_tab_list_.clear();
    alt_tab_idx_ = 0;

    xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
    if (alt_tab_win_ != XCB_WINDOW_NONE) {
        xcb_unmap_window(conn_, alt_tab_win_);
    }

    if (chosen != XCB_WINDOW_NONE && clients_.contains(chosen)) {
        auto& cw = clients_[chosen];
        if (cw.minimized || !cw.mapped) {
            restore_window(chosen);
        } else {
            focus_window(chosen);
            raise_client(chosen);
            raise_docks();
        }
    }
    xcb_flush(conn_);
}

void WindowManager::render_alt_tab() {
    if (!alt_tab_active_ || alt_tab_win_ == XCB_WINDOW_NONE || alt_tab_backbuf_ == XCB_PIXMAP_NONE) return;

    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);
    alt_tab_canvas_.width = alt_tab_w_;
    alt_tab_canvas_.height = alt_tab_h_;
    alt_tab_canvas_.pixels.assign(static_cast<size_t>(alt_tab_w_) * alt_tab_h_, 0x141923);

    // Subtle glass header sheen & outer border
    fill_rect_alpha(alt_tab_canvas_, 0, 0, alt_tab_w_, 34, 0xffffff, 0.035f);
    fill_rect_alpha(alt_tab_canvas_, 14, 34, static_cast<int>(alt_tab_w_) - 28, 1, 0xffffff, 0.08f);
    stroke_rounded_rect_aa(alt_tab_canvas_, 0.5f, 0.5f,
                           static_cast<float>(alt_tab_w_ - 1),
                           static_cast<float>(alt_tab_h_ - 1),
                           11.5f, 1.0f, 0x334155, 0.88f);

    const std::string hdr = "Workspace " + std::to_string(current_desktop_ + 1) + "  ·  Switch Window";
    if (has_title_font_) {
        title_font_.draw_text(alt_tab_canvas_, 18, 22, hdr, 11, 0x94a3b8);
        const std::string hint = "Alt+Tab / Esc";
        const int hw = title_font_.measure_text(hint, 10);
        title_font_.draw_text(alt_tab_canvas_, static_cast<int>(alt_tab_w_) - hw - 18, 22, hint, 10, 0x64748b);
    }

    const int n_total = static_cast<int>(alt_tab_list_.size());
    const int n_vis = std::min<int>(n_total, 6);
    int start_idx = 0;
    if (n_total > n_vis) {
        start_idx = std::clamp<int>(static_cast<int>(alt_tab_idx_) - n_vis / 2, 0, n_total - n_vis);
    }

    const int tile_gap = 12;
    const int pad_x = 20;
    const int avail_w = std::max(100, static_cast<int>(alt_tab_w_) - pad_x * 2 - std::max(0, n_vis - 1) * tile_gap);
    const int tile_w = std::min(148, avail_w / std::max(1, n_vis));
    const int tile_h = 110;
    const int total_row_w = n_vis * tile_w + std::max(0, n_vis - 1) * tile_gap;
    const int row_x0 = (static_cast<int>(alt_tab_w_) - total_row_w) / 2;
    const int row_y = 44;

    std::string selected_title;
    for (int i = 0; i < n_vis; ++i) {
        const size_t idx = static_cast<size_t>(start_idx + i);
        const xcb_window_t w = alt_tab_list_[idx];
        auto it = clients_.find(w);
        if (it == clients_.end()) continue;
        const ClientWindow& cw = it->second;
        const bool selected = (idx == alt_tab_idx_);
        if (selected) selected_title = cw.title.empty() ? "Untitled Window" : cw.title;

        const int tx = row_x0 + i * (tile_w + tile_gap);
        fill_rounded_rect_aa(alt_tab_canvas_, static_cast<float>(tx), static_cast<float>(row_y),
                             static_cast<float>(tile_w), static_cast<float>(tile_h),
                             10.0f, selected ? acc_fill : 0xffffff, selected ? 0.42f : 0.055f);
        stroke_rounded_rect_aa(alt_tab_canvas_, static_cast<float>(tx) + 0.5f,
                               static_cast<float>(row_y) + 0.5f,
                               static_cast<float>(tile_w - 1), static_cast<float>(tile_h - 1),
                               9.5f, selected ? 1.8f : 1.0f,
                               selected ? acc : 0x334155, selected ? 0.96f : 0.45f);

        // App icon (48x48 centered)
        const int icon_sz = 48;
        const int icon_x = tx + (tile_w - icon_sz) / 2;
        const int icon_y = row_y + 14;
        const int app_idx = match_client_app_index(w, cw.title);
        if (app_idx >= 0 && static_cast<size_t>(app_idx) < app_registry_.apps().size()) {
            app_registry_.draw_app_icon(alt_tab_canvas_, app_registry_.apps()[static_cast<size_t>(app_idx)],
                                        icon_x, icon_y, icon_sz, title_font_);
        } else {
            fill_rounded_rect_aa(alt_tab_canvas_, static_cast<float>(icon_x), static_cast<float>(icon_y),
                                 static_cast<float>(icon_sz), static_cast<float>(icon_sz),
                                 12.0f, selected ? acc : 0x334155, selected ? 0.35f : 0.55f);
            std::string ch = cw.title.empty() ? "W" : cw.title.substr(0, 1);
            ch[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(ch[0])));
            if (has_title_font_) {
                const int cw_px = title_font_.measure_text(ch, 20);
                title_font_.draw_text(alt_tab_canvas_, icon_x + (icon_sz - cw_px) / 2,
                                      icon_y + 32, ch, 20, 0xf8fafc);
            }
        }

        // Window title under icon
        if (has_title_font_) {
            const std::string lbl = title_font_.ellipsize_text(
                cw.title.empty() ? "Window" : cw.title, 11, tile_w - 14);
            const int lw = title_font_.measure_text(lbl, 11);
            title_font_.draw_text(alt_tab_canvas_, tx + std::max(6, (tile_w - lw) / 2),
                                  row_y + 84, lbl, 11, selected ? 0xffffff : 0xcbd5e1);
            if (cw.minimized || cw.desktop == kStickyDesktop) {
                const std::string tag = cw.minimized ? "Minimized" : "Pinned";
                const int tw = title_font_.measure_text(tag, 9);
                title_font_.draw_text(alt_tab_canvas_, tx + std::max(6, (tile_w - tw) / 2),
                                      row_y + 100, tag, 9, cw.minimized ? 0x94a3b8 : acc);
            }
        }
    }

    // Bottom full-title bar for highlighted window
    if (has_title_font_ && !selected_title.empty()) {
        const std::string full_lbl = title_font_.ellipsize_text(selected_title, 12, static_cast<int>(alt_tab_w_) - 36);
        const int fw = title_font_.measure_text(full_lbl, 12);
        title_font_.draw_text(alt_tab_canvas_, (static_cast<int>(alt_tab_w_) - fw) / 2,
                              static_cast<int>(alt_tab_h_) - 14, full_lbl, 12, 0xf8fafc);
    }

    if (alt_tab_depth_ == 32) {
        alt_tab_argb_buf_.resize(alt_tab_canvas_.pixels.size());
        constexpr uint32_t kAlpha = 232u;
        for (size_t i = 0; i < alt_tab_canvas_.pixels.size(); ++i) {
            const uint32_t p = alt_tab_canvas_.pixels[i];
            const uint32_t r = (((p >> 16) & 0xFFu) * kAlpha + 127u) / 255u;
            const uint32_t g = (((p >> 8) & 0xFFu) * kAlpha + 127u) / 255u;
            const uint32_t b = ((p & 0xFFu) * kAlpha + 127u) / 255u;
            alt_tab_argb_buf_[i] = (kAlpha << 24) | (r << 16) | (g << 8) | b;
        }
        xcb_put_image(conn_, XCB_IMAGE_FORMAT_Z_PIXMAP, alt_tab_backbuf_, alt_tab_gc_,
                      alt_tab_w_, alt_tab_h_, 0, 0, 0, 32,
                      static_cast<uint32_t>(alt_tab_argb_buf_.size() * sizeof(uint32_t)),
                      reinterpret_cast<const uint8_t*>(alt_tab_argb_buf_.data()));
    } else {
        upload_pixels_to_drawable(conn_, screen_, alt_tab_backbuf_, alt_tab_gc_,
                                  alt_tab_w_, alt_tab_h_, alt_tab_canvas_.pixels);
    }
    xcb_copy_area(conn_, alt_tab_backbuf_, alt_tab_win_, alt_tab_gc_,
                  0, 0, 0, 0, alt_tab_w_, alt_tab_h_);
}

void WindowManager::close_window(xcb_window_t win) {
    if (client_supports_protocol(conn_, win, wm_protocols_atom_, wm_delete_window_atom_)) {
        xcb_client_message_event_t msg{};
        msg.response_type = XCB_CLIENT_MESSAGE;
        msg.format = 32;
        msg.window = win;
        msg.type = wm_protocols_atom_;
        msg.data.data32[0] = wm_delete_window_atom_;
        msg.data.data32[1] = XCB_CURRENT_TIME;
        xcb_send_event(conn_, 0, win, XCB_EVENT_MASK_NO_EVENT,
                       reinterpret_cast<const char*>(&msg));
        xcb_flush(conn_);
        return;
    }

    xcb_kill_client(conn_, win);
    xcb_flush(conn_);
}

void WindowManager::update_client_list() {
    if (!ewmh_initialized_) return;
    const uint32_t count = static_cast<uint32_t>(client_order_.size());
    xcb_ewmh_set_client_list(&ewmh_, screen_idx_, count,
                             count > 0 ? client_order_.data() : nullptr);
    const uint32_t stack_count = static_cast<uint32_t>(stacking_order_.size());
    xcb_ewmh_set_client_list_stacking(&ewmh_, screen_idx_, stack_count,
                                      stack_count > 0 ? stacking_order_.data() : nullptr);
}

namespace {

xcb_window_t query_live_panel_window(xcb_connection_t* conn, xcb_window_t root, xcb_atom_t panel_atom) {
    if (!conn || root == XCB_WINDOW_NONE || panel_atom == XCB_ATOM_NONE) {
        return XCB_WINDOW_NONE;
    }
    auto cookie = xcb_get_property(conn, 0, root, panel_atom, XCB_ATOM_WINDOW, 0, 1);
    UniqueMalloc<xcb_get_property_reply_t> reply(
        xcb_get_property_reply(conn, cookie, nullptr));
    if (!reply || xcb_get_property_value_length(reply.get()) < 4) {
        return XCB_WINDOW_NONE;
    }
    const xcb_window_t panel_win = *static_cast<const xcb_window_t*>(
        xcb_get_property_value(reply.get()));
    if (panel_win == XCB_WINDOW_NONE) {
        return XCB_WINDOW_NONE;
    }
    auto attr_cookie = xcb_get_window_attributes(conn, panel_win);
    UniqueMalloc<xcb_get_window_attributes_reply_t> attr(
        xcb_get_window_attributes_reply(conn, attr_cookie, nullptr));
    return attr ? panel_win : static_cast<xcb_window_t>(XCB_WINDOW_NONE);
}

} // namespace

bool WindowManager::is_panel_alive() {
    return query_live_panel_window(conn_,
                                   screen_ ? screen_->root : static_cast<xcb_window_t>(XCB_WINDOW_NONE),
                                   lunar_panel_win_atom_) != XCB_WINDOW_NONE;
}

void WindowManager::ensure_panel_alive() {
    if (!running_ || restart_requested_) return;

    std::error_code ec;
    const std::string lock_path = "/tmp/lunar-restarting-" + display_tag_ + ".lock";
    if (std::filesystem::exists(lock_path, ec)) return;

    const std::time_t now = std::time(nullptr);
    if (now - last_panel_spawn_time_ < 3) return;
    last_panel_spawn_time_ = now;

    const std::filesystem::path self_exe(resolve_self_exe_path("/usr/bin/lunar-wm"));
    const std::filesystem::path sibling = self_exe.parent_path() / "lunar-panel";
    std::string panel_bin = "lunar-panel";
    if (std::filesystem::exists(sibling, ec)) {
        panel_bin = sibling.string();
    } else if (std::filesystem::exists("/usr/bin/lunar-panel", ec)) {
        panel_bin = "/usr/bin/lunar-panel";
    }

    const char* xephyr = std::getenv("LUNAR_XEPHYR");
    const bool is_xephyr = (xephyr && *xephyr == '1');
    const std::string uid_s = std::to_string(getuid());
    const std::string log_path = is_xephyr
        ? ("/tmp/lunar-x2-panel-" + uid_s + ".log")
        : ("/tmp/lunar-panel-" + uid_s + ".log");

    std::cout << "lunar-wm: panel missing, respawning " << panel_bin << '\n';
    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        const int devnull_fd = open("/dev/null", O_RDONLY);
        if (devnull_fd >= 0) {
            dup2(devnull_fd, STDIN_FILENO);
            if (devnull_fd > STDERR_FILENO) close(devnull_fd);
        }
        const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log_fd >= 0) {
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            if (log_fd > STDERR_FILENO) close(log_fd);
        }
        if (const char* home = std::getenv("HOME"); home && *home) {
            if (chdir(home) != 0) {
                // ignore if directory missing
            }
        }
        const char* argv[] = {panel_bin.c_str(), nullptr};
        execvp(argv[0], const_cast<char* const*>(argv));
        _exit(127);
    }
    if (pid > 0) {
        const std::string pid_path = is_xephyr
            ? ("/tmp/lunar-de-x2-" + uid_s + ".pids")
            : ("/tmp/lunar-de-pids-" + uid_s + ".txt");
        std::ofstream pid_out(pid_path, std::ios::app);
        if (pid_out) {
            pid_out << pid << '\n';
        }
    }
}

void WindowManager::ensure_compositor_alive() {
    if (!running_ || restart_requested_) return;

    std::error_code ec;
    const std::string lock_path = "/tmp/lunar-restarting-" + display_tag_ + ".lock";
    if (std::filesystem::exists(lock_path, ec)) return;

    const std::time_t now = std::time(nullptr);
    if (now - last_picom_spawn_time_ < 5) return;
    if (picom_spawn_attempts_ >= 6) return;
    last_picom_spawn_time_ = now;
    ++picom_spawn_attempts_;

    const std::filesystem::path self_exe(resolve_self_exe_path("/usr/bin/lunar-wm"));
    const std::filesystem::path dev_conf = self_exe.parent_path().parent_path() / "config" / "picom.conf";
    std::string conf_path;
    for (const auto& cand : {
             dev_conf,
             std::filesystem::path("/usr/share/lunar-de/config/picom.conf"),
             std::filesystem::path("/usr/local/share/lunar-de/config/picom.conf"),
         }) {
        if (std::filesystem::exists(cand, ec)) {
            conf_path = cand.string();
            break;
        }
    }
    if (conf_path.empty()) return;

    const char* xephyr = std::getenv("LUNAR_XEPHYR");
    const bool is_xephyr = (xephyr && *xephyr == '1');
    const bool force_xrender = is_xephyr || (picom_spawn_attempts_ >= 2);
    const std::string uid_s = std::to_string(getuid());
    const std::string log_path = is_xephyr
        ? ("/tmp/lunar-x2-picom-" + uid_s + ".log")
        : ("/tmp/lunar-picom-" + uid_s + ".log");

    std::cout << "lunar-wm: compositor missing, respawning picom (" << conf_path << ")\n";
    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        const int devnull_fd = open("/dev/null", O_RDONLY);
        if (devnull_fd >= 0) {
            dup2(devnull_fd, STDIN_FILENO);
            if (devnull_fd > STDERR_FILENO) close(devnull_fd);
        }
        const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log_fd >= 0) {
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            if (log_fd > STDERR_FILENO) close(log_fd);
        }
        if (force_xrender) {
            const char* argv[] = {"picom", "--config", conf_path.c_str(),
                                  "--backend", "xrender", "--no-vsync", nullptr};
            execvp(argv[0], const_cast<char* const*>(argv));
        } else {
            const char* argv[] = {"picom", "--config", conf_path.c_str(), nullptr};
            execvp(argv[0], const_cast<char* const*>(argv));
        }
        _exit(127);
    }
    if (pid > 0) {
        const std::string pid_path = is_xephyr
            ? ("/tmp/lunar-de-x2-" + uid_s + ".pids")
            : ("/tmp/lunar-de-pids-" + uid_s + ".txt");
        std::ofstream pid_out(pid_path, std::ios::app);
        if (pid_out) {
            pid_out << pid << '\n';
        }
    }
}

void WindowManager::send_panel_action(uint32_t action, uint32_t arg1, uint32_t arg2) {
    if (lunar_panel_win_atom_ == XCB_ATOM_NONE || lunar_panel_action_atom_ == XCB_ATOM_NONE) {
        return;
    }
    const xcb_window_t panel_win = query_live_panel_window(
        conn_, screen_ ? screen_->root : static_cast<xcb_window_t>(XCB_WINDOW_NONE), lunar_panel_win_atom_);
    if (panel_win == XCB_WINDOW_NONE) {
        ensure_panel_alive();
        return;
    }

    xcb_client_message_event_t msg{};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = panel_win;
    msg.type = lunar_panel_action_atom_;
    msg.data.data32[0] = action;
    msg.data.data32[1] = arg1;
    msg.data.data32[2] = arg2;
    xcb_send_event(conn_, 0, panel_win, XCB_EVENT_MASK_NO_EVENT,
                   reinterpret_cast<const char*>(&msg));
    xcb_flush(conn_);
}

namespace {

void build_x11_app_env(std::vector<std::string>& storage, std::vector<char*>& envp) {
    static constexpr std::array<const char*, 7> kUnsetKeys = {
        "WAYLAND_DISPLAY",
        "SESSION_MANAGER",
        "GNOME_DESKTOP_SESSION_ID",
        "GNOME_SHELL_SESSION_MODE",
        "GTK_MODULES",
        "GTK3_MODULES",
        "GIO_USE_VFS",
    };
    static constexpr std::array<std::pair<const char*, const char*>, 13> kForceSet = {{
        {"GDK_BACKEND", "x11"},
        {"QT_QPA_PLATFORM", "xcb"},
        {"SDL_VIDEODRIVER", "x11"},
        {"SDL_VIDEO_DRIVER", "x11"},
        {"SDL_MOUSE_FOCUS_CLICKTHROUGH", "1"},
        {"CLUTTER_BACKEND", "x11"},
        {"ELECTRON_OZONE_PLATFORM_HINT", "x11"},
        {"GTK_USE_PORTAL", "0"},
        {"NO_AT_BRIDGE", "0"},
        {"GTK_A11Y", "atspi"},
        {"QT_ACCESSIBILITY", "1"},
        {"ACCESSIBILITY_ENABLED", "1"},
        {"XDG_CURRENT_DESKTOP", "LunarDE"},
    }};

    auto key_matches = [](const char* entry, const char* key) -> bool {
        const size_t klen = std::strlen(key);
        return std::strncmp(entry, key, klen) == 0 && entry[klen] == '=';
    };

    storage.clear();
    envp.clear();
    bool has_webkit_dmabuf = false;
    if (environ) {
        for (char** ep = environ; *ep != nullptr; ++ep) {
            const char* entry = *ep;
            bool drop = false;
            for (const char* uk : kUnsetKeys) {
                if (key_matches(entry, uk)) {
                    drop = true;
                    break;
                }
            }
            if (!drop) {
                for (const auto& kv : kForceSet) {
                    if (key_matches(entry, kv.first)) {
                        drop = true;
                        break;
                    }
                }
            }
            if (!drop) {
                if (key_matches(entry, "WEBKIT_DISABLE_DMABUF_RENDERER")) {
                    has_webkit_dmabuf = true;
                }
                storage.emplace_back(entry);
            }
        }
    }
    for (const auto& kv : kForceSet) {
        std::string entry(kv.first);
        entry.push_back('=');
        entry.append(kv.second);
        storage.push_back(std::move(entry));
    }
    if (!has_webkit_dmabuf && has_nvidia_gpu()) {
        storage.emplace_back("WEBKIT_DISABLE_DMABUF_RENDERER=1");
    }
    envp.reserve(storage.size() + 1);
    for (auto& s : storage) {
        envp.push_back(s.data());
    }
    envp.push_back(nullptr);
}

} // namespace

void WindowManager::spawn_gamemode(bool enable, const std::string& game_class) {
    std::error_code ec;
    const std::filesystem::path self_exe(resolve_self_exe_path("/usr/bin/lunar-wm"));
    const std::filesystem::path exe_dir = self_exe.parent_path();
    std::string resolved = "lunar-gamemode";
    const std::array<std::filesystem::path, 3> candidates = {
        exe_dir / "lunar-gamemode",
        exe_dir / ".." / "scripts" / "lunar-gamemode",
        std::filesystem::path("/usr/bin/lunar-gamemode"),
    };
    for (const auto& cand : candidates) {
        if (std::filesystem::exists(cand, ec)) {
            resolved = cand.lexically_normal().string();
            break;
        }
    }

    std::string action = enable ? "on" : "off";
    std::string auto_flag = "--auto";
    std::string cls_flag = "--game-class";
    std::string cls_val = game_class;
    std::vector<std::string> env_storage;
    std::vector<char*> env_ptrs;
    build_x11_app_env(env_storage, env_ptrs);
    char* const* envp = env_ptrs.data();

    char* const argv_on[] = {resolved.data(), action.data(), auto_flag.data(),
                             cls_flag.data(), cls_val.data(), nullptr};
    char* const argv_off[] = {resolved.data(), action.data(), auto_flag.data(), nullptr};
    char* const* argv = (enable && !cls_val.empty()) ? argv_on : argv_off;

    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        close_range(3u, ~0u, 0);
        execvpe(argv[0], argv, envp);
        std::string fb = "lunar-gamemode";
        char* const fb_on[] = {fb.data(), action.data(), auto_flag.data(),
                               cls_flag.data(), cls_val.data(), nullptr};
        char* const fb_off[] = {fb.data(), action.data(), auto_flag.data(), nullptr};
        execvpe(fb.data(), (enable && !cls_val.empty()) ? fb_on : fb_off, envp);
        _exit(127);
    }
}

void WindowManager::spawn_lunar_tool(const char* tool_name, const char* arg) {
    if (!tool_name || !*tool_name) return;
    std::error_code ec;
    const std::filesystem::path self_exe(resolve_self_exe_path("/usr/bin/lunar-wm"));
    const std::filesystem::path exe_dir = self_exe.parent_path();
    std::string resolved = tool_name;
    const std::array<std::filesystem::path, 3> candidates = {
        exe_dir / tool_name,
        exe_dir / ".." / "scripts" / tool_name,
        std::filesystem::path("/usr/bin") / tool_name,
    };
    for (const auto& cand : candidates) {
        if (std::filesystem::exists(cand, ec)) {
            resolved = cand.lexically_normal().string();
            break;
        }
    }

    std::string tool_str(tool_name);
    std::string arg_str = (arg && *arg) ? std::string(arg) : std::string{};
    std::vector<std::string> env_storage;
    std::vector<char*> env_ptrs;
    build_x11_app_env(env_storage, env_ptrs);
    char* const* envp = env_ptrs.data();
    char* const argv_res[] = {
        resolved.data(),
        arg_str.empty() ? nullptr : arg_str.data(),
        nullptr
    };
    char* const argv_fb[] = {
        tool_str.data(),
        arg_str.empty() ? nullptr : arg_str.data(),
        nullptr
    };

    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        close_range(3u, ~0u, 0);
        execvpe(argv_res[0], argv_res, envp);
        execvpe(argv_fb[0], argv_fb, envp);
        _exit(127);
    }
}

void WindowManager::spawn_terminal() {
    std::error_code ec;
    const std::filesystem::path self_exe(resolve_self_exe_path("/usr/bin/lunar-wm"));
    const std::filesystem::path exe_dir = self_exe.parent_path();
    std::string term_path;
    const std::array<std::filesystem::path, 4> candidates = {
        exe_dir / "lunar-terminal",
        exe_dir / ".." / "scripts" / "lunar-terminal",
        std::filesystem::path("/usr/local/bin/lunar-terminal"),
        std::filesystem::path("/usr/bin/lunar-terminal"),
    };
    for (const auto& cand : candidates) {
        if (std::filesystem::exists(cand, ec) && access(cand.c_str(), X_OK) == 0) {
            term_path = cand.lexically_normal().string();
            break;
        }
    }

    std::vector<std::string> env_storage;
    std::vector<char*> env_ptrs;
    build_x11_app_env(env_storage, env_ptrs);
    char* const* envp = env_ptrs.data();
    const bool has_term_path = !term_path.empty();
    char* const argv_lunar[] = {has_term_path ? term_path.data() : nullptr, nullptr};
    char cmd_lunar[] = "lunar-terminal";
    char cmd_primary[] = "x-terminal-emulator";
    char cmd_fallback[] = "gnome-terminal";
    char* const argv_lunar_path[] = {cmd_lunar, nullptr};
    char* const argv_primary[] = {cmd_primary, nullptr};
    char* const argv_fallback[] = {cmd_fallback, nullptr};

    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        close_range(3u, ~0u, 0);
        if (has_term_path) {
            execvpe(argv_lunar[0], argv_lunar, envp);
        }
        execvpe(argv_lunar_path[0], argv_lunar_path, envp);
        execvpe(argv_primary[0], argv_primary, envp);
        execvpe(argv_fallback[0], argv_fallback, envp);
        _exit(127);
    }
}

} // namespace lunar
