#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

#include <xcb/xcb.h>
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_keysyms.h>

#include "common/background_apps.hpp"
#include "common/desktop_apps.hpp"
#include "common/image_utils.hpp"
#include "common/notify_ipc.hpp"
#include "common/settings.hpp"
#include "common/xcb_utils.hpp"

namespace lunar {

class Panel {
public:
    Panel() = default;
    ~Panel();

    Panel(const Panel&) = delete;
    Panel& operator=(const Panel&) = delete;

    bool init(const char* display_name = nullptr);
    int run();
    void request_quit() noexcept { running_ = false; }

private:
    enum class PopupKind {
        None,
        AppMenu,
        GnomeAppGrid,
        QuickSettings,
        ContextMenu,
        WallpaperPicker,
        GeminiLive,
        BackgroundApps,
        NotificationCenter,
        Appearance,
        RunDialog,
        RunHelp,
        PowerMenu,
        SystemTray
    };
    enum class BarLayout { TopBar, Taskbar, TaskbarTop, FloatingDock, ClassicBottom, CompactBottom };
    enum class TaskDragKind { None, Pinned, Task };

    struct ContextMenuItem {
        std::string label;
        std::string action;
        bool separator_before = false;
        bool danger = false;
    };

    struct DesktopCtxHint {
        bool valid = false;
        int col = -1;
        int row = -1;
        bool has_item = false;
        std::string kind;
        std::string key;
        std::string name;
        std::string path;
        std::string app_id;
    };

    struct TaskbarCtxTarget {
        bool valid = false;
        bool has_app = false;
        DesktopApp app;
        xcb_window_t window = XCB_WINDOW_NONE;
        std::string wm_instance;
        std::string wm_class;
        std::string title;
    };

    bool is_taskbar_style() const noexcept {
        return bar_layout_ == BarLayout::Taskbar || bar_layout_ == BarLayout::TaskbarTop ||
               bar_layout_ == BarLayout::FloatingDock;
    }
    bool is_bottom_bar() const noexcept {
        return bar_layout_ == BarLayout::Taskbar || bar_layout_ == BarLayout::FloatingDock ||
               bar_layout_ == BarLayout::ClassicBottom || bar_layout_ == BarLayout::CompactBottom;
    }
    bool is_floating_dock() const noexcept {
        return bar_layout_ == BarLayout::FloatingDock;
    }

    struct RunSuggestion {
        std::string kind;     // calc, action, app, shell, web, path
        std::string badge;
        std::string title;
        std::string subtitle;
        std::string payload;
        int app_index = -1;
    };

    struct PaletteItem {
        std::string kind;     // calc, unit, window, gemini, emoji, clip, cursor, pip, profile, gamemode, sync, script
        std::string badge;
        std::string title;
        std::string subtitle;
        std::string payload;
        xcb_window_t window = XCB_WINDOW_NONE;
    };

    struct AppAudioStream {
        int index = -1;
        std::string name;
        int volume = 100;
        bool muted = false;
    };

    struct LiveStatus {
        std::string status = "listening"; // needs_key, listening, connecting, live, speaking, paused, error
        bool wake_enabled = true;
        bool vision_enabled = false;
        std::string user_text;
        std::string model_text;
        std::string agy_status;
        std::string active_tool;
        std::string error;
    };

    struct QuickStatus {
        int volume_pct = 70;
        bool muted = false;
        bool wifi_enabled = true;
        bool wifi_connected = false;
        std::string wifi_name = "Wi-Fi";
        std::string power_label = "AC Power";
        bool media_active = false;
        bool media_playing = false;
        std::string media_player;
        std::string media_title;
        std::string media_artist;
    };

    struct TrayItem {
        std::string service;
        std::string path;
        std::string id;
        std::string title;
        std::string icon;
        std::string icon_path;
        int16_t x1 = 0;
        int16_t x2 = 0;
    };

    struct TaskItem {
        xcb_window_t window = XCB_WINDOW_NONE;
        std::string title;
        std::string wm_instance;
        std::string wm_class;
        bool minimized = false;
        int pinned_idx = -1;
        int16_t x1 = 0;
        int16_t x2 = 0;
    };

    struct PinnedItem {
        DesktopApp app;
        int16_t x1 = 0;
        int16_t x2 = 0;
        std::vector<xcb_window_t> running_windows;
        bool has_active = false;
        bool all_minimized = false;
    };

    struct GnomeLayout {
        int top_bar_h = 38;
        int search_x = 0;
        int search_y = 48;
        int search_w = 420;
        int search_h = 42;
        int cat_y = 104;
        int cat_h = 28;
        int grid_x = 0;
        int grid_y = 150;
        int grid_w = 0;
        int grid_h = 0;
        int cols = 5;
        int rows = 3;
        int per_page = 15;
        int cell_w = 172;
        int cell_h = 146;
        int icon_sz = 52;
        int dots_y = 600;
        int dock_x = 0;
        int dock_y = 630;
        int dock_w = 320;
        int dock_h = 66;
        int dock_slot = 54;
        int dock_icon = 42;
    };

    GnomeLayout compute_gnome_layout() const;

    void compute_bar_geometry(const Rect& mon, BarLayout layout,
                              int16_t& out_x, int16_t& out_y,
                              uint16_t& out_w, uint16_t& out_h) const noexcept;
    const char* layout_display_name(BarLayout layout) const noexcept;
    void apply_panel_window_geometry();
    void sync_taskbar_visibility();
    bool is_taskbar_hidden() const noexcept { return settings_.effective_hide_taskbar(); }
    void rebuild_background_strip(bool animate = false, bool refresh_live_wp = true);
    void send_wm_action(uint32_t action, uint32_t arg1 = 0);
    void send_wm_reload_wallpaper();
    void reload_settings();
    void reload_pins();
    void create_window_and_gc();
    void create_popup_window();
    void recreate_backbuffer();
    void publish_dock_properties();
    void set_popup_wm_name(const char* name);

    void handle_event(xcb_generic_event_t* event);
    void on_property_notify(const xcb_property_notify_event_t* ev);
    void on_configure_notify(const xcb_configure_notify_event_t* ev);
    void recheck_primary_monitor();
    void on_button_press(const xcb_button_press_event_t* ev);
    void on_button_release(const xcb_button_release_event_t* ev);
    void on_motion_notify(const xcb_motion_notify_event_t* ev);
    void on_key_press(const xcb_key_press_event_t* ev);
    void on_key_release(const xcb_key_release_event_t* ev);
    void on_client_message(const xcb_client_message_event_t* ev);

    void open_popup(PopupKind kind, int16_t anchor_x = 0, int16_t anchor_y = 0);
    void close_popup();
    bool acquire_popup_keyboard_grab();
    int compute_popup_hover_id(int16_t x, int16_t y) const;
    bool has_active_popup_animation() const noexcept;
    bool step_popup_animations(float dt);
    void ensure_gnome_backdrop();
    void set_gnome_page(int next_page);
    void redraw_popup();
    void draw_app_menu();
    void draw_gnome_app_grid();
    void draw_gnome_app_grid_page(const GnomeLayout& gl, int page, int offset_x,
                                  int y_shift, int clip_x0, int clip_x1);
    void draw_quick_settings();
    void draw_context_menu();
    void draw_wallpaper_picker();
    void draw_gemini_live();
    void draw_background_apps();
    void draw_notification_center();
    void draw_appearance();
    void draw_run_dialog();
    void draw_run_help();
    void draw_power_menu();
    void draw_system_tray();

    void handle_popup_button_press(const xcb_button_press_event_t* ev);
    void handle_app_menu_click(int16_t x, int16_t y, uint8_t button);
    void handle_gnome_app_grid_click(int16_t x, int16_t y, uint8_t button);
    void handle_gnome_app_grid_key(const xcb_key_press_event_t* ev, xcb_keysym_t ks);
    void handle_quick_settings_click(int16_t x, int16_t y, uint8_t button);
    void handle_context_menu_click(int16_t x, int16_t y);
    void handle_wallpaper_picker_click(int16_t x, int16_t y, uint8_t button);
    void handle_gemini_live_click(int16_t x, int16_t y, uint8_t button);
    void handle_background_apps_click(int16_t x, int16_t y, uint8_t button, uint16_t state);
    void handle_notification_center_click(int16_t x, int16_t y, uint8_t button);
    void handle_appearance_click(int16_t x, int16_t y, uint8_t button);
    void handle_run_dialog_click(int16_t x, int16_t y, uint8_t button);
    void handle_run_help_click(int16_t x, int16_t y, uint8_t button);
    void handle_power_menu_click(int16_t x, int16_t y, uint8_t button);
    void handle_system_tray_click(int16_t x, int16_t y, uint8_t button, int16_t root_x, int16_t root_y);
    bool refresh_tray_items();
    void send_set_num_desktops(uint32_t count);

    void connect_notify_daemon();
    bool flush_notify_tx();
    bool poll_notify_ipc();
    void init_inotify();
    void poll_inotify();
    void send_notify_command(const std::string& json_line);
    int compute_notif_card_height(const NotifyItem& n) const;
    int compute_notif_max_scroll() const;
    void execute_run_command(const std::string& raw);
    void execute_run_suggestion(const RunSuggestion& s);
    void load_run_history();
    void append_run_history(const std::string& cmd);
    void update_run_suggestions();
    void power_off_system();
    void restart_and_update_lunar();
    void load_bar_layout();
    void set_bar_layout(BarLayout layout);
    bool refresh_live_status(bool force = false);
    void ensure_gemini_live_daemon_running();
    void send_live_command(const char* cmd);
    void save_gemini_api_key(const std::string& key);
    void refresh_background_apps();
    void update_filtered_apps();
    void update_palette_items();
    void execute_palette_item(const PaletteItem& item);
    void update_filtered_wallpapers();
    void apply_selected_wallpaper(const std::string& path, bool refresh_live_wp = true);
    void advance_cycle_wallpaper(bool refresh_live_wp = true);
    const ImageBuffer& get_wallpaper_thumb(const std::string& path);

    void refresh_quick_status();
    void set_system_volume(int pct);
    void toggle_system_mute();
    void set_app_stream_volume(size_t stream_pos, int pct);
    void toggle_app_stream_mute(size_t stream_pos);
    void resize_quick_settings_for_mixer();
    void toggle_wifi();

    void refresh_active_window();
    void refresh_client_list();
    void refresh_current_desktop();
    void send_switch_desktop(uint32_t target);
    void send_toggle_minimize(xcb_window_t win);
    void send_activate_window(xcb_window_t win);
    void send_close_window(xcb_window_t win);
    void send_wm_exit();
    void send_wm_reload_desktop_icons();
    std::string read_window_title(xcb_window_t win) const;
    void read_window_wm_class(xcb_window_t win, std::string& out_instance,
                              std::string& out_class) const;
    static int match_task_to_pin_score(const TaskItem& task, const DesktopApp& pin);
    void bind_tasks_to_pins();
    void rebind_task_pins() { bind_tasks_to_pins(); }
    void activate_pinned_item(const PinnedItem& pin, bool shift_held);
    static std::string current_display_tag();
    DesktopCtxHint read_desktop_context_hint() const;
    void clear_desktop_context_hint() const;
    void build_context_menu_items();
    bool refresh_recording_status();
    int status_left_edge() const noexcept {
        int left = (recording_active_ && rec_hit_min_x_ > 0) ? rec_hit_min_x_ : bg_hit_min_x_;
        if (sni_arrow_max_x_ >= sni_arrow_min_x_ && sni_arrow_min_x_ > 0) {
            left = std::min<int>(left, sni_arrow_min_x_);
        }
        return left;
    }
    std::string format_clock() const;

    void draw_status_icons(int right_edge_x);
    void redraw();
    void spawn_command(const char* cmd);
    void spawn_terminal();
    void spawn_display_settings();
    void spawn_lunar_settings(const char* extra_arg = nullptr);
    void spawn_lunar_capture(const char* mode);

    struct QuickAsyncState {
        std::mutex mtx;
        std::atomic<bool> pending{false};
        std::atomic<bool> ready{false};
        std::atomic<uint64_t> gen{0};
        uint64_t result_gen = 0;
        QuickStatus result;
        std::vector<AppAudioStream> streams;
    };

    xcb_connection_t* conn_ = nullptr;
    int screen_idx_ = 0;
    xcb_screen_t* screen_ = nullptr;
    mutable xcb_ewmh_connection_t ewmh_{};
    bool ewmh_initialized_ = false;
    xcb_key_symbols_t* keysyms_ = nullptr;

    xcb_window_t win_ = XCB_WINDOW_NONE;
    xcb_pixmap_t backbuf_ = XCB_PIXMAP_NONE;
    xcb_gcontext_t gc_ = XCB_NONE;
    uint8_t panel_depth_ = 24;
    uint8_t popup_depth_ = 24;
    xcb_visualid_t argb_visual_ = 0;
    xcb_colormap_t argb_colormap_ = XCB_NONE;
    std::vector<uint32_t> panel_argb_buf_;
    std::vector<uint32_t> popup_argb_buf_;
    ActiveLiveWallpaper active_live_wp_;
    bool panel_live_glass_active_ = false;
    bool gnome_live_glass_active_ = false;
    std::shared_ptr<QuickAsyncState> quick_async_ = std::make_shared<QuickAsyncState>();

    xcb_window_t popup_win_ = XCB_WINDOW_NONE;
    xcb_pixmap_t popup_backbuf_ = XCB_PIXMAP_NONE;
    uint16_t popup_backbuf_w_ = 0;
    uint16_t popup_backbuf_h_ = 0;
    xcb_gcontext_t popup_gc_ = XCB_NONE;
    ImageBuffer popup_canvas_;
    ShmBlitter panel_shm_;
    ShmBlitter popup_shm_;
    PopupKind popup_kind_ = PopupKind::None;
    uint16_t popup_w_ = 0;
    uint16_t popup_h_ = 0;
    int16_t popup_hover_x_ = -1;
    int16_t popup_hover_y_ = -1;
    int last_popup_hover_id_ = -1;
    bool dragging_volume_ = false;
    std::chrono::steady_clock::time_point last_vol_apply_time_{};
    int pending_drag_volume_ = -1;
    int dragging_app_stream_idx_ = -1;
    std::chrono::steady_clock::time_point last_app_vol_apply_time_{};
    int pending_drag_app_vol_ = -1;
    std::chrono::steady_clock::time_point last_qs_mixer_refresh_{};
    bool quick_pending_refresh_ = false;
    std::chrono::steady_clock::time_point quick_pending_refresh_at_{};
    bool popup_kb_grabbed_ = false;
    bool compositor_active_ = false;
    bool popup_has_xshape_ = false;
    bool panel_has_xshape_ = false;
    bool panel_mapped_ = false;
    uint16_t applied_win_w_ = 0;
    uint16_t applied_win_h_ = 0;
    uint8_t randr_event_base_ = 0;
    bool panel_dirty_ = false;
    bool popup_dirty_ = false;
    bool super_tap_pending_ = false;
    xcb_keycode_t super_keycode_ = 0;
    std::chrono::steady_clock::time_point last_super_open_time_{};
    std::chrono::steady_clock::time_point gnome_opened_time_{};
    std::chrono::steady_clock::time_point last_apps_btn_click_time_{};

    xcb_atom_t lunar_panel_win_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_panel_action_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_wm_action_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_popup_open_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_popup_win_atom_ = XCB_ATOM_NONE;
    xcb_atom_t net_wm_opacity_atom_ = XCB_ATOM_NONE;
    bool panel_hidden_for_grid_ = false;

    FontRenderer font_bold_;
    FontRenderer font_regular_;
    bool has_bold_font_ = false;
    bool has_regular_font_ = false;
    std::vector<DesktopApp> desktop_icons_;
    std::vector<DesktopApp> taskbar_pins_;
    std::vector<PinnedItem> pinned_hit_items_;
    TaskbarCtxTarget taskbar_ctx_target_{};

    const DesktopApp* find_app_for_task(const TaskItem& task) const;
    std::vector<size_t> collect_gnome_dock_open_tasks() const;
    std::vector<xcb_window_t> collect_matching_windows_for_ctx(const TaskbarCtxTarget& target) const;

    AppRegistry app_registry_;
    std::vector<size_t> filtered_app_indices_;
    std::vector<PaletteItem> palette_items_;
    std::string active_category_ = "All";
    std::string search_query_;
    int app_scroll_row_ = 0;
    int selected_app_pos_ = 0;
    int selected_palette_pos_ = -1;

    int gnome_page_ = 0;
    int gnome_prev_page_ = 0;
    float gnome_page_anim_offset_ = 0.0f;
    float gnome_open_progress_ = 1.0f;
    bool gnome_opening_anim_ = false;
    std::chrono::steady_clock::time_point gnome_open_anim_start_{};
    std::chrono::steady_clock::time_point last_popup_anim_step_{};
    ImageBuffer gnome_bg_cache_;
    std::string gnome_bg_key_;

    std::vector<WallpaperEntry> wallpapers_;
    std::vector<size_t> filtered_wp_indices_;
    std::string wp_group_ = "48 Free";
    std::string current_wp_path_;
    bool wallpaper_cycle_ = false;
    size_t cycle_index_ = 0;
    std::chrono::steady_clock::time_point last_cycle_time_{};
    int wp_scroll_row_ = 0;
    std::unordered_map<std::string, ImageBuffer> wp_thumbs_;

    QuickStatus quick_status_;
    std::vector<AppAudioStream> app_audio_streams_;
    LiveStatus live_status_;
    std::chrono::steady_clock::time_point last_live_stat_check_{};
    std::time_t last_live_mtime_sec_ = 0;
    long last_live_mtime_nsec_ = 0;
    off_t last_live_size_ = -1;
    std::string api_key_input_;
    bool editing_api_key_ = false;
    std::vector<BgAppEntry> bg_apps_;
    int bg_only_count_ = 0;
    int bg_scroll_offset_ = 0;
    std::chrono::steady_clock::time_point last_bg_scan_time_{};
    bool bg_pending_refresh_ = false;
    std::chrono::steady_clock::time_point bg_pending_refresh_at_{};
    std::string run_query_;
    std::vector<RunSuggestion> run_suggestions_;
    std::vector<std::string> run_history_;
    int run_selected_idx_ = 0;
    int run_help_scroll_ = 0;
    LunarSettings settings_{};

    ImageBuffer bg_strip_;
    ImageBuffer canvas_;
    bool bg_fade_active_ = false;
    std::chrono::steady_clock::time_point bg_fade_start_{};
    std::chrono::steady_clock::time_point bg_fade_last_step_{};
    std::vector<uint32_t> bg_fade_from_;
    std::vector<uint32_t> bg_fade_to_;

    int16_t panel_x_ = 0;
    int16_t panel_y_ = 0;
    Rect primary_mon_rect_{};
    BarLayout bar_layout_ = BarLayout::TopBar;
    uint16_t width_ = 1280;
    uint16_t height_ = theme::kPanelHeight;
    uint16_t screen_height_ = 720;

    int16_t apps_hit_min_x_ = 0;
    int16_t apps_hit_max_x_ = 38;
    int16_t ws_hit_min_x_ = 39;
    int16_t ws_hit_max_x_ = 96;
    int16_t ws_add_min_x_ = 0;
    int16_t ws_add_max_x_ = -1;
    int16_t sni_arrow_min_x_ = 0;
    int16_t sni_arrow_max_x_ = -1;
    int16_t rec_hit_min_x_ = 0;
    int16_t rec_hit_max_x_ = -1;
    int16_t bg_hit_min_x_ = 1076;
    int16_t bg_hit_max_x_ = 1104;
    int16_t live_hit_min_x_ = 1080;
    int16_t live_hit_max_x_ = 1108;
    int16_t term_hit_min_x_ = 1112;
    int16_t term_hit_max_x_ = 1140;
    int16_t notif_hit_min_x_ = 1144;
    int16_t notif_hit_max_x_ = 1170;
    int16_t tray_hit_min_x_ = 1172;
    bool recording_active_ = false;
    std::string recording_elapsed_;

    struct NotifActionHit {
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        std::string key;
    };
    struct NotifCardHit {
        uint32_t id = 0;
        int y = 0;
        int h = 0;
        int dismiss_x = 0;
        int dismiss_y = 0;
        int dismiss_w = 22;
        int dismiss_h = 22;
        std::vector<NotifActionHit> actions;
    };
    int notify_fd_ = -1;
    int inotify_fd_ = -1;
    std::string notify_rx_buf_;
    std::string notify_tx_buf_;
    std::chrono::steady_clock::time_point last_notify_retry_time_{};
    NotifyState notify_state_;
    int notify_scroll_offset_ = 0;
    bool notify_slide_anim_ = false;
    std::chrono::steady_clock::time_point notify_slide_start_{};
    int16_t notify_target_x_ = 0;
    int16_t notify_target_y_ = 0;
    std::vector<NotifCardHit> notif_card_hits_;

    struct WsPillHit {
        uint32_t desktop = 0;
        int16_t x1 = 0;
        int16_t x2 = 0;
    };

    uint32_t current_desktop_ = 0;
    uint32_t num_desktops_ = 4;
    std::vector<int> ws_window_counts_;
    std::vector<bool> ws_urgent_;
    std::vector<WsPillHit> ws_pill_hits_;
    xcb_window_t active_window_ = XCB_WINDOW_NONE;
    std::string active_title_;
    std::vector<TaskItem> task_items_;
    std::vector<xcb_window_t> custom_task_order_;

    TaskDragKind task_drag_kind_ = TaskDragKind::None;
    bool task_drag_active_ = false;
    bool task_drag_shift_ = false;
    int16_t task_drag_start_x_ = 0;
    int16_t task_drag_cur_x_ = 0;
    std::string task_drag_pin_id_;
    xcb_window_t task_drag_win_ = XCB_WINDOW_NONE;

    std::vector<ContextMenuItem> ctx_items_;
    DesktopCtxHint ctx_desktop_hint_;
    std::vector<TrayItem> tray_items_;
    std::time_t last_tray_mtime_sec_ = 0;
    long last_tray_mtime_nsec_ = 0;
    ino_t last_tray_ino_ = 0;
    off_t last_tray_size_ = -1;

    std::string last_clock_;
    std::time_t last_clock_sec_ = 0;

    bool running_ = false;
};

} // namespace lunar
