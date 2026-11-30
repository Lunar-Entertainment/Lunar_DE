#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <sstream>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace lunar {

struct NotifyAction {
    std::string key;
    std::string label;
};

struct NotifyItem {
    uint32_t id = 0;
    std::string app_name;
    std::string app_icon;
    std::string summary;
    std::string body;
    uint8_t urgency = 1; // 0 = low, 1 = normal, 2 = critical
    int64_t timestamp = 0;
    bool read = false;
    std::vector<NotifyAction> actions;
};

struct NotifyState {
    bool dnd = false;
    int unread_count = 0;
    std::vector<NotifyItem> notifications;
};

inline std::string lunar_notify_runtime_dir() {
    if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && *rt) {
        std::error_code ec;
        if (std::filesystem::is_directory(rt, ec)) {
            return std::string(rt);
        }
    }
    const std::string fallback = "/tmp/lunar-de-" + std::to_string(static_cast<unsigned long>(getuid()));
    std::error_code ec;
    std::filesystem::create_directories(fallback, ec);
    return fallback;
}

inline std::string lunar_notify_socket_path() {
    return lunar_notify_runtime_dir() + "/lunar-notify.sock";
}

inline std::string lunar_notify_state_file_path() {
    return lunar_notify_runtime_dir() + "/lunar-notify-state.json";
}

inline std::string notify_json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8]{};
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

inline std::string serialize_notify_state_json(const NotifyState& st) {
    std::ostringstream oss;
    oss << "{\"type\":\"state\",\"dnd\":" << (st.dnd ? "true" : "false")
        << ",\"unread_count\":" << st.unread_count
        << ",\"notifications\":[";
    for (size_t i = 0; i < st.notifications.size(); ++i) {
        if (i > 0) oss << ',';
        const auto& n = st.notifications[i];
        oss << "{\"id\":" << n.id
            << ",\"app_name\":\"" << notify_json_escape(n.app_name) << "\""
            << ",\"app_icon\":\"" << notify_json_escape(n.app_icon) << "\""
            << ",\"summary\":\"" << notify_json_escape(n.summary) << "\""
            << ",\"body\":\"" << notify_json_escape(n.body) << "\""
            << ",\"urgency\":" << static_cast<int>(n.urgency)
            << ",\"timestamp\":" << n.timestamp
            << ",\"read\":" << (n.read ? "true" : "false")
            << ",\"actions\":[";
        for (size_t a = 0; a < n.actions.size(); ++a) {
            if (a > 0) oss << ',';
            oss << "[\"" << notify_json_escape(n.actions[a].key) << "\",\""
                << notify_json_escape(n.actions[a].label) << "\"]";
        }
        oss << "]}";
    }
    oss << "]}";
    return oss.str();
}

namespace notify_json {

class Reader {
public:
    explicit Reader(const std::string& src) : s_(src) {}

    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
        }
    }

    bool consume(char ch) {
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    char peek() {
        skip_ws();
        return pos_ < s_.size() ? s_[pos_] : '\0';
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\' && pos_ < s_.size()) {
                char esc = s_[pos_++];
                switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u':
                    if (pos_ + 4 <= s_.size()) {
                        unsigned int cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s_[pos_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                        }
                        if (cp < 0x80) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                    }
                    break;
                default:
                    out.push_back(esc);
                    break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_int64(int64_t& out) {
        skip_ws();
        if (pos_ >= s_.size()) return false;
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        bool digits = false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            digits = true;
            ++pos_;
        }
        if (!digits) {
            pos_ = start;
            return false;
        }
        out = std::strtoll(s_.substr(start, pos_ - start).c_str(), nullptr, 10);
        return true;
    }

    bool parse_bool(bool& out) {
        skip_ws();
        if (s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = true;
            return true;
        }
        if (s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = false;
            return true;
        }
        return false;
    }

    bool skip_value() {
        skip_ws();
        if (pos_ >= s_.size()) return false;
        char c = s_[pos_];
        if (c == '"') {
            std::string tmp;
            return parse_string(tmp);
        }
        if (c == '{') {
            ++pos_;
            if (consume('}')) return true;
            while (pos_ < s_.size()) {
                std::string k;
                if (!parse_string(k)) return false;
                if (!consume(':')) return false;
                if (!skip_value()) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
            return false;
        }
        if (c == '[') {
            ++pos_;
            if (consume(']')) return true;
            while (pos_ < s_.size()) {
                if (!skip_value()) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
            return false;
        }
        if (s_.compare(pos_, 4, "true") == 0) { pos_ += 4; return true; }
        if (s_.compare(pos_, 5, "false") == 0) { pos_ += 5; return true; }
        if (s_.compare(pos_, 4, "null") == 0) { pos_ += 4; return true; }
        // Number
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            while (pos_ < s_.size() &&
                   (std::isdigit(static_cast<unsigned char>(s_[pos_])) ||
                    s_[pos_] == '-' || s_[pos_] == '+' || s_[pos_] == '.' ||
                    s_[pos_] == 'e' || s_[pos_] == 'E')) {
                ++pos_;
            }
            return true;
        }
        return false;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;
};

} // namespace notify_json

inline bool parse_notify_state_json(const std::string& json, NotifyState& out) {
    notify_json::Reader r(json);
    if (!r.consume('{')) return false;
    NotifyState tmp;
    if (r.consume('}')) {
        out = std::move(tmp);
        return true;
    }
    while (true) {
        std::string key;
        if (!r.parse_string(key)) return false;
        if (!r.consume(':')) return false;
        if (key == "dnd") {
            if (!r.parse_bool(tmp.dnd)) return false;
        } else if (key == "unread_count") {
            int64_t v = 0;
            if (!r.parse_int64(v)) return false;
            tmp.unread_count = static_cast<int>(v);
        } else if (key == "notifications") {
            if (!r.consume('[')) return false;
            if (!r.consume(']')) {
                while (true) {
                    if (!r.consume('{')) return false;
                    NotifyItem item;
                    if (!r.consume('}')) {
                        while (true) {
                            std::string ik;
                            if (!r.parse_string(ik)) return false;
                            if (!r.consume(':')) return false;
                            if (ik == "id") {
                                int64_t v = 0;
                                if (!r.parse_int64(v)) return false;
                                item.id = static_cast<uint32_t>(v);
                            } else if (ik == "app_name") {
                                if (!r.parse_string(item.app_name)) return false;
                            } else if (ik == "app_icon") {
                                if (!r.parse_string(item.app_icon)) return false;
                            } else if (ik == "summary") {
                                if (!r.parse_string(item.summary)) return false;
                            } else if (ik == "body") {
                                if (!r.parse_string(item.body)) return false;
                            } else if (ik == "urgency") {
                                int64_t v = 1;
                                if (!r.parse_int64(v)) return false;
                                item.urgency = static_cast<uint8_t>(v);
                            } else if (ik == "timestamp") {
                                if (!r.parse_int64(item.timestamp)) return false;
                            } else if (ik == "read") {
                                if (!r.parse_bool(item.read)) return false;
                            } else if (ik == "actions") {
                                if (!r.consume('[')) return false;
                                if (!r.consume(']')) {
                                    while (true) {
                                        if (!r.consume('[')) return false;
                                        NotifyAction act;
                                        if (!r.parse_string(act.key)) return false;
                                        if (!r.consume(',')) return false;
                                        if (!r.parse_string(act.label)) return false;
                                        if (!r.consume(']')) return false;
                                        item.actions.push_back(std::move(act));
                                        if (r.consume(']')) break;
                                        if (!r.consume(',')) return false;
                                    }
                                }
                            } else {
                                if (!r.skip_value()) return false;
                            }
                            if (r.consume('}')) break;
                            if (!r.consume(',')) return false;
                        }
                    }
                    tmp.notifications.push_back(std::move(item));
                    if (r.consume(']')) break;
                    if (!r.consume(',')) return false;
                }
            }
        } else {
            if (!r.skip_value()) return false;
        }
        if (r.consume('}')) break;
        if (!r.consume(',')) return false;
    }
    out = std::move(tmp);
    return true;
}

struct NotifyCommand {
    std::string cmd;
    uint32_t id = 0;
    bool dnd = false;
    bool has_dnd = false;
    std::string action;
    std::string kind;
    std::string label;
    int value = -1;
    bool muted = false;
};

inline bool parse_notify_command_json(const std::string& json, NotifyCommand& out) {
    notify_json::Reader r(json);
    if (!r.consume('{')) return false;
    NotifyCommand tmp;
    if (r.consume('}')) {
        out = std::move(tmp);
        return true;
    }
    while (true) {
        std::string key;
        if (!r.parse_string(key)) return false;
        if (!r.consume(':')) return false;
        if (key == "cmd") {
            if (!r.parse_string(tmp.cmd)) return false;
        } else if (key == "id") {
            int64_t v = 0;
            if (!r.parse_int64(v)) return false;
            tmp.id = static_cast<uint32_t>(v);
        } else if (key == "dnd") {
            if (!r.parse_bool(tmp.dnd)) return false;
            tmp.has_dnd = true;
        } else if (key == "action") {
            if (!r.parse_string(tmp.action)) return false;
        } else if (key == "kind") {
            if (!r.parse_string(tmp.kind)) return false;
        } else if (key == "label") {
            if (!r.parse_string(tmp.label)) return false;
        } else if (key == "value") {
            int64_t v = -1;
            if (!r.parse_int64(v)) return false;
            tmp.value = static_cast<int>(v);
        } else if (key == "muted") {
            if (!r.parse_bool(tmp.muted)) return false;
        } else {
            if (!r.skip_value()) return false;
        }
        if (r.consume('}')) break;
        if (!r.consume(',')) return false;
    }
    out = std::move(tmp);
    return !out.cmd.empty();
}

} // namespace lunar
