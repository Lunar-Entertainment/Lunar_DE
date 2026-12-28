#include "notify/notify_daemon.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace lunar {

namespace {

constexpr size_t kMaxHistory = 50;
constexpr size_t kMaxVisibleToasts = 5;
constexpr uint16_t kToastWidth = 360;
constexpr int kToastMarginRight = 16;
constexpr int kToastGapY = 10;
constexpr int kIconBoxSize = 36;
constexpr uint8_t kToastGlassAlpha = 232; // ~91% dark glassmorphism

constexpr const char* kIntrospectXml =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node name=\"/org/freedesktop/Notifications\">\n"
    "  <interface name=\"org.freedesktop.DBus.Introspectable\">\n"
    "    <method name=\"Introspect\">\n"
    "      <arg name=\"data\" direction=\"out\" type=\"s\"/>\n"
    "    </method>\n"
    "  </interface>\n"
    "  <interface name=\"org.freedesktop.Notifications\">\n"
    "    <method name=\"GetCapabilities\">\n"
    "      <arg name=\"capabilities\" direction=\"out\" type=\"as\"/>\n"
    "    </method>\n"
    "    <method name=\"Notify\">\n"
    "      <arg name=\"app_name\" direction=\"in\" type=\"s\"/>\n"
    "      <arg name=\"replaces_id\" direction=\"in\" type=\"u\"/>\n"
    "      <arg name=\"app_icon\" direction=\"in\" type=\"s\"/>\n"
    "      <arg name=\"summary\" direction=\"in\" type=\"s\"/>\n"
    "      <arg name=\"body\" direction=\"in\" type=\"s\"/>\n"
    "      <arg name=\"actions\" direction=\"in\" type=\"as\"/>\n"
    "      <arg name=\"hints\" direction=\"in\" type=\"a{sv}\"/>\n"
    "      <arg name=\"expire_timeout\" direction=\"in\" type=\"i\"/>\n"
    "      <arg name=\"id\" direction=\"out\" type=\"u\"/>\n"
    "    </method>\n"
    "    <method name=\"CloseNotification\">\n"
    "      <arg name=\"id\" direction=\"in\" type=\"u\"/>\n"
    "    </method>\n"
    "    <method name=\"GetServerInformation\">\n"
    "      <arg name=\"name\" direction=\"out\" type=\"s\"/>\n"
    "      <arg name=\"vendor\" direction=\"out\" type=\"s\"/>\n"
    "      <arg name=\"version\" direction=\"out\" type=\"s\"/>\n"
    "      <arg name=\"spec_version\" direction=\"out\" type=\"s\"/>\n"
    "    </method>\n"
    "    <signal name=\"NotificationClosed\">\n"
    "      <arg name=\"id\" type=\"u\"/>\n"
    "      <arg name=\"reason\" type=\"u\"/>\n"
    "    </signal>\n"
    "    <signal name=\"ActionInvoked\">\n"
    "      <arg name=\"id\" type=\"u\"/>\n"
    "      <arg name=\"action_key\" type=\"s\"/>\n"
    "    </signal>\n"
    "  </interface>\n"
    "</node>\n";

void fill_toast_argb32_premul(const std::vector<uint32_t>& src,
                              std::vector<uint32_t>& dst,
                              uint8_t alpha) {
    dst.resize(src.size());
    const uint32_t a = alpha;
    for (size_t i = 0; i < src.size(); ++i) {
        const uint32_t p = src[i];
        const uint32_t r = (((p >> 16) & 0xFFu) * a + 127u) / 255u;
        const uint32_t g = (((p >> 8) & 0xFFu) * a + 127u) / 255u;
        const uint32_t b = ((p & 0xFFu) * a + 127u) / 255u;
        dst[i] = (a << 24) | (r << 16) | (g << 8) | b;
    }
}

bool write_all_nonblock(int fd, const std::string& data) {
    const char* ptr = data.data();
    size_t rem = data.size();
    int tries = 0;
    while (rem > 0 && tries < 16) {
        const ssize_t n = send(fd, ptr, rem, MSG_NOSIGNAL);
        if (n > 0) {
            ptr += n;
            rem -= static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            ++tries;
            usleep(1000);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return rem == 0;
}

std::string dnd_config_path() {
    if (const char* xeph = std::getenv("LUNAR_XEPHYR"); xeph && *xeph && std::string(xeph) != "0") {
        return lunar_notify_runtime_dir() + "/lunar-notify-dnd.ini";
    }
    return (lunar_config_dir() / "notify.ini").string();
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

} // namespace

NotifyDaemon::~NotifyDaemon() {
    close_all_toasts(4, false);
    destroy_osd();
    for (auto& c : clients_) {
        if (c.fd >= 0) close(c.fd);
    }
    clients_.clear();
    if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
    }
    if (!sock_path_.empty()) {
        struct stat st{};
        if (stat(sock_path_.c_str(), &st) == 0 &&
            static_cast<uint64_t>(st.st_dev) == sock_dev_ &&
            static_cast<uint64_t>(st.st_ino) == sock_ino_) {
            unlink(sock_path_.c_str());
        }
    }
    if (dbus_) {
        dbus_connection_unref(dbus_);
        dbus_ = nullptr;
    }
    if (conn_) {
        if (argb_colormap_ != XCB_NONE) {
            xcb_free_colormap(conn_, argb_colormap_);
            argb_colormap_ = XCB_NONE;
        }
        if (ewmh_initialized_) {
            xcb_ewmh_connection_wipe(&ewmh_);
            ewmh_initialized_ = false;
        }
        xcb_disconnect(conn_);
        conn_ = nullptr;
    }
}

bool NotifyDaemon::init(const char* display_name) {
    settings_ = load_lunar_settings();
    load_dnd_state();

    if (!init_x11(display_name)) {
        return false;
    }
    if (!init_dbus()) {
        return false;
    }
    if (!init_ipc_socket()) {
        return false;
    }

    has_bold_font_ = font_bold_.init(true);
    has_regular_font_ = font_regular_.init(false);
    app_registry_.load();
    write_state_file();
    return true;
}

bool NotifyDaemon::init_x11(const char* display_name) {
    conn_ = xcb_connect(display_name, &screen_idx_);
    if (!conn_ || xcb_connection_has_error(conn_)) {
        std::cerr << "lunar-notify: failed to connect to X11 display\n";
        return false;
    }
    screen_ = get_screen(conn_, screen_idx_);
    if (!screen_) {
        std::cerr << "lunar-notify: failed to get X11 screen\n";
        return false;
    }

    xcb_intern_atom_cookie_t* cookies = xcb_ewmh_init_atoms(conn_, &ewmh_);
    if (cookies && xcb_ewmh_init_atoms_replies(&ewmh_, cookies, nullptr)) {
        ewmh_initialized_ = true;
    }

    net_wm_window_type_atom_ = intern_atom(conn_, "_NET_WM_WINDOW_TYPE");
    net_wm_type_notification_atom_ = intern_atom(conn_, "_NET_WM_WINDOW_TYPE_NOTIFICATION");
    net_wm_name_atom_ = intern_atom(conn_, "_NET_WM_NAME");
    utf8_string_atom_ = intern_atom(conn_, "UTF8_STRING");
    net_wm_opacity_atom_ = intern_atom(conn_, "_NET_WM_WINDOW_OPACITY");

    argb_visual_ = find_argb32_visual(conn_, screen_);
    if (argb_visual_ != XCB_NONE) {
        toast_depth_ = 32;
        argb_colormap_ = xcb_generate_id(conn_);
        xcb_create_colormap(conn_, XCB_COLORMAP_ALLOC_NONE, argb_colormap_, screen_->root, argb_visual_);
    } else {
        toast_depth_ = screen_->root_depth;
    }

    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    xcb_flush(conn_);
    return true;
}

bool NotifyDaemon::init_dbus() {
    DBusError err;
    dbus_error_init(&err);

    dbus_ = dbus_bus_get(DBUS_BUS_SESSION, &err);
    if (dbus_error_is_set(&err) || !dbus_) {
        std::cerr << "lunar-notify: D-Bus session connection failed: "
                  << (err.message ? err.message : "unknown") << "\n";
        dbus_error_free(&err);
        return false;
    }
    dbus_connection_set_exit_on_disconnect(dbus_, FALSE);

    const int req_ret = dbus_bus_request_name(
        dbus_, "org.freedesktop.Notifications",
        DBUS_NAME_FLAG_REPLACE_EXISTING | DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
    if (dbus_error_is_set(&err)) {
        std::cerr << "lunar-notify: D-Bus RequestName error: "
                  << (err.message ? err.message : "unknown") << "\n";
        dbus_error_free(&err);
        return false;
    }
    if (req_ret != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER &&
        req_ret != DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER) {
        std::cerr << "lunar-notify: could not claim org.freedesktop.Notifications (code "
                  << req_ret << ")\n";
        return false;
    }

    static DBusObjectPathVTable vtable{};
    vtable.message_function = &NotifyDaemon::dbus_message_cb;
    if (!dbus_connection_register_object_path(
            dbus_, "/org/freedesktop/Notifications", &vtable, this)) {
        std::cerr << "lunar-notify: failed to register /org/freedesktop/Notifications\n";
        return false;
    }
    dbus_connection_flush(dbus_);
    return true;
}

bool NotifyDaemon::init_ipc_socket() {
    sock_path_ = lunar_notify_socket_path();
    unlink(sock_path_.c_str());

    listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        std::cerr << "lunar-notify: failed to create UNIX socket\n";
        return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sock_path_.size() >= sizeof(addr.sun_path)) {
        std::cerr << "lunar-notify: socket path too long: " << sock_path_ << "\n";
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    std::strncpy(addr.sun_path, sock_path_.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "lunar-notify: bind failed on " << sock_path_ << ": "
                  << std::strerror(errno) << "\n";
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    chmod(sock_path_.c_str(), 0600);
    struct stat st{};
    if (stat(sock_path_.c_str(), &st) == 0) {
        sock_dev_ = static_cast<uint64_t>(st.st_dev);
        sock_ino_ = static_cast<uint64_t>(st.st_ino);
    }
    if (listen(listen_fd_, 16) < 0) {
        std::cerr << "lunar-notify: listen failed\n";
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    return true;
}

void NotifyDaemon::load_dnd_state() {
    std::ifstream in(dnd_config_path());
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        const auto pos = line.find('=');
        if (pos == std::string::npos) continue;
        std::string k = to_lower_ascii(line.substr(0, pos));
        std::string v = to_lower_ascii(line.substr(pos + 1));
        while (!k.empty() && std::isspace(static_cast<unsigned char>(k.back()))) k.pop_back();
        while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.erase(v.begin());
        while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
        if (k == "dnd") {
            state_.dnd = (v == "1" || v == "true" || v == "yes" || v == "on");
        }
    }
}

void NotifyDaemon::save_dnd_state() const {
    const std::string p = dnd_config_path();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(p).parent_path(), ec);
    std::ofstream out(p, std::ios::trunc);
    if (out.is_open()) {
        out << "dnd=" << (state_.dnd ? "true" : "false") << "\n";
    }
}

void NotifyDaemon::write_state_file() const {
    const std::string dst = lunar_notify_state_file_path();
    const std::string tmp = dst + ".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out.is_open()) return;
    out << serialize_notify_state_json(state_) << "\n";
    out.close();
    std::rename(tmp.c_str(), dst.c_str());
}

void NotifyDaemon::broadcast_state() {
    write_state_file();
    const std::string msg = serialize_notify_state_json(state_) + "\n";
    for (auto& c : clients_) {
        if (c.fd >= 0 && c.subscribed) {
            if (!write_all_nonblock(c.fd, msg)) {
                close(c.fd);
                c.fd = -1;
            }
        }
    }
}

DBusHandlerResult NotifyDaemon::dbus_message_cb(DBusConnection* conn, DBusMessage* msg, void* user_data) {
    auto* self = static_cast<NotifyDaemon*>(user_data);
    return self ? self->handle_dbus_message(conn, msg) : DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

DBusHandlerResult NotifyDaemon::handle_dbus_message(DBusConnection* conn, DBusMessage* msg) {
    if (dbus_message_is_method_call(msg, "org.freedesktop.DBus.Introspectable", "Introspect")) {
        DBusMessage* reply = dbus_message_new_method_return(msg);
        if (reply) {
            const char* xml = kIntrospectXml;
            dbus_message_append_args(reply, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
            dbus_connection_send(conn, reply, nullptr);
            dbus_message_unref(reply);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if (dbus_message_is_method_call(msg, "org.freedesktop.Notifications", "GetCapabilities")) {
        DBusMessage* reply = dbus_message_new_method_return(msg);
        if (reply) {
            DBusMessageIter args, arr;
            dbus_message_iter_init_append(reply, &args);
            dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "s", &arr);
            static const char* kCaps[] = {
                "body", "body-markup", "actions", "icon-static", "persistence", "action-icons"
            };
            for (const char* cap : kCaps) {
                dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &cap);
            }
            dbus_message_iter_close_container(&args, &arr);
            dbus_connection_send(conn, reply, nullptr);
            dbus_message_unref(reply);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if (dbus_message_is_method_call(msg, "org.freedesktop.Notifications", "GetServerInformation")) {
        DBusMessage* reply = dbus_message_new_method_return(msg);
        if (reply) {
            const char* name = "lunar-notify";
            const char* vendor = "Lunar DE";
            const char* ver = "1.2.11";
            const char* spec = "1.2";
            dbus_message_append_args(reply,
                                     DBUS_TYPE_STRING, &name,
                                     DBUS_TYPE_STRING, &vendor,
                                     DBUS_TYPE_STRING, &ver,
                                     DBUS_TYPE_STRING, &spec,
                                     DBUS_TYPE_INVALID);
            dbus_connection_send(conn, reply, nullptr);
            dbus_message_unref(reply);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if (dbus_message_is_method_call(msg, "org.freedesktop.Notifications", "Notify")) {
        return handle_notify_call(conn, msg);
    }

    if (dbus_message_is_method_call(msg, "org.freedesktop.Notifications", "CloseNotification")) {
        uint32_t id = 0;
        DBusError err;
        dbus_error_init(&err);
        if (dbus_message_get_args(msg, &err, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID)) {
            dismiss_notification(id, 3);
            DBusMessage* reply = dbus_message_new_method_return(msg);
            if (reply) {
                dbus_connection_send(conn, reply, nullptr);
                dbus_message_unref(reply);
            }
        } else {
            dbus_error_free(&err);
            DBusMessage* err_reply = dbus_message_new_error(msg, DBUS_ERROR_INVALID_ARGS, "Invalid id");
            if (err_reply) {
                dbus_connection_send(conn, err_reply, nullptr);
                dbus_message_unref(err_reply);
            }
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

std::string NotifyDaemon::strip_markup(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '<' && i + 1 < raw.size()) {
            const unsigned char nxt = static_cast<unsigned char>(raw[i + 1]);
            if (std::isalpha(nxt) || nxt == '/' || nxt == '!') {
                const size_t close_pos = raw.find('>', i + 1);
                const size_t next_open = raw.find('<', i + 1);
                if (close_pos != std::string::npos &&
                    (next_open == std::string::npos || close_pos < next_open)) {
                    if (raw.compare(i, 4, "<br>") == 0 || raw.compare(i, 5, "<br/>") == 0 ||
                        raw.compare(i, 6, "<br />") == 0) {
                        out.push_back(' ');
                    }
                    i = close_pos;
                    continue;
                }
            }
        }
        if (c == '&') {
            if (raw.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
            if (raw.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; continue; }
            if (raw.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; continue; }
            if (raw.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
            if (raw.compare(i, 6, "&apos;") == 0) { out.push_back('\''); i += 5; continue; }
        }
        if (c == '\n' || c == '\r' || c == '\t') {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool NotifyDaemon::decode_image_data_variant(DBusMessageIter* struct_iter, ImageBuffer& out_icon) {
    if (dbus_message_iter_get_arg_type(struct_iter) != DBUS_TYPE_STRUCT) return false;
    DBusMessageIter fields;
    dbus_message_iter_recurse(struct_iter, &fields);

    int32_t w = 0, h = 0, rowstride = 0, bps = 8, channels = 4;
    dbus_bool_t has_alpha = FALSE;

    if (dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_INT32) return false;
    dbus_message_iter_get_basic(&fields, &w);
    if (!dbus_message_iter_next(&fields) || dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_INT32) return false;
    dbus_message_iter_get_basic(&fields, &h);
    if (!dbus_message_iter_next(&fields) || dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_INT32) return false;
    dbus_message_iter_get_basic(&fields, &rowstride);
    if (!dbus_message_iter_next(&fields) || dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_BOOLEAN) return false;
    dbus_message_iter_get_basic(&fields, &has_alpha);
    if (!dbus_message_iter_next(&fields) || dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_INT32) return false;
    dbus_message_iter_get_basic(&fields, &bps);
    if (!dbus_message_iter_next(&fields) || dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_INT32) return false;
    dbus_message_iter_get_basic(&fields, &channels);
    if (!dbus_message_iter_next(&fields) || dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_ARRAY) return false;

    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || bps != 8 || (channels != 3 && channels != 4)) {
        return false;
    }
    const int64_t min_row = static_cast<int64_t>(w) * channels;
    if (rowstride < min_row || rowstride > 2048 * 4 * 4) {
        return false;
    }

    DBusMessageIter arr;
    dbus_message_iter_recurse(&fields, &arr);
    if (dbus_message_iter_get_arg_type(&arr) != DBUS_TYPE_BYTE) return false;
    const uint8_t* raw = nullptr;
    int n_bytes = 0;
    dbus_message_iter_get_fixed_array(&arr, &raw, &n_bytes);
    const int64_t required_bytes = static_cast<int64_t>(h - 1) * rowstride + min_row;
    if (!raw || n_bytes < 0 || static_cast<int64_t>(n_bytes) < required_bytes) return false;

    out_icon.width = kIconBoxSize;
    out_icon.height = kIconBoxSize;
    out_icon.pixels.assign(static_cast<size_t>(kIconBoxSize) * kIconBoxSize, 0x1e2534);
    for (int dy = 0; dy < kIconBoxSize; ++dy) {
        const int sy = std::clamp((dy * h) / kIconBoxSize, 0, h - 1);
        for (int dx = 0; dx < kIconBoxSize; ++dx) {
            const int sx = std::clamp((dx * w) / kIconBoxSize, 0, w - 1);
            const uint8_t* px = raw + sy * rowstride + sx * channels;
            uint32_t r = px[0];
            uint32_t g = px[1];
            uint32_t b = px[2];
            if (has_alpha && channels == 4) {
                const uint32_t a = px[3];
                const uint32_t inv = 255u - a;
                r = (r * a + 0x1eu * inv) / 255u;
                g = (g * a + 0x25u * inv) / 255u;
                b = (b * a + 0x34u * inv) / 255u;
            }
            out_icon.pixels[static_cast<size_t>(dy) * kIconBoxSize + dx] = (r << 16) | (g << 8) | b;
        }
    }
    return true;
}

bool NotifyDaemon::resolve_icon_image(const std::string& app_icon,
                                      const std::string& image_path,
                                      const std::string& desktop_entry,
                                      ImageBuffer& out_icon) {
    auto try_file = [&](std::string candidate) -> bool {
        if (candidate.empty()) return false;
        if (candidate.rfind("file://", 0) == 0) {
            candidate = candidate.substr(7);
        }
        if (candidate.empty() || candidate[0] != '/') return false;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(candidate, ec)) return false;
        ImageBuffer img = load_image_cover_scaled(candidate, kIconBoxSize, kIconBoxSize);
        if (img.width == kIconBoxSize && img.height == kIconBoxSize && !img.pixels.empty()) {
            out_icon = std::move(img);
            return true;
        }
        return false;
    };

    if (try_file(image_path)) return true;
    if (try_file(app_icon)) return true;

    // Try matching registered desktop apps or icon names via AppRegistry
    const std::string query_list[3] = {app_icon, desktop_entry, image_path};
    for (const auto& q : query_list) {
        if (q.empty()) continue;
        const std::string ql = to_lower_ascii(q);
        for (const auto& app : app_registry_.apps()) {
            if (to_lower_ascii(app.icon_name) == ql ||
                to_lower_ascii(app.id) == ql ||
                to_lower_ascii(app.wm_class) == ql ||
                to_lower_ascii(app.name) == ql) {
                out_icon.width = kIconBoxSize;
                out_icon.height = kIconBoxSize;
                out_icon.pixels.assign(static_cast<size_t>(kIconBoxSize) * kIconBoxSize, 0x1d2433);
                const FontRenderer& f = has_bold_font_ ? font_bold_ : font_regular_;
                app_registry_.draw_app_icon(out_icon, app, 0, 0, kIconBoxSize, f);
                return true;
            }
        }
        // Check standard system icon dirs for common freedesktop icon names (dialog-information, etc.)
        const char* icon_dirs[] = {
            "/usr/share/icons/hicolor/48x48/apps",
            "/usr/share/icons/hicolor/64x64/apps",
            "/usr/share/icons/hicolor/32x32/apps",
            "/usr/share/icons/hicolor/48x48/status",
            "/usr/share/icons/Adwaita/48x48/legacy",
            "/usr/share/icons/Adwaita/48x48/status",
            "/usr/share/icons/gnome/48x48/status",
            "/usr/share/icons/Yaru/48x48/status",
            "/usr/share/icons/Yaru/48x48/apps",
            "/usr/share/pixmaps",
        };
        for (const char* dir : icon_dirs) {
            if (try_file(std::string(dir) + "/" + q + ".png")) return true;
        }
    }
    return false;
}

DBusHandlerResult NotifyDaemon::handle_notify_call(DBusConnection* conn, DBusMessage* msg) {
    DBusMessageIter args;
    if (!dbus_message_iter_init(msg, &args)) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    const char* app_name_c = "";
    uint32_t replaces_id = 0;
    const char* app_icon_c = "";
    const char* summary_c = "";
    const char* body_c = "";
    int32_t expire_timeout = -1;

    if (dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_STRING) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    dbus_message_iter_get_basic(&args, &app_name_c);

    if (!dbus_message_iter_next(&args) || dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_UINT32)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    dbus_message_iter_get_basic(&args, &replaces_id);

    if (!dbus_message_iter_next(&args) || dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_STRING)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    dbus_message_iter_get_basic(&args, &app_icon_c);

    if (!dbus_message_iter_next(&args) || dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_STRING)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    dbus_message_iter_get_basic(&args, &summary_c);

    if (!dbus_message_iter_next(&args) || dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_STRING)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    dbus_message_iter_get_basic(&args, &body_c);

    // Actions array: alternating [key0, label0, key1, label1, ...]
    std::vector<NotifyAction> actions;
    if (!dbus_message_iter_next(&args) || dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_ARRAY)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    {
        DBusMessageIter arr;
        dbus_message_iter_recurse(&args, &arr);
        std::vector<std::string> flat;
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRING) {
            const char* s = "";
            dbus_message_iter_get_basic(&arr, &s);
            flat.emplace_back(s ? s : "");
            dbus_message_iter_next(&arr);
        }
        for (size_t i = 0; i + 1 < flat.size(); i += 2) {
            if (!flat[i].empty() && !flat[i + 1].empty()) {
                actions.push_back(NotifyAction{flat[i], flat[i + 1]});
            }
        }
    }

    // Hints dict: a{sv}
    uint8_t urgency = 1;
    std::string image_path;
    std::string desktop_entry;
    ImageBuffer custom_icon;
    bool has_custom_icon = false;
    if (!dbus_message_iter_next(&args) || dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_ARRAY)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    {
        DBusMessageIter dict;
        dbus_message_iter_recurse(&args, &dict);
        while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter entry;
            dbus_message_iter_recurse(&dict, &entry);
            if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
                const char* hk_c = "";
                dbus_message_iter_get_basic(&entry, &hk_c);
                const std::string hk = hk_c ? hk_c : "";
                if (dbus_message_iter_next(&entry) &&
                    dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                    DBusMessageIter var;
                    dbus_message_iter_recurse(&entry, &var);
                    const int vtype = dbus_message_iter_get_arg_type(&var);
                    if (hk == "urgency") {
                        if (vtype == DBUS_TYPE_BYTE) {
                            uint8_t u = 1;
                            dbus_message_iter_get_basic(&var, &u);
                            urgency = std::min<uint8_t>(u, 2);
                        } else if (vtype == DBUS_TYPE_INT32) {
                            int32_t u = 1;
                            dbus_message_iter_get_basic(&var, &u);
                            urgency = static_cast<uint8_t>(std::clamp(u, 0, 2));
                        } else if (vtype == DBUS_TYPE_UINT32) {
                            uint32_t u = 1;
                            dbus_message_iter_get_basic(&var, &u);
                            urgency = static_cast<uint8_t>(std::min<uint32_t>(u, 2));
                        }
                    } else if ((hk == "image-data" || hk == "image_data" || hk == "icon_data") &&
                               vtype == DBUS_TYPE_STRUCT) {
                        if (decode_image_data_variant(&var, custom_icon)) {
                            has_custom_icon = true;
                        }
                    } else if ((hk == "image-path" || hk == "image_path") && vtype == DBUS_TYPE_STRING) {
                        const char* p = "";
                        dbus_message_iter_get_basic(&var, &p);
                        if (p && *p) image_path = p;
                    } else if (hk == "desktop-entry" && vtype == DBUS_TYPE_STRING) {
                        const char* de = "";
                        dbus_message_iter_get_basic(&var, &de);
                        if (de && *de) desktop_entry = de;
                    }
                }
            }
            dbus_message_iter_next(&dict);
        }
    }

    if (!dbus_message_iter_next(&args) || dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_INT32)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    dbus_message_iter_get_basic(&args, &expire_timeout);

    const uint32_t assigned_id = (replaces_id > 0) ? replaces_id : next_id_++;
    if (assigned_id >= next_id_) next_id_ = assigned_id + 1;

    NotifyItem item;
    item.id = assigned_id;
    item.app_name = (app_name_c && *app_name_c) ? app_name_c : "System";
    item.app_icon = app_icon_c ? app_icon_c : "";
    item.summary = (summary_c && *summary_c) ? strip_markup(summary_c) : item.app_name;
    item.body = body_c ? strip_markup(body_c) : "";
    item.urgency = urgency;
    item.timestamp = static_cast<int64_t>(std::time(nullptr));
    item.read = false;
    item.actions = std::move(actions);

    if (!has_custom_icon) {
        has_custom_icon = resolve_icon_image(item.app_icon, image_path, desktop_entry, custom_icon);
    }

    // Update or prepend into ring buffer
    auto existing_it = std::find_if(state_.notifications.begin(), state_.notifications.end(),
                                    [assigned_id](const NotifyItem& n) { return n.id == assigned_id; });
    if (existing_it != state_.notifications.end()) {
        state_.notifications.erase(existing_it);
    }
    state_.notifications.insert(state_.notifications.begin(), item);
    if (state_.notifications.size() > kMaxHistory) {
        state_.notifications.resize(kMaxHistory);
    }
    state_.unread_count = 0;
    for (const auto& n : state_.notifications) {
        if (!n.read) ++state_.unread_count;
    }

    // Reply immediately over D-Bus with the assigned ID
    DBusMessage* reply = dbus_message_new_method_return(msg);
    if (reply) {
        dbus_message_append_args(reply, DBUS_TYPE_UINT32, &assigned_id, DBUS_TYPE_INVALID);
        dbus_connection_send(conn, reply, nullptr);
        dbus_message_unref(reply);
    }

    // Reload settings in case accent or bar layout changed
    settings_ = load_lunar_settings();

    // Suppress visual toast if Do Not Disturb or Game Mode DND is active, while still logging & broadcasting
    const std::string game_dnd_path = "/tmp/lunar-dnd-" + std::to_string(static_cast<unsigned long>(getuid()));
    const bool game_mode_dnd = (access(game_dnd_path.c_str(), F_OK) == 0) && (urgency < 2);
    if (!state_.dnd && !game_mode_dnd) {
        int eff_ms = expire_timeout;
        if (eff_ms < 0) {
            if (urgency == 2) eff_ms = 0;       // Critical stays visible until dismissed
            else if (urgency == 0) eff_ms = 4500;
            else eff_ms = 5500;
        } else if (eff_ms > 0) {
            eff_ms = std::clamp(eff_ms, 1000, 120000);
        }
        create_or_update_toast(item, has_custom_icon ? &custom_icon : nullptr, eff_ms);
    }

    broadcast_state();
    return DBUS_HANDLER_RESULT_HANDLED;
}

void NotifyDaemon::emit_notification_closed(uint32_t id, uint32_t reason) {
    if (!dbus_) return;
    DBusMessage* sig = dbus_message_new_signal(
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications",
        "NotificationClosed");
    if (!sig) return;
    dbus_message_append_args(sig,
                             DBUS_TYPE_UINT32, &id,
                             DBUS_TYPE_UINT32, &reason,
                             DBUS_TYPE_INVALID);
    dbus_connection_send(dbus_, sig, nullptr);
    dbus_connection_flush(dbus_);
    dbus_message_unref(sig);
}

void NotifyDaemon::emit_action_invoked(uint32_t id, const std::string& action_key) {
    if (!dbus_) return;
    DBusMessage* sig = dbus_message_new_signal(
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications",
        "ActionInvoked");
    if (!sig) return;
    const char* key_c = action_key.c_str();
    dbus_message_append_args(sig,
                             DBUS_TYPE_UINT32, &id,
                             DBUS_TYPE_STRING, &key_c,
                             DBUS_TYPE_INVALID);
    dbus_connection_send(dbus_, sig, nullptr);
    dbus_connection_flush(dbus_);
    dbus_message_unref(sig);
}

int NotifyDaemon::compute_top_offset() const {
    const std::string lay = to_lower_ascii(settings_.panel_layout);
    if (lay == "floating-top") {
        return 68;
    }
    if (lay == "top" || lay == "taskbar-top") {
        return 44;
    }
    return 16;
}

int NotifyDaemon::find_toast_by_window(xcb_window_t w) const {
    for (size_t i = 0; i < toasts_.size(); ++i) {
        if (toasts_[i].win == w) return static_cast<int>(i);
    }
    return -1;
}

int NotifyDaemon::find_toast_by_id(uint32_t id) const {
    for (size_t i = 0; i < toasts_.size(); ++i) {
        if (toasts_[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

void NotifyDaemon::create_or_update_toast(const NotifyItem& item,
                                          const ImageBuffer* icon_opt,
                                          int expire_ms) {
    compositor_active_ = is_compositor_active(conn_, screen_idx_);

    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const int text_max_w = static_cast<int>(kToastWidth) - 88;
    const auto sum_lines = f_bold.wrap_text_lines(item.summary, 13, text_max_w, 2);
    const auto body_lines = item.body.empty()
                                ? std::vector<std::string>{}
                                : f_reg.wrap_text_lines(item.body, 11, text_max_w, 3);

    int visible_actions = 0;
    for (const auto& act : item.actions) {
        if (act.key != "default") ++visible_actions;
    }

    int calc_h = 34 + static_cast<int>(sum_lines.size()) * 17 +
                 static_cast<int>(body_lines.size()) * 15 + 14;
    if (visible_actions > 0) calc_h += 34;
    const uint16_t toast_h = static_cast<uint16_t>(std::clamp(calc_h, 74, 210));

    int idx = find_toast_by_id(item.id);
    if (idx < 0) {
        while (toasts_.size() >= kMaxVisibleToasts) {
            destroy_toast_at(toasts_.size() - 1, 1, true);
        }

        ToastWindow tw;
        tw.id = item.id;
        tw.item = item;
        if (icon_opt && !icon_opt->pixels.empty()) {
            tw.custom_icon = *icon_opt;
            tw.has_custom_icon = true;
        }
        tw.width = kToastWidth;
        tw.height = toast_h;
        tw.has_timeout = (expire_ms > 0);
        tw.remaining_ms = expire_ms;
        tw.last_tick = std::chrono::steady_clock::now();

        tw.win = xcb_generate_id(conn_);
        const uint32_t ev_mask =
            XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS |
            XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW |
            XCB_EVENT_MASK_POINTER_MOTION;

        if (toast_depth_ == 32 && argb_visual_ != XCB_NONE) {
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
            const uint32_t vals[] = {0, 0, 1, ev_mask, argb_colormap_};
            xcb_create_window(conn_, 32, tw.win, screen_->root,
                              0, 0, tw.width, tw.height, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, argb_visual_, mask, vals);
        } else {
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
            const uint32_t vals[] = {0x141923, 0x334155, 1, ev_mask};
            xcb_create_window(conn_, XCB_COPY_FROM_PARENT, tw.win, screen_->root,
                              0, 0, tw.width, tw.height, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, screen_->root_visual, mask, vals);
        }

        if (net_wm_window_type_atom_ != XCB_ATOM_NONE &&
            net_wm_type_notification_atom_ != XCB_ATOM_NONE) {
            xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, tw.win,
                                net_wm_window_type_atom_, XCB_ATOM_ATOM, 32, 1,
                                &net_wm_type_notification_atom_);
        }
        const char* title = "lunar-notify-toast";
        if (net_wm_name_atom_ != XCB_ATOM_NONE && utf8_string_atom_ != XCB_ATOM_NONE) {
            xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, tw.win,
                                net_wm_name_atom_, utf8_string_atom_, 8,
                                static_cast<uint32_t>(std::strlen(title)), title);
        }
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, tw.win,
                            XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                            static_cast<uint32_t>(std::strlen(title)), title);
        static constexpr char kWmClass[] = "lunar-notify\0LunarNotify";
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, tw.win,
                            XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                            static_cast<uint32_t>(sizeof(kWmClass)), kWmClass);

        tw.backbuf = xcb_generate_id(conn_);
        xcb_create_pixmap(conn_, toast_depth_, tw.backbuf, tw.win, tw.width, tw.height);
        tw.gc = xcb_generate_id(conn_);
        uint32_t gc_vals[] = {0};
        xcb_create_gc(conn_, tw.gc, tw.backbuf, XCB_GC_GRAPHICS_EXPOSURES, gc_vals);

        toasts_.insert(toasts_.begin(), std::move(tw));
        idx = 0;
    } else {
        auto& tw = toasts_[static_cast<size_t>(idx)];
        tw.item = item;
        if (icon_opt && !icon_opt->pixels.empty()) {
            tw.custom_icon = *icon_opt;
            tw.has_custom_icon = true;
        }
        tw.has_timeout = (expire_ms > 0);
        tw.remaining_ms = expire_ms;
        tw.last_tick = std::chrono::steady_clock::now();
        if (tw.height != toast_h) {
            xcb_unmap_window(conn_, tw.win);
            xcb_flush(conn_);
            tw.height = toast_h;
            if (tw.backbuf != XCB_PIXMAP_NONE) xcb_free_pixmap(conn_, tw.backbuf);
            tw.backbuf = xcb_generate_id(conn_);
            xcb_create_pixmap(conn_, toast_depth_, tw.backbuf, tw.win, tw.width, tw.height);
        }
    }

    layout_toasts();
    render_toast(toasts_[static_cast<size_t>(idx)]);
    xcb_map_window(conn_, toasts_[static_cast<size_t>(idx)].win);
    uint32_t raise_val = XCB_STACK_MODE_ABOVE;
    xcb_configure_window(conn_, toasts_[static_cast<size_t>(idx)].win,
                         XCB_CONFIG_WINDOW_STACK_MODE, &raise_val);
    xcb_flush(conn_);
}

void NotifyDaemon::destroy_toast_at(size_t idx, uint32_t dbus_reason, bool emit_signal) {
    if (idx >= toasts_.size()) return;
    const uint32_t id = toasts_[idx].id;
    if (conn_) {
        if (toasts_[idx].gc != XCB_NONE) xcb_free_gc(conn_, toasts_[idx].gc);
        if (toasts_[idx].backbuf != XCB_PIXMAP_NONE) xcb_free_pixmap(conn_, toasts_[idx].backbuf);
        if (toasts_[idx].win != XCB_WINDOW_NONE) xcb_destroy_window(conn_, toasts_[idx].win);
    }
    toasts_.erase(toasts_.begin() + static_cast<ptrdiff_t>(idx));
    layout_toasts();
    if (conn_) xcb_flush(conn_);
    if (emit_signal) {
        emit_notification_closed(id, dbus_reason);
    }
}

void NotifyDaemon::close_all_toasts(uint32_t dbus_reason, bool emit_signal) {
    while (!toasts_.empty()) {
        destroy_toast_at(0, dbus_reason, emit_signal);
    }
}

void NotifyDaemon::dismiss_notification(uint32_t id, uint32_t dbus_reason) {
    const int tidx = find_toast_by_id(id);
    if (tidx >= 0) {
        destroy_toast_at(static_cast<size_t>(tidx), dbus_reason, true);
    }
    auto it = std::find_if(state_.notifications.begin(), state_.notifications.end(),
                           [id](const NotifyItem& n) { return n.id == id; });
    if (it != state_.notifications.end()) {
        state_.notifications.erase(it);
    }
    state_.unread_count = 0;
    for (const auto& n : state_.notifications) {
        if (!n.read) ++state_.unread_count;
    }
    broadcast_state();
}

void NotifyDaemon::clear_all_notifications() {
    close_all_toasts(2, true);
    state_.notifications.clear();
    state_.unread_count = 0;
    broadcast_state();
}

void NotifyDaemon::set_dnd(bool enabled) {
    state_.dnd = enabled;
    save_dnd_state();
    if (enabled) {
        close_all_toasts(2, true);
    }
    broadcast_state();
}

void NotifyDaemon::mark_all_read() {
    bool changed = (state_.unread_count != 0);
    for (auto& n : state_.notifications) {
        if (!n.read) {
            n.read = true;
            changed = true;
        }
    }
    state_.unread_count = 0;
    if (changed) {
        broadcast_state();
    }
}

void NotifyDaemon::layout_toasts() {
    if (!conn_ || !screen_ || toasts_.empty()) return;
    const MonitorInfo prim = primary_monitor(query_monitors(conn_, screen_));
    const int tx = prim.rect.x + static_cast<int>(prim.rect.width) - kToastWidth - kToastMarginRight;
    int cur_y = prim.rect.y + compute_top_offset();

    for (auto& t : toasts_) {
        t.x = static_cast<int16_t>(std::max<int>(prim.rect.x + 8, tx));
        t.y = static_cast<int16_t>(cur_y);
        const uint32_t vals[] = {
            static_cast<uint32_t>(static_cast<int32_t>(t.x)),
            static_cast<uint32_t>(static_cast<int32_t>(t.y)),
            t.width,
            t.height,
            XCB_STACK_MODE_ABOVE
        };
        xcb_configure_window(conn_, t.win,
                             XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                                 XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
                                 XCB_CONFIG_WINDOW_STACK_MODE,
                             vals);
        if (!compositor_active_) {
            apply_rounded_shape(conn_, t.win, t.width, t.height, 12, 0);
        }
        cur_y += static_cast<int>(t.height) + kToastGapY;
    }
}

void NotifyDaemon::render_toast(ToastWindow& t) {
    if (!conn_ || t.backbuf == XCB_PIXMAP_NONE || t.gc == XCB_NONE) return;

    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);

    uint32_t urgency_col = acc;
    if (t.item.urgency == 2) urgency_col = 0xef4444;
    else if (t.item.urgency == 0) urgency_col = 0x64748b;

    t.canvas.width = t.width;
    t.canvas.height = t.height;
    t.canvas.pixels.assign(static_cast<size_t>(t.width) * t.height, 0x141923);

    // Subtle glass sheen at top + outer hairline
    fill_rect_alpha(t.canvas, 0, 0, t.width, 28, 0xffffff, 0.035f);
    stroke_rounded_rect_aa(t.canvas, 0.5f, 0.5f,
                           static_cast<float>(t.width - 1),
                           static_cast<float>(t.height - 1),
                           11.5f, 1.0f,
                           t.item.urgency == 2 ? 0xef4444 : 0x334155,
                           t.item.urgency == 2 ? 0.78f : 0.85f);

    // Urgency accent stripe on left edge
    fill_rounded_rect_aa(t.canvas, 5.0f, 10.0f, 3.5f,
                         static_cast<float>(t.height - 20), 2.0f, urgency_col, 0.96f);

    // Icon box (36x36)
    const int icon_x = 16;
    const int icon_y = 16;
    if (t.has_custom_icon && t.custom_icon.width == kIconBoxSize &&
        t.custom_icon.height == kIconBoxSize) {
        blit_rounded_image(t.canvas, t.custom_icon, icon_x, icon_y, 8.0f);
    } else {
        fill_rounded_rect_aa(t.canvas, static_cast<float>(icon_x), static_cast<float>(icon_y),
                             static_cast<float>(kIconBoxSize), static_cast<float>(kIconBoxSize),
                             9.0f, urgency_col, 0.22f);
        stroke_rounded_rect_aa(t.canvas, static_cast<float>(icon_x) + 0.5f,
                               static_cast<float>(icon_y) + 0.5f,
                               static_cast<float>(kIconBoxSize - 1),
                               static_cast<float>(kIconBoxSize - 1),
                               8.5f, 1.0f, urgency_col, 0.55f);
        std::string letter = t.item.app_name.empty() ? "L" : t.item.app_name.substr(0, 1);
        letter[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(letter[0])));
        const int lw = f_bold.measure_text(letter, 15);
        f_bold.draw_text(t.canvas, icon_x + std::max(4, (kIconBoxSize - lw) / 2),
                         icon_y + 24, letter, 15, 0xf8fafc);
    }

    // Close button (top-right)
    t.close_w = 22;
    t.close_h = 22;
    t.close_x = static_cast<int>(t.width) - 30;
    t.close_y = 9;
    fill_rounded_rect_aa(t.canvas, static_cast<float>(t.close_x), static_cast<float>(t.close_y),
                         static_cast<float>(t.close_w), static_cast<float>(t.close_h),
                         6.0f, 0xffffff, t.hover_close ? 0.18f : 0.07f);
    draw_line_aa(t.canvas, static_cast<float>(t.close_x + 7), static_cast<float>(t.close_y + 7),
                 static_cast<float>(t.close_x + 15), static_cast<float>(t.close_y + 15),
                 1.4f, 0xe2e8f0, 0.90f);
    draw_line_aa(t.canvas, static_cast<float>(t.close_x + 15), static_cast<float>(t.close_y + 7),
                 static_cast<float>(t.close_x + 7), static_cast<float>(t.close_y + 15),
                 1.4f, 0xe2e8f0, 0.90f);

    // Header: App Name + Urgency tag for Critical
    const int text_x = 62;
    const int text_max_w = static_cast<int>(t.width) - 96;
    std::string app_hdr = t.item.app_name;
    if (t.item.urgency == 2) app_hdr += "  •  URGENT";
    const std::string app_ell = f_bold.ellipsize_text(app_hdr, 10, text_max_w);
    f_bold.draw_text(t.canvas, text_x, 22, app_ell, 10,
                     t.item.urgency == 2 ? 0xfca5a5 : 0x94a3b8);

    // Summary (up to 2 lines)
    const auto sum_lines = f_bold.wrap_text_lines(t.item.summary, 13, text_max_w + 10, 2);
    int cur_y = 40;
    for (const auto& line : sum_lines) {
        f_bold.draw_text(t.canvas, text_x, cur_y, line, 13, 0xf8fafc);
        cur_y += 17;
    }

    // Body (up to 3 lines)
    if (!t.item.body.empty()) {
        const auto body_lines = f_reg.wrap_text_lines(t.item.body, 11, text_max_w + 10, 3);
        for (const auto& line : body_lines) {
            f_reg.draw_text(t.canvas, text_x, cur_y, line, 11, 0xcbd5e1);
            cur_y += 15;
        }
    }

    // Action buttons row
    t.action_rects.clear();
    std::vector<NotifyAction> vis_acts;
    for (const auto& a : t.item.actions) {
        if (a.key != "default") vis_acts.push_back(a);
    }
    if (!vis_acts.empty()) {
        const int btn_y = static_cast<int>(t.height) - 32;
        const int btn_h = 22;
        int bx = text_x;
        const int max_x = static_cast<int>(t.width) - 12;
        for (size_t i = 0; i < vis_acts.size() && i < 3; ++i) {
            const std::string lbl = f_bold.ellipsize_text(vis_acts[i].label, 10, 96);
            const int bw = std::clamp(f_bold.measure_text(lbl, 10) + 18, 48, 112);
            if (bx + bw > max_x) break;
            const bool hov = (t.hover_action_idx == static_cast<int>(i));
            fill_rounded_rect_aa(t.canvas, static_cast<float>(bx), static_cast<float>(btn_y),
                                 static_cast<float>(bw), static_cast<float>(btn_h),
                                 6.0f, hov ? acc : 0xffffff, hov ? 0.34f : 0.10f);
            stroke_rounded_rect_aa(t.canvas, static_cast<float>(bx) + 0.5f,
                                   static_cast<float>(btn_y) + 0.5f,
                                   static_cast<float>(bw - 1), static_cast<float>(btn_h - 1),
                                   5.5f, 1.0f, hov ? acc : 0x475569, hov ? 0.85f : 0.55f);
            const int tw = f_bold.measure_text(lbl, 10);
            f_bold.draw_text(t.canvas, bx + std::max(4, (bw - tw) / 2), btn_y + 15, lbl, 10, 0xf8fafc);
            t.action_rects.push_back(ActionHitRect{bx, btn_y, bw, btn_h, vis_acts[i].key, vis_acts[i].label});
            bx += bw + 6;
        }
    }

    if (toast_depth_ == 32) {
        fill_toast_argb32_premul(t.canvas.pixels, t.argb_buf, kToastGlassAlpha);
        xcb_put_image(conn_, XCB_IMAGE_FORMAT_Z_PIXMAP, t.backbuf, t.gc,
                      t.width, t.height, 0, 0, 0, 32,
                      static_cast<uint32_t>(t.argb_buf.size() * sizeof(uint32_t)),
                      reinterpret_cast<const uint8_t*>(t.argb_buf.data()));
    } else {
        upload_pixels_to_drawable(conn_, screen_, t.backbuf, t.gc,
                                  t.width, t.height, t.canvas.pixels);
    }
    xcb_copy_area(conn_, t.backbuf, t.win, t.gc, 0, 0, 0, 0, t.width, t.height);
}

void NotifyDaemon::destroy_osd() {
    if (conn_) {
        if (osd_.gc != XCB_NONE) {
            xcb_free_gc(conn_, osd_.gc);
            osd_.gc = XCB_NONE;
        }
        if (osd_.backbuf != XCB_PIXMAP_NONE) {
            xcb_free_pixmap(conn_, osd_.backbuf);
            osd_.backbuf = XCB_PIXMAP_NONE;
        }
        if (osd_.win != XCB_WINDOW_NONE) {
            xcb_destroy_window(conn_, osd_.win);
            osd_.win = XCB_WINDOW_NONE;
        }
    }
    osd_.visible = false;
    osd_.remaining_ms = 0;
}

void NotifyDaemon::hide_osd() {
    if (!osd_.visible) return;
    osd_.visible = false;
    osd_.remaining_ms = 0;
    if (conn_ && osd_.win != XCB_WINDOW_NONE) {
        xcb_unmap_window(conn_, osd_.win);
        xcb_flush(conn_);
    }
}

void NotifyDaemon::show_osd(const std::string& kind, const std::string& label, int value, bool muted) {
    if (!conn_ || !screen_) return;
    settings_ = load_lunar_settings();
    compositor_active_ = is_compositor_active(conn_, screen_idx_);

    osd_.kind = kind.empty() ? "volume" : kind;
    osd_.label = label;
    osd_.value = value;
    osd_.muted = muted;
    osd_.remaining_ms = 1650;

    const MonitorInfo prim = primary_monitor(query_monitors(conn_, screen_));
    const int ox = prim.rect.x + std::max(0, (static_cast<int>(prim.rect.width) - osd_.width) / 2);
    const int oy = prim.rect.y + std::max(24, static_cast<int>(prim.rect.height) - osd_.height - 112);

    if (osd_.win == XCB_WINDOW_NONE) {
        osd_.win = xcb_generate_id(conn_);
        const uint32_t ev_mask = XCB_EVENT_MASK_EXPOSURE;
        if (toast_depth_ == 32 && argb_visual_ != XCB_NONE) {
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
            const uint32_t vals[] = {0, 0, 1, ev_mask, argb_colormap_};
            xcb_create_window(conn_, 32, osd_.win, screen_->root,
                              static_cast<int16_t>(ox), static_cast<int16_t>(oy),
                              osd_.width, osd_.height, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, argb_visual_, mask, vals);
        } else {
            const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                                  XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
            const uint32_t vals[] = {0x141923, 0x334155, 1, ev_mask};
            xcb_create_window(conn_, XCB_COPY_FROM_PARENT, osd_.win, screen_->root,
                              static_cast<int16_t>(ox), static_cast<int16_t>(oy),
                              osd_.width, osd_.height, 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, screen_->root_visual, mask, vals);
        }
        const char* title = "lunar-osd";
        if (net_wm_window_type_atom_ != XCB_ATOM_NONE &&
            net_wm_type_notification_atom_ != XCB_ATOM_NONE) {
            xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, osd_.win,
                                net_wm_window_type_atom_, XCB_ATOM_ATOM, 32, 1,
                                &net_wm_type_notification_atom_);
        }
        if (net_wm_name_atom_ != XCB_ATOM_NONE && utf8_string_atom_ != XCB_ATOM_NONE) {
            xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, osd_.win,
                                net_wm_name_atom_, utf8_string_atom_, 8,
                                static_cast<uint32_t>(std::strlen(title)), title);
        }
        osd_.backbuf = xcb_generate_id(conn_);
        xcb_create_pixmap(conn_, toast_depth_, osd_.backbuf, osd_.win, osd_.width, osd_.height);
        osd_.gc = xcb_generate_id(conn_);
        uint32_t gc_vals[] = {0};
        xcb_create_gc(conn_, osd_.gc, osd_.backbuf, XCB_GC_GRAPHICS_EXPOSURES, gc_vals);
        set_window_input_passthrough(conn_, osd_.win, true);
    }

    const uint32_t cfg[] = {
        static_cast<uint32_t>(static_cast<int32_t>(ox)),
        static_cast<uint32_t>(static_cast<int32_t>(oy)),
        XCB_STACK_MODE_ABOVE
    };
    xcb_configure_window(conn_, osd_.win,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_STACK_MODE,
                         cfg);
    if (!compositor_active_) {
        apply_rounded_shape(conn_, osd_.win, osd_.width, osd_.height, 14, 0);
    }
    render_osd();
    if (!osd_.visible) {
        xcb_map_window(conn_, osd_.win);
        osd_.visible = true;
    }
    xcb_flush(conn_);
}

void NotifyDaemon::render_osd() {
    if (!conn_ || osd_.backbuf == XCB_PIXMAP_NONE || osd_.gc == XCB_NONE) return;
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t bar_col = osd_.muted ? 0xef4444u : acc;

    osd_.canvas.width = osd_.width;
    osd_.canvas.height = osd_.height;
    osd_.canvas.pixels.assign(static_cast<size_t>(osd_.width) * osd_.height, 0x111622);

    fill_rect_alpha(osd_.canvas, 0, 0, osd_.width, 24, 0xffffff, 0.04f);
    stroke_rounded_rect_aa(osd_.canvas, 0.5f, 0.5f,
                           static_cast<float>(osd_.width - 1),
                           static_cast<float>(osd_.height - 1),
                           13.5f, 1.0f, 0x334155, 0.85f);

    // Icon badge (38x38)
    fill_rounded_rect_aa(osd_.canvas, 14.0f, 14.0f, 38.0f, 38.0f, 10.0f, bar_col, 0.22f);
    stroke_rounded_rect_aa(osd_.canvas, 14.5f, 14.5f, 37.0f, 37.0f, 9.5f, 1.0f, bar_col, 0.55f);
    std::string tag = "VOL";
    if (osd_.muted || osd_.kind == "mute") tag = "MUT";
    else if (osd_.kind == "brightness") tag = "BRI";
    else if (osd_.kind == "media") tag = "PLY";
    const int tw = f_bold.measure_text(tag, 10);
    f_bold.draw_text(osd_.canvas, 14 + std::max(3, (38 - tw) / 2), 37, tag, 10, 0xf8fafc);

    // Title & value
    const std::string title = osd_.label.empty()
        ? (osd_.kind == "brightness" ? "Brightness" : (osd_.kind == "media" ? "Media" : (osd_.muted ? "Muted" : "Volume")))
        : osd_.label;
    const std::string title_ell = f_bold.ellipsize_text(title, 12, static_cast<int>(osd_.width) - 120);
    f_bold.draw_text(osd_.canvas, 64, osd_.value >= 0 ? 28 : 37, title_ell, 12, 0xf8fafc);

    if (osd_.value >= 0) {
        const int pct = std::clamp(osd_.value, 0, 150);
        const std::string val_s = osd_.muted ? "Muted" : (std::to_string(pct) + "%");
        const int vw = f_reg.measure_text(val_s, 11);
        f_reg.draw_text(osd_.canvas, static_cast<int>(osd_.width) - 18 - vw, 28, val_s, 11,
                        osd_.muted ? 0xfca5a5 : 0xcbd5e1);

        // Progress bar
        const float bx = 64.0f;
        const float by = 40.0f;
        const float bw = static_cast<float>(osd_.width) - 82.0f;
        const float bh = 8.0f;
        fill_rounded_rect_aa(osd_.canvas, bx, by, bw, bh, 4.0f, 0x334155, 0.70f);
        const float frac = osd_.muted ? 0.0f : std::clamp(static_cast<float>(pct) / 100.0f, 0.0f, 1.0f);
        if (frac > 0.01f) {
            fill_rounded_rect_aa(osd_.canvas, bx, by, std::max(8.0f, bw * frac), bh, 4.0f, bar_col, 0.96f);
        }
    }

    if (toast_depth_ == 32) {
        fill_toast_argb32_premul(osd_.canvas.pixels, osd_.argb_buf, kToastGlassAlpha);
        xcb_put_image(conn_, XCB_IMAGE_FORMAT_Z_PIXMAP, osd_.backbuf, osd_.gc,
                      osd_.width, osd_.height, 0, 0, 0, 32,
                      static_cast<uint32_t>(osd_.argb_buf.size() * sizeof(uint32_t)),
                      reinterpret_cast<const uint8_t*>(osd_.argb_buf.data()));
    } else {
        upload_pixels_to_drawable(conn_, screen_, osd_.backbuf, osd_.gc,
                                  osd_.width, osd_.height, osd_.canvas.pixels);
    }
    xcb_copy_area(conn_, osd_.backbuf, osd_.win, osd_.gc, 0, 0, 0, 0, osd_.width, osd_.height);
}

void NotifyDaemon::tick_toasts(int elapsed_ms) {
    if (elapsed_ms <= 0) return;
    if (osd_.visible) {
        osd_.remaining_ms -= elapsed_ms;
        if (osd_.remaining_ms <= 0) {
            hide_osd();
        }
    }
    if (toasts_.empty()) return;
    for (int i = static_cast<int>(toasts_.size()) - 1; i >= 0; --i) {
        auto& t = toasts_[static_cast<size_t>(i)];
        if (!t.has_timeout || t.hovered) continue;
        t.remaining_ms -= elapsed_ms;
        if (t.remaining_ms <= 0) {
            destroy_toast_at(static_cast<size_t>(i), 1, true);
        }
    }
}

void NotifyDaemon::handle_x11_event(xcb_generic_event_t* ev) {
    const uint8_t type = ev->response_type & ~0x80;
    if (type == XCB_EXPOSE) {
        const auto* e = reinterpret_cast<const xcb_expose_event_t*>(ev);
        if (e->count == 0) {
            if (osd_.visible && e->window == osd_.win) {
                render_osd();
                xcb_flush(conn_);
                return;
            }
            const int idx = find_toast_by_window(e->window);
            if (idx >= 0) {
                render_toast(toasts_[static_cast<size_t>(idx)]);
                xcb_flush(conn_);
            }
        }
    } else if (type == XCB_ENTER_NOTIFY) {
        const auto* e = reinterpret_cast<const xcb_enter_notify_event_t*>(ev);
        const int idx = find_toast_by_window(e->event);
        if (idx >= 0) {
            toasts_[static_cast<size_t>(idx)].hovered = true;
        }
    } else if (type == XCB_LEAVE_NOTIFY) {
        const auto* e = reinterpret_cast<const xcb_leave_notify_event_t*>(ev);
        const int idx = find_toast_by_window(e->event);
        if (idx >= 0) {
            auto& t = toasts_[static_cast<size_t>(idx)];
            t.hovered = false;
            if (t.hover_close || t.hover_action_idx >= 0) {
                t.hover_close = false;
                t.hover_action_idx = -1;
                render_toast(t);
                xcb_flush(conn_);
            }
        }
    } else if (type == XCB_MOTION_NOTIFY) {
        const auto* e = reinterpret_cast<const xcb_motion_notify_event_t*>(ev);
        const int idx = find_toast_by_window(e->event);
        if (idx >= 0) {
            auto& t = toasts_[static_cast<size_t>(idx)];
            const bool hc = (e->event_x >= t.close_x && e->event_x <= t.close_x + t.close_w &&
                             e->event_y >= t.close_y && e->event_y <= t.close_y + t.close_h);
            int ha = -1;
            for (size_t a = 0; a < t.action_rects.size(); ++a) {
                const auto& r = t.action_rects[a];
                if (e->event_x >= r.x && e->event_x <= r.x + r.w &&
                    e->event_y >= r.y && e->event_y <= r.y + r.h) {
                    ha = static_cast<int>(a);
                    break;
                }
            }
            if (hc != t.hover_close || ha != t.hover_action_idx) {
                t.hover_close = hc;
                t.hover_action_idx = ha;
                render_toast(t);
                xcb_flush(conn_);
            }
        }
    } else if (type == XCB_BUTTON_PRESS) {
        const auto* e = reinterpret_cast<const xcb_button_press_event_t*>(ev);
        const int idx = find_toast_by_window(e->event);
        if (idx >= 0) {
            auto& t = toasts_[static_cast<size_t>(idx)];
            const uint32_t id = t.id;
            if (e->detail == XCB_BUTTON_INDEX_1) {
                for (const auto& r : t.action_rects) {
                    if (e->event_x >= r.x && e->event_x <= r.x + r.w &&
                        e->event_y >= r.y && e->event_y <= r.y + r.h) {
                        const std::string key = r.key;
                        emit_action_invoked(id, key);
                        destroy_toast_at(static_cast<size_t>(idx), 2, true);
                        return;
                    }
                }
                // Check if "default" action exists and click wasn't on close X
                const bool on_close = (e->event_x >= t.close_x && e->event_x <= t.close_x + t.close_w &&
                                       e->event_y >= t.close_y && e->event_y <= t.close_y + t.close_h);
                if (!on_close) {
                    for (const auto& a : t.item.actions) {
                        if (a.key == "default") {
                            emit_action_invoked(id, "default");
                            break;
                        }
                    }
                }
            }
            destroy_toast_at(static_cast<size_t>(idx), 2, true);
        }
    }
}

void NotifyDaemon::accept_ipc_clients() {
    while (listen_fd_ >= 0) {
        const int cfd = accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) break;
        if (clients_.size() >= 64) {
            close(cfd);
            continue;
        }
        clients_.push_back(IpcClient{cfd, false, {}});
    }
}

void NotifyDaemon::process_ipc_command(IpcClient& client, const std::string& line) {
    NotifyCommand cmd;
    if (!parse_notify_command_json(line, cmd)) return;

    if (cmd.cmd == "subscribe") {
        client.subscribed = true;
        write_all_nonblock(client.fd, serialize_notify_state_json(state_) + "\n");
    } else if (cmd.cmd == "get_state") {
        write_all_nonblock(client.fd, serialize_notify_state_json(state_) + "\n");
    } else if (cmd.cmd == "dismiss") {
        dismiss_notification(cmd.id, 2);
        if (!client.subscribed) {
            write_all_nonblock(client.fd, serialize_notify_state_json(state_) + "\n");
        }
    } else if (cmd.cmd == "clear_all") {
        clear_all_notifications();
        if (!client.subscribed) {
            write_all_nonblock(client.fd, serialize_notify_state_json(state_) + "\n");
        }
    } else if (cmd.cmd == "set_dnd") {
        set_dnd(cmd.has_dnd ? cmd.dnd : !state_.dnd);
        if (!client.subscribed) {
            write_all_nonblock(client.fd, serialize_notify_state_json(state_) + "\n");
        }
    } else if (cmd.cmd == "mark_read") {
        mark_all_read();
        if (!client.subscribed) {
            write_all_nonblock(client.fd, serialize_notify_state_json(state_) + "\n");
        }
    } else if (cmd.cmd == "osd") {
        show_osd(cmd.kind, cmd.label, cmd.value, cmd.muted);
    } else if (cmd.cmd == "invoke_action" && cmd.id > 0 && !cmd.action.empty()) {
        emit_action_invoked(cmd.id, cmd.action);
        const int tidx = find_toast_by_id(cmd.id);
        if (tidx >= 0) {
            destroy_toast_at(static_cast<size_t>(tidx), 2, true);
        }
        if (!client.subscribed) {
            write_all_nonblock(client.fd, serialize_notify_state_json(state_) + "\n");
        }
    }
}

void NotifyDaemon::handle_ipc_client_read(size_t idx) {
    if (idx >= clients_.size()) return;
    char buf[4096];
    while (true) {
        const ssize_t n = recv(clients_[idx].fd, buf, sizeof(buf), 0);
        if (n > 0) {
            clients_[idx].read_buf.append(buf, static_cast<size_t>(n));
            if (clients_[idx].read_buf.size() > 65536) {
                close(clients_[idx].fd);
                clients_[idx].fd = -1;
                return;
            }
            size_t nl = 0;
            while ((nl = clients_[idx].read_buf.find('\n')) != std::string::npos) {
                std::string line = clients_[idx].read_buf.substr(0, nl);
                clients_[idx].read_buf.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) {
                    process_ipc_command(clients_[idx], line);
                }
            }
        } else if (n == 0) {
            close(clients_[idx].fd);
            clients_[idx].fd = -1;
            return;
        } else {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                close(clients_[idx].fd);
                clients_[idx].fd = -1;
            }
            return;
        }
    }
}

int NotifyDaemon::run() {
    running_ = true;
    const int xfd = xcb_get_file_descriptor(conn_);
    int dbus_fd = -1;
    dbus_connection_get_unix_fd(dbus_, &dbus_fd);

    auto prev_tick = std::chrono::steady_clock::now();

    while (running_) {
        // Dispatch D-Bus incoming messages
        dbus_connection_read_write(dbus_, 0);
        while (dbus_connection_dispatch(dbus_) == DBUS_DISPATCH_DATA_REMAINS) {
        }
        dbus_connection_flush(dbus_);

        // Dispatch X11 events
        while (xcb_generic_event_t* ev = xcb_poll_for_event(conn_)) {
            handle_x11_event(ev);
            std::free(ev);
        }

        const auto now = std::chrono::steady_clock::now();
        const int elapsed_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - prev_tick).count());
        if (elapsed_ms >= 50) {
            prev_tick = now;
            tick_toasts(elapsed_ms);
        }

        if (xcb_connection_has_error(conn_)) {
            std::cerr << "lunar-notify: X11 connection lost\n";
            return 1;
        }
        if (!dbus_connection_get_is_connected(dbus_)) {
            std::cerr << "lunar-notify: D-Bus connection lost\n";
            return 1;
        }
        if (!running_) break;

        // Build pollfd vector: X11 + D-Bus + UNIX listener + IPC clients
        std::vector<pollfd> pfds;
        pfds.reserve(3 + clients_.size());
        pfds.push_back(pollfd{xfd, POLLIN, 0});
        const int dbus_slot = (dbus_fd >= 0) ? static_cast<int>(pfds.size()) : -1;
        if (dbus_fd >= 0) pfds.push_back(pollfd{dbus_fd, POLLIN, 0});
        const int listen_slot = (listen_fd_ >= 0) ? static_cast<int>(pfds.size()) : -1;
        if (listen_fd_ >= 0) pfds.push_back(pollfd{listen_fd_, POLLIN, 0});

        const size_t clients_start = pfds.size();
        for (const auto& c : clients_) {
            pfds.push_back(pollfd{c.fd, POLLIN, 0});
        }

        const int poll_ms = (toasts_.empty() && !osd_.visible) ? 250 : 60;
        const int ret = poll(pfds.data(), pfds.size(), poll_ms);
        if (ret < 0 && errno != EINTR) {
            break;
        }
        if (ret > 0) {
            if (listen_slot >= 0 && (pfds[static_cast<size_t>(listen_slot)].revents & POLLIN)) {
                accept_ipc_clients();
            }
            for (size_t i = 0; i < clients_.size() && (clients_start + i) < pfds.size(); ++i) {
                const short rev = pfds[clients_start + i].revents;
                if (rev & (POLLIN | POLLHUP | POLLERR)) {
                    handle_ipc_client_read(i);
                }
            }
            clients_.erase(
                std::remove_if(clients_.begin(), clients_.end(),
                               [](const IpcClient& c) { return c.fd < 0; }),
                clients_.end());
        }
        (void)dbus_slot;
    }

    return 0;
}

} // namespace lunar
