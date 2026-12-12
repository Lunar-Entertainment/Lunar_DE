#pragma once

#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <xcb/randr.h>
#include <xcb/xcb.h>
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_keysyms.h>

#include "common/desktop_apps.hpp"
#include "common/image_utils.hpp"
#include "common/settings.hpp"
#include "common/xcb_utils.hpp"

namespace lunar {

struct Strut {
    uint32_t left = 0;
    uint32_t right = 0;
    uint32_t top = 0;
    uint32_t bottom = 0;
    uint32_t left_start_y = 0;
    uint32_t left_end_y = 0;
    uint32_t right_start_y = 0;
    uint32_t right_end_y = 0;
    uint32_t top_start_x = 0;
    uint32_t top_end_x = 0;
    uint32_t bottom_start_x = 0;
    uint32_t bottom_end_x = 0;
};

struct ClientWindow {
    xcb_window_t window = XCB_WINDOW_NONE;
    xcb_window_t frame = XCB_WINDOW_NONE;
    xcb_gcontext_t title_gc = XCB_NONE;
    Rect rect{};
    Rect saved_rect{};
    Rect pre_fullscreen_rect{};
    std::string title;
    uint32_t desktop = 0;
    int hover_btn = 0; // 0=none, 1=minimize, 2=maximize, 3=close
    bool decorated = true;
    bool maximized = false;
    bool snapped = false;
    bool fullscreen = false;
    bool minimized = false;
    bool mapped = true;
    bool has_xshape = false;
    bool click_grabbed = false;
    bool bg_input_active = false;
    bool parked_offscreen = false;
    bool rule_borderless_set = false;
    bool rule_borderless = false;
    float rule_opacity = 1.0f;
    uint16_t bg_seat_ptr = 0;
    uint16_t bg_seat_kbd = 0;
    xcb_window_t bg_key_wid = XCB_WINDOW_NONE;
    uint32_t bg_focus_gen = 0;
    xcb_window_t transient_for = XCB_WINDOW_NONE;
    bool modal = false;
    bool above = false;
    bool skip_taskbar = false;
    bool skip_pager = false;
    bool demands_attention = false;
    bool is_floating = false;
    bool is_splash = false;
    bool is_dialog = false;
    bool is_utility = false;
    bool is_popup = false;
    bool accepts_input = true;
    bool supports_take_focus = false;
};

class WindowManager {
public:
    WindowManager() = default;
    ~WindowManager();

    WindowManager(const WindowManager&) = delete;
    WindowManager& operator=(const WindowManager&) = delete;

    bool init(const char* display_name = nullptr);
    int run();
    void request_quit() noexcept { running_ = 0; }
    void request_restart() noexcept { restart_requested_ = 1; running_ = 0; }
    bool restart_requested() const noexcept { return restart_requested_ != 0; }

private:
    enum class DragMode { None, Move, Resize };
    enum class SnapZone { None, TopMaximize, LeftHalf, RightHalf };
    enum class ShortcutAction {
        Terminal,
        RunDialog,
        AppMenu,
        AppsGrid,
        Settings,
        GeminiLive,
        BackgroundApps,
        ScreenshotArea,
        RecordScreen,
        CloseWindow,
        CycleWindows,
        CycleWindowsPrev,
        Maximize,
        Restore,
        ToggleMaximize,
        Fullscreen,
        SnapLeft,
        SnapRight,
        Workspace1,
        Workspace2,
        Workspace3,
        Workspace4,
        Workspace5,
        Workspace6,
        Workspace7,
        Workspace8,
        Workspace9,
        WorkspacePrev,
        WorkspaceNext,
        MoveWorkspace1,
        MoveWorkspace2,
        MoveWorkspace3,
        MoveWorkspace4,
        MoveWorkspace5,
        MoveWorkspace6,
        MoveWorkspace7,
        MoveWorkspace8,
        MoveWorkspace9,
        LockScreen,
        ClipboardHistory,
        WorkspaceOverview,
        VolUp,
        VolDown,
        VolMute,
        BriUp,
        BriDown,
        MediaPlay,
        MediaNext,
        MediaPrev,
        ExitWm,
    };

    struct WindowRule {
        std::string match; // case-insensitive substring matching WM_CLASS or title
        int desktop = -1;  // -1=unchanged, >=0=0-based workspace index
        bool sticky = false;
        bool has_borderless = false;
        bool borderless = false;
        bool fullscreen = false;
        bool maximized = false;
        float opacity = 0.0f; // 0.0=unchanged, else 0.20..1.0
    };

    struct KeyBinding {
        ShortcutAction action;
        uint16_t mods = 0;
        xcb_keysym_t keysym = 0;
    };

    struct WindowAnim {
        Rect from{};
        Rect to{};
        uint16_t end_border = theme::kBorderWidth;
        std::chrono::steady_clock::time_point start_time{};
        std::chrono::steady_clock::time_point last_step_time{};
        float duration_sec = 0.16f;
        bool pos_only = false;
    };

    struct SnapAnim {
        bool active = false;
        Rect cur{};
        Rect from{};
        Rect to{};
        std::chrono::steady_clock::time_point start_time{};
        float duration_sec = 0.15f;
    };

    struct WpFadeAnim {
        bool active = false;
        bool stepped = false;
        std::chrono::steady_clock::time_point start_time{};
        std::chrono::steady_clock::time_point last_step_time{};
        float duration_sec = 0.55f;
        ImageBuffer target_img;
        std::vector<uint32_t> start_pixels;
        std::vector<uint32_t> blend_pixels;
    };

    struct WpLoadRequest {
        uint64_t gen = 0;
        std::string wp_path;
        std::string wp_key;
        uint16_t screen_w = 0;
        uint16_t screen_h = 0;
        std::vector<MonitorInfo> monitors;
        bool animate = false;
    };

    struct WpLoadResult {
        uint64_t gen = 0;
        std::string wp_key;
        ImageBuffer base;
        bool animate = false;
    };

    static ImageBuffer build_wallpaper_base(const std::string& wp_path,
                                            uint16_t sw, uint16_t sh,
                                            const std::vector<MonitorInfo>& monitors);
    void start_wp_worker();
    void stop_wp_worker();
    void wp_worker_loop();
    void drain_wp_worker_results();
    bool is_desktop_occluded() const noexcept;
    void finish_apply_wallpaper(bool animate);
    void refresh_desktop_region(int rx, int ry, int rw, int rh);
    Rect desktop_rubberband_bbox() const noexcept;
    Rect desktop_drag_bbox() const noexcept;
    bool read_root_cardinal_bool(xcb_atom_t atom) const;

    void setup_root_visuals();
    void ensure_root_pixmaps();
    bool publish_root_pixels(const std::vector<uint32_t>& pixels);
    void apply_wallpaper(bool animate = false);
    void apply_root_cursor();
    void publish_xsettings_cursor();
    void finalize_root_wallpaper(const ImageBuffer& img);
    void reload_desktop_icons();
    void reload_settings();
    void load_window_rules();
    void refresh_desktop_surface();
    void sync_desktop_overlay();
    void render_desktop_overlay();
    void destroy_desktop_overlay();
    void refresh_desktop_dir_mtime();
    void assign_desktop_item_grid_slots();
    void desktop_icon_layout(int& start_x, int& start_y, int& cell_w, int& cell_h,
                             int& icon_sz, int& max_rows, int& max_cols) const noexcept;
    Rect desktop_cell_rect(int col, int row) const noexcept;
    std::pair<int, int> desktop_slot_at(int16_t x, int16_t y) const noexcept;
    void draw_folder_or_file_icon(ImageBuffer& img, const DesktopItem& item,
                                  int ix, int iy, int icon_sz) const;
    void draw_single_desktop_item(ImageBuffer& img, const DesktopItem& item,
                                  int cx, int cy, int cell_w, int cell_h, int icon_sz,
                                  bool selected, bool ghost);
    void draw_desktop_icons(ImageBuffer& img, int origin_x = 0, int origin_y = 0);
    void draw_desktop_rubberband(ImageBuffer& img, int origin_x = 0, int origin_y = 0) const;
    void draw_desktop_clock(ImageBuffer& img, int origin_x = 0, int origin_y = 0);
    bool is_desktop_item_selected(int idx) const noexcept;
    void write_desktop_context_hint(int16_t root_x, int16_t root_y, int hit_idx) const;
    int hit_test_desktop_icon(int16_t x, int16_t y) const;
    uint16_t border_width() const noexcept {
        if (!settings_.show_window_borders) return 0;
        return static_cast<uint16_t>(std::clamp(settings_.window_border_width, 1, 4));
    }
    uint16_t effective_border_width(const ClientWindow& cw) const noexcept {
        if (cw.fullscreen || cw.maximized || cw.is_splash || cw.is_popup ||
            !settings_.show_window_borders) {
            return 0;
        }
        return border_width();
    }
    void terminate_session();
    void setup_ewmh();
    void setup_keys();
    void setup_randr();
    void setup_xinput2();
    void xi_set_client_pointer(xcb_window_t win, uint16_t deviceid);
    void xi_set_focus(xcb_window_t win, uint16_t deviceid);
    void xi_change_cursor(xcb_window_t win, xcb_cursor_t cursor, uint16_t deviceid);
    void hide_mpx_cursors_on_window(xcb_window_t win);
    void hide_mpx_cursors_all();
    void set_user_input_focus(xcb_window_t win);
    xcb_timestamp_t current_server_time() noexcept;
    void refresh_client_hints(xcb_window_t win, ClientWindow& cw);
    void update_frame_extents(xcb_window_t win, const ClientWindow& cw, uint16_t border_w);
    void send_wm_take_focus(xcb_window_t win, xcb_timestamp_t ts);
    bool client_can_focus(const ClientWindow& cw) const noexcept;
    xcb_window_t select_fallback_focus(xcb_window_t closing_win,
                                       xcb_window_t preferred_parent = XCB_WINDOW_NONE) const;
    void xi_allow_events(xcb_timestamp_t time, uint16_t deviceid, uint8_t mode, xcb_window_t grab_win);
    void reassert_bg_input_focus(xcb_window_t win, ClientWindow& cw);
    void scan_existing_windows();

    void grab_keys();
    void grab_client_buttons(xcb_window_t win);
    void update_client_click_grab(xcb_window_t win);
    void raise_client(xcb_window_t win);

    void handle_event(xcb_generic_event_t* event);
    void on_map_request(const xcb_map_request_event_t* ev);
    void on_configure_request(const xcb_configure_request_event_t* ev);
    void on_destroy_notify(const xcb_destroy_notify_event_t* ev);
    void on_unmap_notify(const xcb_unmap_notify_event_t* ev);
    void on_enter_notify(const xcb_enter_notify_event_t* ev);
    void on_leave_notify(const xcb_leave_notify_event_t* ev);
    void on_expose(const xcb_expose_event_t* ev);
    void on_button_press(const xcb_button_press_event_t* ev);
    void on_xi_button_press(const xcb_ge_generic_event_t* ge);
    void on_motion_notify(const xcb_motion_notify_event_t* ev);
    void on_button_release(const xcb_button_release_event_t* ev);
    void on_key_press(const xcb_key_press_event_t* ev);
    void on_key_release(const xcb_key_release_event_t* ev);
    void on_property_notify(const xcb_property_notify_event_t* ev);
    void on_client_message(const xcb_client_message_event_t* ev);
    void on_configure_notify(const xcb_configure_notify_event_t* ev);
    void on_randr_screen_change();

    bool is_desktop_window(xcb_window_t win) const;
    bool is_dock_window(xcb_window_t win) const;
    bool should_decorate(xcb_window_t win) const;
    bool read_window_strut(xcb_window_t win, Strut& out) const;
    std::string read_window_title(xcb_window_t win) const;
    uint16_t titlebar_height_for(const ClientWindow& cw) const noexcept;
    int hit_test_titlebar_button(const ClientWindow& cw, int16_t x, int16_t y) const;
    void draw_titlebar(ClientWindow& cw);
    void redraw_all_titlebars();

    void manage_desktop(xcb_window_t win);
    void manage_dock(xcb_window_t win);
    void manage_client(xcb_window_t win, bool start_minimized = false);
    void unmanage_window(xcb_window_t win, bool destroyed = false);

    void recompute_workarea();
    Rect strut_workarea_for_monitor(const Rect& mon) const noexcept;
    Rect workarea_for_monitor(const Rect& mon) const noexcept;
    Rect workarea_for_rect(const Rect& r) const noexcept;
    void clamp_rect_to_workarea(Rect& rect, bool allow_small = false) const;
    void apply_frame_shape(ClientWindow& cw, uint16_t border_w);
    void configure_client_rect(xcb_window_t win, const Rect& rect, uint16_t border_w = UINT16_MAX);
    void start_window_animation(xcb_window_t win, const Rect& from, const Rect& to,
                                uint16_t end_border, float duration_sec, bool pos_only);
    bool has_active_animations() const noexcept;
    bool step_animations(float dt);
    void begin_window_move(xcb_window_t win, int16_t root_x, int16_t root_y, xcb_timestamp_t time);
    void begin_window_resize(xcb_window_t win, int16_t root_x, int16_t root_y, int dir, xcb_timestamp_t time);
    Rect snap_rect_for(SnapZone zone, const Rect& mon_wa) const noexcept;
    void apply_snap_preview_rect(const Rect& r);
    void update_snap_preview(int16_t root_x, int16_t root_y);
    void hide_snap_preview();
    void toggle_maximize(xcb_window_t win);
    void set_maximized(xcb_window_t win, bool enable, bool animate = true);
    void snap_window(xcb_window_t win, bool left_half);
    void snap_window_to_zone(xcb_window_t win, int zone_id);
    void show_snap_picker(xcb_window_t win);
    void hide_snap_picker();
    void destroy_snap_picker();
    void render_snap_picker();
    void tick_snap_picker();
    int hit_test_snap_picker_zone(int16_t x, int16_t y) const noexcept;
    void toggle_fullscreen(xcb_window_t win);
    void set_fullscreen(xcb_window_t win, bool enable);
    void minimize_window(xcb_window_t win);
    void restore_window(xcb_window_t win);
    void park_client_offscreen(xcb_window_t win, ClientWindow& cw);
    void unpark_client_onscreen(xcb_window_t win, ClientWindow& cw);
    static constexpr uint32_t kStickyDesktop = 0xFFFFFFFFu;
    bool client_on_desktop(const ClientWindow& cw, uint32_t desk) const noexcept {
        return cw.desktop == kStickyDesktop || cw.desktop == desk;
    }
    void update_desktop_names();
    void set_num_desktops(uint32_t next_desks);
    void move_client_to_desktop(xcb_window_t win, uint32_t target, bool follow = true);
    void update_wm_state_property(xcb_window_t win, const ClientWindow& cw);
    void set_icccm_wm_state(xcb_window_t win, uint32_t state);
    void send_configure_notify(const ClientWindow& cw);
    std::vector<xcb_window_t> collect_tier3_fullscreen_frames() const;
    bool is_core_pointer_near(int16_t root_x, int16_t root_y) const;
    void poll_dock_edge_reveal();
    void raise_docks();

    void focus_window(xcb_window_t win, bool force = false);
    void switch_desktop(uint32_t target);
    void cycle_focus();
    void start_alt_tab(bool reverse);
    void step_alt_tab(bool reverse);
    void finish_alt_tab(bool commit);
    void render_alt_tab();
    void destroy_alt_tab();
    int match_client_app_index(xcb_window_t win, const std::string& title) const;
    void close_window(xcb_window_t win);
    void update_client_list();
    bool is_panel_alive();
    void ensure_panel_alive();
    void ensure_compositor_alive();
    void send_panel_action(uint32_t action, uint32_t arg1 = 0, uint32_t arg2 = 0);
    void spawn_terminal();
    void spawn_lunar_tool(const char* tool_name, const char* arg = nullptr);
    void rebuild_key_bindings();
    void dispatch_shortcut(ShortcutAction action);

    xcb_connection_t* conn_ = nullptr;
    int screen_idx_ = 0;
    xcb_screen_t* screen_ = nullptr;
    mutable xcb_ewmh_connection_t ewmh_{};
    bool ewmh_initialized_ = false;
    xcb_key_symbols_t* keysyms_ = nullptr;
    xcb_window_t wm_check_win_ = XCB_WINDOW_NONE;
    xcb_pixmap_t root_pixmaps_[2] = {XCB_PIXMAP_NONE, XCB_PIXMAP_NONE};
    uint16_t root_pixmap_w_ = 0;
    uint16_t root_pixmap_h_ = 0;
    int active_root_pixmap_ = 0;
    xcb_gcontext_t root_gc_ = XCB_NONE;
    xcb_atom_t xrootpmap_atom_ = XCB_ATOM_NONE;
    xcb_atom_t esetroot_atom_ = XCB_ATOM_NONE;
    std::vector<uint32_t> prev_wallpaper_pixels_;
    ImageBuffer cached_wp_base_;
    std::string cached_wp_key_;
    ImageBuffer desktop_sub_scratch_;
    ImageBuffer title_scratch_buf_;
    ShmBlitter shm_blitter_;
    ShmBlitter overlay_shm_blitter_;
    std::vector<uint32_t> overlay_pixels_;

    std::thread wp_worker_;
    std::mutex wp_mtx_;
    std::condition_variable wp_cv_;
    bool wp_worker_stop_ = false;
    bool wp_req_pending_ = false;
    bool wp_resp_pending_ = false;
    uint64_t wp_req_gen_ = 0;
    WpLoadRequest wp_req_{};
    WpLoadResult wp_resp_{};
    int wp_wake_pipe_[2] = {-1, -1};

    FontRenderer title_font_;
    bool has_title_font_ = false;
    LunarSettings settings_{};
    AppRegistry app_registry_;
    std::vector<DesktopItem> desktop_items_;
    int selected_desktop_icon_ = -1;
    std::set<int> selected_desktop_icons_;
    int last_desktop_click_idx_ = -1;
    xcb_timestamp_t last_desktop_click_time_ = 0;
    std::string last_desktop_clock_min_;
    std::time_t last_desktop_clock_sec_ = 0;
    std::time_t last_desktop_dir_mtime_ = 0;
    std::time_t last_desktop_dir_check_sec_ = 0;

    std::unordered_set<xcb_window_t> desktop_windows_;
    xcb_window_t desktop_overlay_win_ = XCB_WINDOW_NONE;
    xcb_gcontext_t desktop_overlay_gc_ = XCB_NONE;
    xcb_colormap_t desktop_overlay_cmap_ = XCB_NONE;
    xcb_visualid_t argb32_visual_ = XCB_NONE;
    bool desktop_overlay_argb_ = false;
    bool desktop_overlay_mapped_ = false;
    Rect desktop_overlay_rect_{};

    bool desktop_drag_pending_ = false;
    bool desktop_drag_active_ = false;
    int desktop_drag_idx_ = -1;
    std::vector<int> desktop_drag_group_;
    int16_t desktop_drag_start_x_ = 0;
    int16_t desktop_drag_start_y_ = 0;
    int16_t desktop_drag_cur_x_ = 0;
    int16_t desktop_drag_cur_y_ = 0;
    int desktop_drag_hover_col_ = -1;
    int desktop_drag_hover_row_ = -1;
    std::chrono::steady_clock::time_point last_desktop_drag_draw_{};

    bool desktop_rubberband_pending_ = false;
    bool desktop_rubberband_active_ = false;
    int16_t rubberband_start_x_ = 0;
    int16_t rubberband_start_y_ = 0;
    int16_t rubberband_cur_x_ = 0;
    int16_t rubberband_cur_y_ = 0;
    std::set<int> rubberband_base_selection_;
    std::set<int> desktop_rb_prev_sel_;
    Rect desktop_dirty_prev_{};

    uint16_t screen_width_ = 0;
    uint16_t screen_height_ = 0;
    Rect workarea_{};
    std::vector<MonitorInfo> monitors_;

    uint16_t numlock_mask_ = XCB_MOD_MASK_2;
    uint8_t randr_first_event_ = 0;
    bool randr_available_ = false;
    bool xinput2_available_ = false;
    uint8_t xi_opcode_ = 0;
    bool compositor_active_ = false;
    std::chrono::steady_clock::time_point last_cm_check_{};

    xcb_atom_t wm_protocols_atom_ = XCB_ATOM_NONE;
    xcb_atom_t wm_delete_window_atom_ = XCB_ATOM_NONE;
    xcb_atom_t wm_take_focus_atom_ = XCB_ATOM_NONE;
    xcb_timestamp_t last_event_time_ = XCB_CURRENT_TIME;
    xcb_atom_t wm_state_atom_ = XCB_ATOM_NONE;
    xcb_atom_t wm_change_state_atom_ = XCB_ATOM_NONE;
    xcb_atom_t motif_wm_hints_atom_ = XCB_ATOM_NONE;
    xcb_atom_t gtk_frame_extents_atom_ = XCB_ATOM_NONE;
    xcb_atom_t net_wm_opacity_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_panel_win_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_panel_action_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_wm_action_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_popup_open_atom_ = XCB_ATOM_NONE;
    xcb_atom_t net_wm_state_focused_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_bg_input_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_bg_focus_gen_atom_ = XCB_ATOM_NONE;
    xcb_atom_t lunar_user_kbd_atom_ = XCB_ATOM_NONE;
    uint16_t user_kbd_device_id_ = 0;
    uint16_t user_ptr_device_id_ = 0;
    std::unordered_map<uint16_t, xcb_cursor_t> mpx_invis_cursors_;
    bool panel_popup_open_ = false;

    std::vector<xcb_window_t> client_order_;
    std::vector<xcb_window_t> stacking_order_;
    std::vector<xcb_window_t> focus_mru_;
    std::unordered_map<uint32_t, xcb_window_t> workspace_last_focus_;
    std::unordered_map<xcb_window_t, ClientWindow> clients_;
    std::unordered_map<xcb_window_t, xcb_window_t> frame_to_client_;
    std::unordered_map<xcb_window_t, int> ignore_unmap_;
    std::unordered_map<xcb_window_t, Strut> docks_;
    uint32_t current_desktop_ = 0;
    uint32_t num_desktops_ = 4;

    bool alt_tab_active_ = false;
    uint16_t alt_tab_mod_mask_ = XCB_MOD_MASK_1;
    xcb_keysym_t alt_tab_keysym_ = XK_Tab;
    std::vector<xcb_window_t> alt_tab_list_;
    size_t alt_tab_idx_ = 0;
    xcb_window_t alt_tab_win_ = XCB_WINDOW_NONE;
    xcb_pixmap_t alt_tab_backbuf_ = XCB_PIXMAP_NONE;
    xcb_gcontext_t alt_tab_gc_ = XCB_NONE;
    xcb_colormap_t alt_tab_cmap_ = XCB_NONE;
    uint8_t alt_tab_depth_ = 24;
    uint16_t alt_tab_w_ = 0;
    uint16_t alt_tab_h_ = 0;
    ImageBuffer alt_tab_canvas_;
    std::vector<uint32_t> alt_tab_argb_buf_;
    xcb_window_t focused_window_ = XCB_WINDOW_NONE;
    xcb_window_t raised_window_ = XCB_WINDOW_NONE;
    xcb_window_t docks_stacked_below_fs_ = XCB_WINDOW_NONE;
    bool docks_stacked_below_clients_ = false;
    bool dock_edge_revealed_ = false;
    std::chrono::steady_clock::time_point last_edge_poll_{};
    bool stacking_dirty_ = true;
    uint32_t cascade_offset_ = 0;

    DragMode drag_mode_ = DragMode::None;
    SnapZone snap_zone_ = SnapZone::None;
    Rect snap_mon_wa_{};
    int resize_dir_ = 4; // 0..7 EWMH resize direction (4 = bottom-right)
    xcb_window_t drag_window_ = XCB_WINDOW_NONE;
    xcb_window_t snap_preview_win_ = XCB_WINDOW_NONE;
    bool snap_preview_has_xshape_ = false;

    xcb_window_t snap_picker_win_ = XCB_WINDOW_NONE;
    xcb_pixmap_t snap_picker_backbuf_ = XCB_PIXMAP_NONE;
    xcb_gcontext_t snap_picker_gc_ = XCB_NONE;
    xcb_colormap_t snap_picker_cmap_ = XCB_NONE;
    uint8_t snap_picker_depth_ = 24;
    bool snap_picker_visible_ = false;
    bool snap_picker_esc_grabbed_ = false;
    xcb_window_t snap_picker_target_ = XCB_WINDOW_NONE;
    Rect snap_picker_rect_{};
    int snap_picker_hover_zone_ = -1;
    bool snap_picker_pointer_inside_ = false;
    ImageBuffer snap_picker_canvas_;
    std::vector<uint32_t> snap_picker_argb_buf_;
    xcb_window_t max_hover_win_ = XCB_WINDOW_NONE;
    std::chrono::steady_clock::time_point max_hover_since_{};
    bool snap_picker_leave_pending_ = false;
    std::chrono::steady_clock::time_point snap_picker_leave_since_{};
    int16_t drag_start_root_x_ = 0;
    int16_t drag_start_root_y_ = 0;
    Rect drag_start_rect_{};
    float drag_cur_x_ = 0.0f;
    float drag_cur_y_ = 0.0f;
    float drag_target_x_ = 0.0f;
    float drag_target_y_ = 0.0f;
    int16_t drag_last_sent_x_ = 0;
    int16_t drag_last_sent_y_ = 0;
    std::chrono::steady_clock::time_point last_move_apply_{};
    std::chrono::steady_clock::time_point last_resize_apply_{};

    std::unordered_map<xcb_window_t, WindowAnim> window_anims_;
    SnapAnim snap_anim_{};
    WpFadeAnim wp_fade_{};

    xcb_window_t last_title_click_win_ = XCB_WINDOW_NONE;
    xcb_timestamp_t last_title_click_time_ = 0;

    bool super_tap_pending_ = false;
    xcb_keycode_t super_keycode_ = 0;
    std::chrono::steady_clock::time_point last_super_tap_time_{};
    bool has_last_super_tap_ = false;
    std::vector<KeyBinding> key_bindings_;
    std::vector<WindowRule> window_rules_;

    volatile sig_atomic_t running_ = 0;
    volatile sig_atomic_t restart_requested_ = 0;
    bool pid_file_written_ = false;
    std::string display_tag_ = "0";
    std::time_t last_panel_spawn_time_ = 0;
    std::time_t last_picom_spawn_time_ = 0;
    int picom_spawn_attempts_ = 0;

    xcb_window_t xsettings_win_ = XCB_WINDOW_NONE;
    xcb_atom_t xsettings_sel_atom_ = XCB_ATOM_NONE;
    xcb_atom_t xsettings_prop_atom_ = XCB_ATOM_NONE;
    xcb_atom_t manager_atom_ = XCB_ATOM_NONE;
    uint32_t xsettings_serial_ = 0;

    void* xlib_cursor_dpy_ = nullptr;
    std::vector<unsigned long> xlib_active_cursors_;
};

} // namespace lunar
