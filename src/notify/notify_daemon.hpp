#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <dbus/dbus.h>
#include <xcb/xcb.h>
#include <xcb/xcb_ewmh.h>

#include "common/desktop_apps.hpp"
#include "common/image_utils.hpp"
#include "common/notify_ipc.hpp"
#include "common/settings.hpp"
#include "common/xcb_utils.hpp"

namespace lunar {

class NotifyDaemon {
public:
    NotifyDaemon() = default;
    ~NotifyDaemon();

    NotifyDaemon(const NotifyDaemon&) = delete;
    NotifyDaemon& operator=(const NotifyDaemon&) = delete;

    bool init(const char* display_name = nullptr);
    int run();
    void request_quit() noexcept { running_ = false; }

private:
    struct ActionHitRect {
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        std::string key;
        std::string label;
    };

    struct ToastWindow {
        uint32_t id = 0;
        NotifyItem item;
        ImageBuffer custom_icon; // optional 36x36 RGB image from hints/image-path
        bool has_custom_icon = false;

        xcb_window_t win = XCB_WINDOW_NONE;
        xcb_pixmap_t backbuf = XCB_PIXMAP_NONE;
        xcb_gcontext_t gc = XCB_NONE;
        uint16_t width = 360;
        uint16_t height = 92;
        int16_t x = 0;
        int16_t y = 0;
        ImageBuffer canvas;
        std::vector<uint32_t> argb_buf;

        std::vector<ActionHitRect> action_rects;
        int close_x = 0;
        int close_y = 0;
        int close_w = 22;
        int close_h = 22;

        bool hovered = false;
        int hover_action_idx = -1;
        bool hover_close = false;
        bool has_timeout = true;
        int remaining_ms = 5500;
        std::chrono::steady_clock::time_point last_tick{};
    };

    struct IpcClient {
        int fd = -1;
        bool subscribed = false;
        std::string read_buf;
    };

    static DBusHandlerResult dbus_message_cb(DBusConnection* conn, DBusMessage* msg, void* user_data);
    DBusHandlerResult handle_dbus_message(DBusConnection* conn, DBusMessage* msg);
    DBusHandlerResult handle_notify_call(DBusConnection* conn, DBusMessage* msg);
    void emit_notification_closed(uint32_t id, uint32_t reason);
    void emit_action_invoked(uint32_t id, const std::string& action_key);

    bool init_x11(const char* display_name);
    bool init_dbus();
    bool init_ipc_socket();

    void handle_x11_event(xcb_generic_event_t* ev);
    void accept_ipc_clients();
    void handle_ipc_client_read(size_t idx);
    void process_ipc_command(IpcClient& client, const std::string& line);
    void broadcast_state();
    void write_state_file() const;
    void load_dnd_state();
    void save_dnd_state() const;

    void create_or_update_toast(const NotifyItem& item, const ImageBuffer* icon_opt, int expire_ms);
    void destroy_toast_at(size_t idx, uint32_t dbus_reason, bool emit_signal);
    void close_all_toasts(uint32_t dbus_reason, bool emit_signal);
    void dismiss_notification(uint32_t id, uint32_t dbus_reason);
    void clear_all_notifications();
    void set_dnd(bool enabled);
    void mark_all_read();

    void layout_toasts();
    void render_toast(ToastWindow& t);
    void show_osd(const std::string& kind, const std::string& label, int value, bool muted);
    void render_osd();
    void hide_osd();
    void destroy_osd();
    void tick_toasts(int elapsed_ms);
    int compute_top_offset() const;
    int find_toast_by_window(xcb_window_t w) const;
    int find_toast_by_id(uint32_t id) const;

    static std::string strip_markup(const std::string& raw);
    static bool decode_image_data_variant(DBusMessageIter* struct_iter, ImageBuffer& out_icon);
    bool resolve_icon_image(const std::string& app_icon, const std::string& image_path,
                            const std::string& desktop_entry, ImageBuffer& out_icon);

    xcb_connection_t* conn_ = nullptr;
    int screen_idx_ = 0;
    xcb_screen_t* screen_ = nullptr;
    xcb_ewmh_connection_t ewmh_{};
    bool ewmh_initialized_ = false;
    uint8_t toast_depth_ = 24;
    xcb_visualid_t argb_visual_ = 0;
    xcb_colormap_t argb_colormap_ = XCB_NONE;
    bool compositor_active_ = false;
    xcb_atom_t net_wm_window_type_atom_ = XCB_ATOM_NONE;
    xcb_atom_t net_wm_type_notification_atom_ = XCB_ATOM_NONE;
    xcb_atom_t net_wm_name_atom_ = XCB_ATOM_NONE;
    xcb_atom_t utf8_string_atom_ = XCB_ATOM_NONE;
    xcb_atom_t net_wm_opacity_atom_ = XCB_ATOM_NONE;

    DBusConnection* dbus_ = nullptr;
    int listen_fd_ = -1;
    std::string sock_path_;
    uint64_t sock_dev_ = 0;
    uint64_t sock_ino_ = 0;
    std::vector<IpcClient> clients_;

    FontRenderer font_bold_;
    FontRenderer font_regular_;
    bool has_bold_font_ = false;
    bool has_regular_font_ = false;
    AppRegistry app_registry_;
    LunarSettings settings_{};

    struct OsdOverlay {
        xcb_window_t win = XCB_WINDOW_NONE;
        xcb_pixmap_t backbuf = XCB_PIXMAP_NONE;
        xcb_gcontext_t gc = XCB_NONE;
        uint16_t width = 296;
        uint16_t height = 66;
        bool visible = false;
        int remaining_ms = 0;
        std::string kind;
        std::string label;
        int value = -1;
        bool muted = false;
        ImageBuffer canvas;
        std::vector<uint32_t> argb_buf;
    };

    uint32_t next_id_ = 1;
    NotifyState state_;
    std::vector<ToastWindow> toasts_;
    OsdOverlay osd_;
    bool running_ = false;
};

} // namespace lunar
