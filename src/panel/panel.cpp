#include "panel/panel.hpp"

#include <X11/keysym.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <string_view>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <xcb/xcb_icccm.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace lunar {

namespace {

inline void trim_panel_heap() noexcept {
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

// App Menu layout constants
constexpr uint16_t kAppMenuW = 716;
constexpr uint16_t kAppMenuH = 516;
constexpr int kAppCols = 4;
constexpr int kAppVisibleRows = 4;
constexpr int kAppPadX = 20;
constexpr int kSearchBoxY = 16;
constexpr int kSearchBoxH = 36;
constexpr int kCatRowY = 64;
constexpr int kCatRowH = 26;
constexpr int kGridTopY = 104;
constexpr int kCellW = 166;
constexpr int kCellH = 92;
constexpr int kIconSize = 40;
constexpr int kPaletteRowH = 34;
constexpr int kMaxPaletteItems = 5;

// Quick Settings layout constants
constexpr uint16_t kQuickW = 328;
constexpr uint16_t kQuickH = 368;
constexpr int kQsPad = 16;
constexpr int kVolRowY = 56;
constexpr int kVolMuteX = 16;
constexpr int kVolMuteW = 28;
constexpr int kSliderX = 52;
constexpr int kSliderW = 216;
constexpr int kSliderY = 60;
constexpr int kSliderH = 22;
constexpr int kTileY1 = 102;
constexpr int kTileY2 = 162;
constexpr int kTileY3 = 222;
constexpr int kTileW = 142;
constexpr int kTileH = 50;
constexpr int kTileX1 = 16;
constexpr int kTileX2 = 170;
constexpr int kMediaCardY = 282;
constexpr int kMediaCardH = 72;
constexpr int kMaxMixerStreams = 5;
constexpr int kMixerHeaderY = kMediaCardY + kMediaCardH + 10;
constexpr int kMixerRowStartY = kMixerHeaderY + 22;
constexpr int kMixerRowH = 42;
constexpr int kMixerMuteX = kQsPad + 8;
constexpr int kMixerMuteW = 22;
constexpr int kMixerSliderX = kQsPad + 36;
constexpr int kMixerSliderW = kQuickW - 2 * kQsPad - 48;

// Power Menu layout constants
constexpr uint16_t kPowerMenuW = 296;
constexpr uint16_t kPowerMenuH = 282;
constexpr int kPowerRowY = 54;
constexpr int kPowerRowH = 42;

// Wallpaper Picker layout constants
constexpr int kWpTabY = 54;
constexpr int kWpTabH = 26;
constexpr int kWpGridY = 94;
constexpr int kWpCols = 4;
constexpr int kWpVisibleRows = 3;
constexpr int kWpCellW = 160;
constexpr int kWpCellH = 122;
constexpr int kWpThumbW = 148;
constexpr int kWpThumbH = 82;
constexpr std::array<const char*, 5> kWpGroups = {
    "Live (40+)", "48 Free", "Zorin OS", "Custom", "All"
};

// Context Menu layout constants
constexpr uint16_t kCtxW = 240;
constexpr int kCtxRowH = 34;

constexpr std::array<const char*, 9> kCategories = {
    "All", "Pinned", "Internet", "Office", "Graphics", "Dev", "Media", "System", "Utilities"
};

constexpr uint16_t kRunDialogW = 540;
constexpr uint16_t kRunDialogH = 388;
constexpr int kRunListY = 98;
constexpr int kRunRowH = 34;
constexpr uint16_t kRunHelpW = 640;
constexpr uint16_t kRunHelpH = 492;
constexpr int kRunHelpListY = 56;
constexpr int kRunHelpRowH = 30;
constexpr int kMaxRunRows = 7;

bool is_math_token_str(const std::string& raw) {
    bool has_op = false;
    bool has_digit = false;
    for (unsigned char c : raw) {
        if (std::isdigit(c)) {
            has_digit = true;
        } else if (c == '+' || c == '-' || c == '*' || c == '/' || c == '%' || c == '^') {
            has_op = true;
        } else if (c != '.' && c != '(' && c != ')' && !std::isspace(c)) {
            return false;
        }
    }
    return has_digit && has_op;
}

class MathParser {
public:
    explicit MathParser(const std::string& src) : s_(src) {}

    bool parse(double& out) {
        pos_ = 0;
        out = parse_expr();
        skip_ws();
        return ok_ && pos_ == s_.size() && std::isfinite(out);
    }

private:
    const std::string& s_;
    size_t pos_ = 0;
    bool ok_ = true;

    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    double parse_expr() {
        double v = parse_term();
        while (ok_) {
            skip_ws();
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
                char op = s_[pos_++];
                double r = parse_term();
                v = (op == '+') ? (v + r) : (v - r);
            } else {
                break;
            }
        }
        return v;
    }

    double parse_term() {
        double v = parse_power();
        while (ok_) {
            skip_ws();
            if (pos_ < s_.size() && (s_[pos_] == '*' || s_[pos_] == '/' || s_[pos_] == '%')) {
                char op = s_[pos_++];
                double r = parse_power();
                if (op == '*') {
                    v *= r;
                } else if (op == '/') {
                    if (std::fabs(r) < 1e-15) { ok_ = false; return 0.0; }
                    v /= r;
                } else {
                    if (std::fabs(r) < 1e-15) { ok_ = false; return 0.0; }
                    v = std::fmod(v, r);
                }
            } else {
                break;
            }
        }
        return v;
    }

    double parse_power() {
        double base = parse_factor();
        skip_ws();
        if (ok_ && pos_ < s_.size() && s_[pos_] == '^') {
            ++pos_;
            double exp = parse_power();
            base = std::pow(base, exp);
        }
        return base;
    }

    double parse_factor() {
        skip_ws();
        if (pos_ >= s_.size()) { ok_ = false; return 0.0; }
        if (s_[pos_] == '+') { ++pos_; return parse_factor(); }
        if (s_[pos_] == '-') { ++pos_; return -parse_factor(); }
        if (s_[pos_] == '(') {
            ++pos_;
            double v = parse_expr();
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ')') {
                ++pos_;
                return v;
            }
            ok_ = false;
            return 0.0;
        }
        const size_t start = pos_;
        bool seen_digit = false;
        bool seen_dot = false;
        while (pos_ < s_.size()) {
            const unsigned char c = static_cast<unsigned char>(s_[pos_]);
            if (std::isdigit(c)) {
                seen_digit = true;
                ++pos_;
            } else if (c == '.' && !seen_dot) {
                seen_dot = true;
                ++pos_;
            } else {
                break;
            }
        }
        if (!seen_digit) { ok_ = false; return 0.0; }
        return std::strtod(s_.substr(start, pos_ - start).c_str(), nullptr);
    }
};

bool try_eval_math_expr(const std::string& raw, std::string& out_formatted) {
    std::string expr = raw;
    while (!expr.empty() && std::isspace(static_cast<unsigned char>(expr.front()))) expr.erase(expr.begin());
    while (!expr.empty() && std::isspace(static_cast<unsigned char>(expr.back()))) expr.pop_back();
    if (expr.empty()) return false;
    bool explicit_eq = false;
    if (expr.front() == '=') {
        explicit_eq = true;
        expr.erase(expr.begin());
    }
    if (!explicit_eq && !is_math_token_str(expr)) return false;
    double val = 0.0;
    MathParser p(expr);
    if (!p.parse(val)) return false;

    if (std::fabs(val) < 1e14 && std::fabs(val - std::llround(val)) < 1e-9) {
        out_formatted = std::to_string(std::llround(val));
    } else {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%.8g", val);
        out_formatted = buf;
    }
    return true;
}

std::string format_unit_number(double val) {
    if (std::fabs(val) < 1e14 && std::fabs(val - std::llround(val)) < 1e-6) {
        return std::to_string(std::llround(val));
    }
    char buf[64]{};
    if (std::fabs(val) >= 0.01 && std::fabs(val) < 1e9) {
        std::snprintf(buf, sizeof(buf), "%.2f", val);
    } else {
        std::snprintf(buf, sizeof(buf), "%.4g", val);
    }
    std::string out(buf);
    if (out.find('.') != std::string::npos && out.find('e') == std::string::npos &&
        out.find('E') == std::string::npos) {
        while (!out.empty() && out.back() == '0') out.pop_back();
        if (!out.empty() && out.back() == '.') out.pop_back();
    }
    return out;
}

bool try_eval_unit_conversion(const std::string& raw, std::string& out_title, std::string& out_copy) {
    std::string s = raw;
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= s.size()) return false;

    const size_t num_start = i;
    if (s[i] == '+' || s[i] == '-') ++i;
    bool has_digit = false;
    bool has_dot = false;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (std::isdigit(c)) { has_digit = true; ++i; }
        else if (c == '.' && !has_dot) { has_dot = true; ++i; }
        else break;
    }
    if (!has_digit) return false;
    const double val = std::strtod(s.substr(num_start, i - num_start).c_str(), nullptr);
    if (!std::isfinite(val)) return false;

    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    const size_t u1_start = i;
    while (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i]))) ++i;
    if (i == u1_start) return false;
    std::string u1 = s.substr(u1_start, i - u1_start);

    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    const size_t kw_start = i;
    while (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i]))) ++i;
    const std::string kw = s.substr(kw_start, i - kw_start);
    if (kw != "to" && kw != "in") return false;

    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    const size_t u2_start = i;
    while (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i]))) ++i;
    if (i == u2_start) return false;
    std::string u2 = s.substr(u2_start, i - u2_start);

    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i != s.size()) return false;

    auto norm = [](const std::string& u) -> std::string {
        if (u == "kms") return "km";
        if (u == "mile" || u == "miles") return "mi";
        if (u == "meter" || u == "meters") return "m";
        if (u == "foot" || u == "feet") return "ft";
        if (u == "inch" || u == "inches") return "in";
        if (u == "kgs") return "kg";
        if (u == "lbs" || u == "pound" || u == "pounds") return "lb";
        if (u == "celsius" || u == "degc") return "c";
        if (u == "fahrenheit" || u == "degf") return "f";
        if (u == "degree" || u == "degrees") return "deg";
        if (u == "radian" || u == "radians") return "rad";
        return u;
    };
    u1 = norm(u1);
    u2 = norm(u2);

    double res = 0.0;
    bool matched = true;
    constexpr double kPi = 3.14159265358979323846;
    if (u1 == "km" && u2 == "mi") res = val * 0.621371192;
    else if (u1 == "mi" && u2 == "km") res = val * 1.609344;
    else if (u1 == "m" && u2 == "ft") res = val * 3.280839895;
    else if (u1 == "ft" && u2 == "m") res = val * 0.3048;
    else if (u1 == "cm" && u2 == "in") res = val * 0.393700787;
    else if (u1 == "in" && u2 == "cm") res = val * 2.54;
    else if (u1 == "kg" && u2 == "lb") res = val * 2.204622622;
    else if (u1 == "lb" && u2 == "kg") res = val * 0.45359237;
    else if (u1 == "c" && u2 == "f") res = val * 9.0 / 5.0 + 32.0;
    else if (u1 == "f" && u2 == "c") res = (val - 32.0) * 5.0 / 9.0;
    else if (u1 == "gb" && u2 == "mb") res = val * 1024.0;
    else if (u1 == "mb" && u2 == "gb") res = val / 1024.0;
    else if (u1 == "px" && u2 == "rem") res = val / 16.0;
    else if (u1 == "rem" && u2 == "px") res = val * 16.0;
    else if (u1 == "deg" && u2 == "rad") res = val * kPi / 180.0;
    else if (u1 == "rad" && u2 == "deg") res = val * 180.0 / kPi;
    else matched = false;

    if (!matched || !std::isfinite(res)) return false;

    const std::string src_num = format_unit_number(val);
    const std::string dst_num = format_unit_number(res);
    out_copy = dst_num + " " + u2;
    out_title = src_num + " " + u1 + " = " + out_copy;
    return true;
}

struct PaletteEmoji {
    const char* emoji;
    const char* name;
    const char* keywords;
};

constexpr std::array<PaletteEmoji, 36> kPaletteEmojis = {{
    {"🔥", "fire", "hot flame lit"},
    {"🚀", "rocket", "launch ship space"},
    {"✅", "check", "done yes ok"},
    {"🌙", "moon", "lunar night crescent"},
    {"🎮", "game", "gaming controller play"},
    {"💻", "code", "laptop dev computer"},
    {"❤️", "heart", "love red like"},
    {"😂", "joy", "laugh funny lol"},
    {"👍", "thumbsup", "like good yes"},
    {"✨", "sparkles", "magic shine stars"},
    {"🎉", "party", "celebrate tada"},
    {"⚡", "zap", "lightning fast bolt"},
    {"🐛", "bug", "issue debug insect"},
    {"🧠", "brain", "smart think ai"},
    {"🎵", "music", "song note audio"},
    {"⭐", "star", "favorite gold"},
    {"💡", "bulb", "idea tip light"},
    {"🔒", "lock", "secure private"},
    {"🔑", "key", "password unlock"},
    {"📁", "folder", "files directory"},
    {"📌", "pin", "tack bookmark"},
    {"🔔", "bell", "notify alert"},
    {"⚠️", "warn", "warning caution"},
    {"❌", "cross", "no error cancel"},
    {"💬", "chat", "message comment"},
    {"📸", "camera", "photo screenshot"},
    {"🎧", "headphones", "audio sound"},
    {"🖥️", "desktop", "monitor screen"},
    {"☕", "coffee", "cafe drink"},
    {"🍕", "pizza", "food slice"},
    {"🌈", "rainbow", "color pride"},
    {"☀️", "sun", "day bright"},
    {"❄️", "snow", "cold frost ice"},
    {"👀", "eyes", "look watch see"},
    {"🙌", "hands", "hooray praise"},
    {"💯", "hundred", "perfect 100"},
}};

constexpr std::array<const char*, 8> kLunarCursorThemes = {
    "Lunar-Midnight",
    "Lunar-Frost",
    "Lunar-Cyber",
    "Lunar-Aurora",
    "Lunar-Emerald",
    "Lunar-Solar",
    "Lunar-Crimson",
    "Lunar-Glass",
};

int fuzzy_match_score(const std::string& hay_lower, const std::string& needle_lower) {
    if (needle_lower.empty() || hay_lower.empty()) return 0;
    if (hay_lower == needle_lower) return 100;
    if (hay_lower.rfind(needle_lower, 0) == 0) return 80;
    if (hay_lower.find(needle_lower) != std::string::npos) return 60;
    size_t ni = 0;
    for (char c : hay_lower) {
        if (c == needle_lower[ni]) {
            ++ni;
            if (ni == needle_lower.size()) return 30;
        }
    }
    return 0;
}

std::filesystem::path lunar_config_dir_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) return std::filesystem::path(xdg) / "lunar-de";
    const char* home = std::getenv("HOME");
    if (home && *home) return std::filesystem::path(home) / ".config" / "lunar-de";
    return {};
}

std::vector<std::string> load_workspace_profile_names() {
    std::vector<std::string> names = {"Coding", "Gaming"};
    const std::filesystem::path p = lunar_config_dir_path() / "workspace_profiles.json";
    std::ifstream in(p);
    if (!in.is_open()) return names;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto add_unique = [&](const std::string& n) {
        if (n.empty()) return;
        for (const auto& ex : names) {
            if (ex == n) return;
        }
        names.push_back(n);
    };

    size_t pos = 0;
    while (pos < content.size()) {
        const size_t q1 = content.find('"', pos);
        if (q1 == std::string::npos) break;
        const size_t q2 = content.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        const std::string key = content.substr(q1 + 1, q2 - q1 - 1);
        size_t after = q2 + 1;
        while (after < content.size() && std::isspace(static_cast<unsigned char>(content[after]))) ++after;
        if (after < content.size() && content[after] == ':') {
            ++after;
            while (after < content.size() && std::isspace(static_cast<unsigned char>(content[after]))) ++after;
            if (key == "name" && after < content.size() && content[after] == '"') {
                const size_t v2 = content.find('"', after + 1);
                if (v2 != std::string::npos) {
                    add_unique(content.substr(after + 1, v2 - after - 1));
                    pos = v2 + 1;
                    continue;
                }
            } else if (after < content.size() && content[after] == '{' &&
                       key != "profiles" && key != "workspaces" && key != "apps" && key != "windows") {
                add_unique(key);
            }
        }
        pos = q2 + 1;
    }
    return names;
}

std::vector<std::pair<std::string, std::string>> load_window_scripts_list() {
    std::vector<std::pair<std::string, std::string>> out;
    const std::filesystem::path p = lunar_config_dir_path() / "window_scripts.json";
    std::ifstream in(p);
    if (!in.is_open()) return out;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto extract_str_field = [&](size_t start, size_t end, const char* field) -> std::string {
        const std::string pat = std::string("\"") + field + "\"";
        size_t f = content.find(pat, start);
        if (f == std::string::npos || f >= end) return {};
        f += pat.size();
        while (f < end && (std::isspace(static_cast<unsigned char>(content[f])) || content[f] == ':')) ++f;
        if (f >= end || content[f] != '"') return {};
        const size_t close = content.find('"', f + 1);
        if (close == std::string::npos || close > end) return {};
        return content.substr(f + 1, close - f - 1);
    };

    size_t pos = 0;
    while (pos < content.size()) {
        const size_t obj_start = content.find('{', pos);
        if (obj_start == std::string::npos) break;
        int depth = 0;
        size_t obj_end = obj_start;
        bool has_nested = false;
        for (size_t j = obj_start; j < content.size(); ++j) {
            if (content[j] == '{') {
                ++depth;
                if (depth > 1) has_nested = true;
            } else if (content[j] == '}') {
                --depth;
                if (depth == 0) { obj_end = j; break; }
            }
        }
        if (obj_end > obj_start && !has_nested) {
            std::string id = extract_str_field(obj_start, obj_end, "id");
            std::string name = extract_str_field(obj_start, obj_end, "name");
            if (id.empty() && obj_start > 2) {
                size_t k = obj_start;
                while (k > 0 && (std::isspace(static_cast<unsigned char>(content[k - 1])) || content[k - 1] == ':')) --k;
                if (k > 0 && content[k - 1] == '"') {
                    const size_t kq1 = content.rfind('"', k - 2);
                    if (kq1 != std::string::npos) {
                        id = content.substr(kq1 + 1, (k - 1) - (kq1 + 1));
                    }
                }
            }
            if (!id.empty() || !name.empty()) {
                if (id.empty()) id = name;
                if (name.empty()) name = id;
                out.emplace_back(std::move(id), std::move(name));
            }
            pos = obj_end + 1;
        } else {
            pos = obj_start + 1;
        }
    }
    return out;
}

std::string url_encode_query(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            char hex[4]{};
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            out.append(hex);
        }
    }
    return out;
}

std::string shell_single_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

std::string lunar_cache_dir() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        return std::string(xdg) + "/lunar-de";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::string(home) + "/.cache/lunar-de";
    }
    return "/tmp/lunar-de-cache";
}

std::string trim_copy(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string to_lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}



std::string ellipsize(const FontRenderer& font, const std::string& text, int px_size, int max_px) {
    return font.ellipsize_text(text, px_size, max_px);
}

std::string wp_thumbs_cache_dir() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        return std::string(xdg) + "/lunar-de/wp_thumbs";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::string(home) + "/.cache/lunar-de/wp_thumbs";
    }
    return "/tmp/lunar-de-wp-thumbs";
}

uint64_t fnv1a_64_str(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string resolve_lunar_tool(const char* tool_name) {
    std::error_code ec;
    const std::filesystem::path self_exe(resolve_self_exe_path("/usr/bin/lunar-panel"));
    const std::filesystem::path exe_dir = self_exe.parent_path();
    const std::array<std::filesystem::path, 4> candidates = {
        exe_dir / tool_name,
        exe_dir / ".." / "scripts" / tool_name,
        std::filesystem::path("/usr/local/bin") / tool_name,
        std::filesystem::path("/usr/bin") / tool_name,
    };
    for (const auto& cand : candidates) {
        if (std::filesystem::exists(cand, ec)) {
            return cand.lexically_normal().string();
        }
    }
    return tool_name;
}

std::string resolve_executable_in_path(const std::string& name) {
    if (name.empty()) return {};
    if (name.find('/') != std::string::npos) {
        return (::access(name.c_str(), X_OK) == 0) ? name : std::string{};
    }
    const char* path_env = std::getenv("PATH");
    if (!path_env || !*path_env) return {};
    const std::string_view pv(path_env);
    size_t pos = 0;
    while (pos <= pv.size()) {
        const size_t colon = pv.find(':', pos);
        const std::string_view dir = (colon == std::string_view::npos)
            ? pv.substr(pos)
            : pv.substr(pos, colon - pos);
        std::string cand = dir.empty() ? name : (std::string(dir) + "/" + name);
        if (::access(cand.c_str(), X_OK) == 0) {
            return cand;
        }
        if (colon == std::string_view::npos) break;
        pos = colon + 1;
    }
    return {};
}

bool has_lunar_tool(const std::string& resolved) {
    return !resolve_executable_in_path(resolved).empty();
}

void build_x11_app_env(bool force_gnome_desktop,
                       std::vector<std::string>& storage,
                       std::vector<char*>& envp) {
    static constexpr std::array<const char*, 20> kDropOrOverrideKeys = {
        "WAYLAND_DISPLAY",
        "SESSION_MANAGER",
        "GNOME_DESKTOP_SESSION_ID",
        "GNOME_SHELL_SESSION_MODE",
        "GTK_MODULES",
        "GTK3_MODULES",
        "QT_ACCESSIBILITY",
        "ACCESSIBILITY_ENABLED",
        "GIO_USE_VFS",
        "GDK_BACKEND",
        "QT_QPA_PLATFORM",
        "SDL_VIDEODRIVER",
        "SDL_VIDEO_DRIVER",
        "SDL_MOUSE_FOCUS_CLICKTHROUGH",
        "CLUTTER_BACKEND",
        "ELECTRON_OZONE_PLATFORM_HINT",
        "GTK_USE_PORTAL",
        "NO_AT_BRIDGE",
        "GTK_A11Y",
        "XDG_CURRENT_DESKTOP",
    };
    auto is_dropped = [](std::string_view key) -> bool {
        for (const char* k : kDropOrOverrideKeys) {
            if (key == k) return true;
        }
        return false;
    };

    storage.clear();
    envp.clear();
    bool has_webkit_dmabuf = false;
    if (environ) {
        for (char** p = environ; *p; ++p) {
            const std::string_view entry(*p);
            const size_t eq = entry.find('=');
            if (eq == std::string_view::npos) continue;
            const std::string_view key = entry.substr(0, eq);
            if (is_dropped(key)) continue;
            if (key == "WEBKIT_DISABLE_DMABUF_RENDERER") {
                has_webkit_dmabuf = true;
            }
            storage.emplace_back(entry);
        }
    }
    storage.emplace_back("GDK_BACKEND=x11");
    storage.emplace_back("QT_QPA_PLATFORM=xcb");
    storage.emplace_back("SDL_VIDEODRIVER=x11");
    storage.emplace_back("SDL_VIDEO_DRIVER=x11");
    storage.emplace_back("SDL_MOUSE_FOCUS_CLICKTHROUGH=1");
    storage.emplace_back("CLUTTER_BACKEND=x11");
    storage.emplace_back("ELECTRON_OZONE_PLATFORM_HINT=x11");
    storage.emplace_back("GTK_USE_PORTAL=0");
    storage.emplace_back("NO_AT_BRIDGE=0");
    storage.emplace_back("GTK_A11Y=atspi");
    storage.emplace_back("QT_ACCESSIBILITY=1");
    storage.emplace_back("ACCESSIBILITY_ENABLED=1");
    if (has_nvidia_gpu() && !has_webkit_dmabuf) {
        storage.emplace_back("WEBKIT_DISABLE_DMABUF_RENDERER=1");
    }
    storage.emplace_back(force_gnome_desktop ? "XDG_CURRENT_DESKTOP=GNOME"
                                             : "XDG_CURRENT_DESKTOP=LunarDE");

    envp.reserve(storage.size() + 1);
    for (std::string& s : storage) {
        envp.push_back(s.data());
    }
    envp.push_back(nullptr);
}

void close_inherited_fds_async_safe(int max_fd_fallback) noexcept {
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0) {
        return;
    }
#endif
    for (int fd = 3; fd < max_fd_fallback; ++fd) {
        ::close(fd);
    }
}

void spawn_argv_detached(std::initializer_list<const char*> args) {
    std::vector<const char*> argv(args);
    if (argv.empty()) return;
    if (argv.back() != nullptr) argv.push_back(nullptr);
    const long open_max = ::sysconf(_SC_OPEN_MAX);
    const int fd_limit = (open_max > 3 && open_max <= 65536) ? static_cast<int>(open_max) : 4096;
    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        close_inherited_fds_async_safe(fd_limit);
        execvp(argv[0], const_cast<char* const*>(argv.data()));
        _exit(127);
    }
}

void fill_argb32_premul_buffer(const std::vector<uint32_t>& src,
                               std::vector<uint32_t>& dst,
                               bool glass_mode,
                               uint32_t sentinel_rgb,
                               uint8_t base_alpha) {
    const size_t n = src.size();
    dst.resize(n);
    if (!glass_mode) {
        for (size_t i = 0; i < n; ++i) {
            dst[i] = 0xFF000000u | (src[i] & 0x00FFFFFFu);
        }
        return;
    }
    const int sr = static_cast<int>((sentinel_rgb >> 16) & 0xFF);
    const int sg = static_cast<int>((sentinel_rgb >> 8) & 0xFF);
    const int sb = static_cast<int>(sentinel_rgb & 0xFF);
    for (size_t i = 0; i < n; ++i) {
        const uint32_t px = src[i];
        const uint32_t r = (px >> 16) & 0xFFu;
        const uint32_t g = (px >> 8) & 0xFFu;
        const uint32_t b = px & 0xFFu;
        const int diff = std::abs(static_cast<int>(r) - sr) +
                         std::abs(static_cast<int>(g) - sg) +
                         std::abs(static_cast<int>(b) - sb);
        const uint32_t a = static_cast<uint32_t>(
            std::clamp(static_cast<int>(base_alpha) + diff * 2,
                       static_cast<int>(base_alpha), 255));
        const uint32_t pr = (r * a + 127u) / 255u;
        const uint32_t pg = (g * a + 127u) / 255u;
        const uint32_t pb = (b * a + 127u) / 255u;
        dst[i] = (a << 24) | (pr << 16) | (pg << 8) | pb;
    }
}

} // namespace

Panel::~Panel() {
    if (inotify_fd_ >= 0) {
        close(inotify_fd_);
        inotify_fd_ = -1;
    }
    if (notify_fd_ >= 0) {
        close(notify_fd_);
        notify_fd_ = -1;
    }
    if (conn_) {
        if (task_drag_kind_ != TaskDragKind::None) {
            xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
        }
        close_popup();
        panel_shm_.release(conn_);
        popup_shm_.release(conn_);
        if (lunar_panel_win_atom_ != XCB_ATOM_NONE && screen_) {
            auto prop_ck = xcb_get_property(conn_, 0, screen_->root, lunar_panel_win_atom_,
                                            XCB_ATOM_WINDOW, 0, 1);
            UniqueMalloc<xcb_get_property_reply_t> prop_rep(
                xcb_get_property_reply(conn_, prop_ck, nullptr));
            const bool still_owner =
                prop_rep && xcb_get_property_value_length(prop_rep.get()) >= static_cast<int>(sizeof(xcb_window_t)) &&
                (*reinterpret_cast<const xcb_window_t*>(xcb_get_property_value(prop_rep.get())) == win_);
            if (still_owner) {
                xcb_delete_property(conn_, screen_->root, lunar_panel_win_atom_);
                if (lunar_popup_open_atom_ != XCB_ATOM_NONE) {
                    xcb_delete_property(conn_, screen_->root, lunar_popup_open_atom_);
                }
                if (lunar_popup_win_atom_ != XCB_ATOM_NONE) {
                    xcb_delete_property(conn_, screen_->root, lunar_popup_win_atom_);
                }
            }
        }
        if (popup_backbuf_ != XCB_PIXMAP_NONE) xcb_free_pixmap(conn_, popup_backbuf_);
        if (popup_gc_ != XCB_NONE) xcb_free_gc(conn_, popup_gc_);
        if (popup_win_ != XCB_WINDOW_NONE) xcb_destroy_window(conn_, popup_win_);
        if (backbuf_ != XCB_PIXMAP_NONE) xcb_free_pixmap(conn_, backbuf_);
        if (gc_ != XCB_NONE) xcb_free_gc(conn_, gc_);
        if (win_ != XCB_WINDOW_NONE) xcb_destroy_window(conn_, win_);
        if (argb_colormap_ != XCB_NONE) xcb_free_colormap(conn_, argb_colormap_);
        if (keysyms_) xcb_key_symbols_free(keysyms_);
        if (ewmh_initialized_) xcb_ewmh_connection_wipe(&ewmh_);
        xcb_flush(conn_);
        xcb_disconnect(conn_);
        conn_ = nullptr;
    }
}

bool Panel::init(const char* display_name) {
    conn_ = xcb_connect(display_name, &screen_idx_);
    if (!conn_ || xcb_connection_has_error(conn_)) {
        std::cerr << "lunar-panel: failed to connect to X display\n";
        if (conn_) {
            xcb_disconnect(conn_);
            conn_ = nullptr;
        }
        return false;
    }
    fcntl(xcb_get_file_descriptor(conn_), F_SETFD, FD_CLOEXEC);

    screen_ = get_screen(conn_, screen_idx_);
    if (!screen_) {
        std::cerr << "lunar-panel: failed to locate X screen " << screen_idx_ << '\n';
        return false;
    }

    const MonitorInfo pmon = primary_monitor(query_monitors(conn_, screen_));
    primary_mon_rect_ = pmon.rect;
    panel_x_ = pmon.rect.x;
    width_ = pmon.rect.width;
    screen_height_ = pmon.rect.height;
    load_bar_layout();

    xcb_intern_atom_cookie_t* cookies = xcb_ewmh_init_atoms(conn_, &ewmh_);
    if (!xcb_ewmh_init_atoms_replies(&ewmh_, cookies, nullptr)) {
        std::cerr << "lunar-panel: warning: partial failure initializing EWMH atoms\n";
    }
    ewmh_initialized_ = true;
    keysyms_ = xcb_key_symbols_alloc(conn_);

    lunar_panel_win_atom_ = intern_atom(conn_, ipc::kPanelWindowAtom);
    lunar_panel_action_atom_ = intern_atom(conn_, ipc::kPanelActionAtom);
    lunar_wm_action_atom_ = intern_atom(conn_, ipc::kWmActionAtom);
    lunar_popup_open_atom_ = intern_atom(conn_, "_LUNAR_POPUP_OPEN");
    lunar_popup_win_atom_ = intern_atom(conn_, "_LUNAR_POPUP_WINDOW");
    net_wm_opacity_atom_ = intern_atom(conn_, "_NET_WM_WINDOW_OPACITY");
    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    argb_visual_ = find_argb32_visual(conn_, screen_);
    if (argb_visual_ != XCB_NONE) {
        argb_colormap_ = xcb_generate_id(conn_);
        xcb_create_colormap(conn_, XCB_COLORMAP_ALLOC_NONE, argb_colormap_, screen_->root, argb_visual_);
        panel_depth_ = 32;
        popup_depth_ = 32;
    } else {
        panel_depth_ = screen_->root_depth;
        popup_depth_ = screen_->root_depth;
    }
    if (lunar_popup_open_atom_ != XCB_ATOM_NONE) {
        const uint32_t zero = 0;
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, screen_->root,
                            lunar_popup_open_atom_, XCB_ATOM_CARDINAL, 32, 1, &zero);
    }
    if (lunar_popup_win_atom_ != XCB_ATOM_NONE) {
        xcb_delete_property(conn_, screen_->root, lunar_popup_win_atom_);
    }
    last_live_stat_check_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);

    has_bold_font_ = font_bold_.init(true);
    has_regular_font_ = font_regular_.init(false);

    app_registry_.load();
    taskbar_pins_ = load_taskbar_pins(app_registry_);
    app_registry_.ensure_icons_cached(taskbar_pins_);
    load_run_history();
    update_filtered_apps();
    wallpapers_ = collect_wallpapers();
    wallpaper_cycle_ = is_wallpaper_cycle_enabled();
    if (wallpaper_cycle_) {
        last_cycle_time_ = std::chrono::steady_clock::now();
        for (size_t i = 0; i < wallpapers_.size(); ++i) {
            if (!wallpapers_[i].is_live && !wallpapers_[i].path.empty() &&
                wallpapers_[i].path != kWallpaperCycleToken) {
                cycle_index_ = i;
                write_cycle_active_wallpaper(wallpapers_[i].path);
                break;
            }
        }
        current_wp_path_ = kWallpaperCycleToken;
    } else {
        current_wp_path_ = resolve_wallpaper_path();
    }
    update_filtered_wallpapers();

    rebuild_background_strip();
    create_window_and_gc();
    apply_panel_window_geometry();
    create_popup_window();
    publish_dock_properties();

    if (lunar_panel_win_atom_ != XCB_ATOM_NONE) {
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, screen_->root,
                            lunar_panel_win_atom_, XCB_ATOM_WINDOW, 32, 1, &win_);
    }

    const uint32_t root_mask =
        XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn_, screen_->root, XCB_CW_EVENT_MASK, &root_mask);

    const xcb_query_extension_reply_t* rr_ext = xcb_get_extension_data(conn_, &xcb_randr_id);
    if (rr_ext && rr_ext->present) {
        randr_event_base_ = rr_ext->first_event;
        xcb_randr_select_input(conn_, screen_->root,
                               XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE |
                                   XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
    }

    if (!is_taskbar_hidden()) {
        xcb_map_window(conn_, win_);
        panel_mapped_ = true;
    } else {
        panel_mapped_ = false;
    }
    refresh_current_desktop();
    refresh_active_window();
    refresh_client_list();
    refresh_live_status(true);
    refresh_recording_status();
    refresh_tray_items();
    refresh_background_apps();
    init_inotify();
    connect_notify_daemon();
    last_clock_sec_ = std::time(nullptr);
    last_clock_ = format_clock();
    redraw();
    xcb_flush(conn_);

    std::cout << "lunar-panel: initialized (" << width_ << "x" << height_
              << ", loaded " << app_registry_.apps().size() << " apps)\n";
    return true;
}

void Panel::compute_bar_geometry(const Rect& mon, BarLayout layout,
                                 int16_t& out_x, int16_t& out_y,
                                 uint16_t& out_w, uint16_t& out_h) const noexcept {
    if (layout == BarLayout::FloatingDock) {
        const int margin_x = std::clamp<int>(mon.width / 14, 28, 120);
        out_h = 52;
        out_w = static_cast<uint16_t>(std::max<int>(360, static_cast<int>(mon.width) - 2 * margin_x));
        out_x = static_cast<int16_t>(mon.x + (static_cast<int>(mon.width) - out_w) / 2);
        out_y = static_cast<int16_t>(mon.y + mon.height - out_h - 10);
        return;
    }

    out_x = mon.x;
    out_w = mon.width;
    if (layout == BarLayout::Taskbar) {
        out_h = 46;
        out_y = static_cast<int16_t>(mon.y + mon.height - out_h);
    } else if (layout == BarLayout::TaskbarTop) {
        out_h = 46;
        out_y = mon.y;
    } else if (layout == BarLayout::ClassicBottom) {
        out_h = 42;
        out_y = static_cast<int16_t>(mon.y + mon.height - out_h);
    } else if (layout == BarLayout::CompactBottom) {
        out_h = 30;
        out_y = static_cast<int16_t>(mon.y + mon.height - out_h);
    } else {
        out_h = theme::kPanelHeight;
        out_y = mon.y;
    }
}

const char* Panel::layout_display_name(BarLayout layout) const noexcept {
    switch (layout) {
    case BarLayout::Taskbar: return "Taskbar (Bottom)";
    case BarLayout::TaskbarTop: return "Taskbar (Top)";
    case BarLayout::FloatingDock: return "Floating Dock";
    case BarLayout::ClassicBottom: return "Classic Bottom";
    case BarLayout::CompactBottom: return "Compact Bottom";
    default: return "Top Bar";
    }
}

void Panel::apply_panel_window_geometry() {
    if (win_ == XCB_WINDOW_NONE) return;
    const bool want_shape = is_floating_dock();
    const bool need_unmap_remap =
        panel_mapped_ && (width_ != applied_win_w_ || height_ != applied_win_h_ ||
                          want_shape != panel_has_xshape_);
    if (need_unmap_remap) {
        // Unmap before resizing or mutating XShape so picom v10 never hits win_bind_mask assertion.
        xcb_unmap_window(conn_, win_);
    }
    const uint32_t vals[] = {
        static_cast<uint32_t>(static_cast<int32_t>(panel_x_)),
        static_cast<uint32_t>(static_cast<int32_t>(panel_y_)),
        static_cast<uint32_t>(width_),
        static_cast<uint32_t>(height_)
    };
    xcb_configure_window(conn_, win_,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                             XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                         vals);
    if (want_shape) {
        apply_rounded_shape(conn_, win_, width_, height_, 16, 0);
        panel_has_xshape_ = true;
    } else if (panel_has_xshape_) {
        apply_rounded_shape(conn_, win_, width_, height_, 0, 0);
        panel_has_xshape_ = false;
    }
    applied_win_w_ = width_;
    applied_win_h_ = height_;
    if (need_unmap_remap && !is_taskbar_hidden()) {
        xcb_map_window(conn_, win_);
    }
}

void Panel::sync_taskbar_visibility() {
    if (!conn_ || win_ == XCB_WINDOW_NONE) return;
    if (is_taskbar_hidden()) {
        if (panel_mapped_) {
            xcb_unmap_window(conn_, win_);
            panel_mapped_ = false;
        }
        panel_hidden_for_grid_ = false;
        publish_dock_properties();
    } else {
        publish_dock_properties();
        if (!panel_mapped_) {
            if (compositor_active_) {
                set_window_opacity(conn_, net_wm_opacity_atom_, win_, 1.0f);
            }
            xcb_map_window(conn_, win_);
            panel_mapped_ = true;
        }
    }
}

void Panel::rebuild_background_strip(bool animate, bool refresh_live_wp) {
    std::vector<uint32_t> next_pixels(static_cast<size_t>(width_) * height_, theme::kPanelBg);

    settings_ = load_lunar_settings();
    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    if (refresh_live_wp) {
        active_live_wp_ = read_active_live_wallpaper();
    }

    const std::string wp_path = resolve_wallpaper_path();
    current_wp_path_ = wallpaper_cycle_ ? kWallpaperCycleToken : wp_path;
    const uint16_t mon_w = std::max<uint16_t>(width_, primary_mon_rect_.width);
    const uint16_t mon_h = std::max<uint16_t>(height_, primary_mon_rect_.height);

    if (active_live_wp_.active && settings_.panel_live_wallpaper_style) {
        if (panel_depth_ == 32 && compositor_active_) {
            panel_live_glass_active_ = true;
            std::fill(next_pixels.begin(), next_pixels.end(), 0x0b101bu);
        } else {
            panel_live_glass_active_ = false;
            const std::string& src_img = !active_live_wp_.thumbnail.empty()
                ? active_live_wp_.thumbnail
                : wp_path;
            if (!src_img.empty()) {
                ImageBuffer strip_buf = load_image_cover_scaled(src_img, width_, height_);
                if (strip_buf.pixels.size() == static_cast<size_t>(width_) * height_) {
                    const float tint_alpha = std::clamp(static_cast<float>(settings_.panel_opacity) / 100.0f, 0.50f, 0.96f);
                    fill_rect_alpha(strip_buf, 0, 0, width_, height_, 0x0e1117, tint_alpha);
                    next_pixels = std::move(strip_buf.pixels);
                }
            }
        }
    } else {
        panel_live_glass_active_ = false;
        if (!wp_path.empty()) {
            const int src_x0 = std::clamp<int>(panel_x_ - primary_mon_rect_.x, 0, std::max<int>(0, mon_w - width_));
            const int src_y0 = std::clamp<int>(panel_y_ - primary_mon_rect_.y, 0, std::max<int>(0, mon_h - height_));
            ImageBuffer strip_buf = load_image_cover_strip(wp_path, mon_w, mon_h, src_x0, src_y0, width_, height_);
            if (strip_buf.pixels.size() == static_cast<size_t>(width_) * height_) {
                const float tint_alpha = std::clamp(static_cast<float>(settings_.panel_opacity) / 100.0f, 0.50f, 0.96f);
                fill_rect_alpha(strip_buf, 0, 0, width_, height_, 0x0e1117, tint_alpha);
                next_pixels = std::move(strip_buf.pixels);
            }
        }
    }
    if (!panel_live_glass_active_ && !is_floating_dock()) {
        ImageBuffer line_buf;
        line_buf.width = width_;
        line_buf.height = height_;
        line_buf.pixels = std::move(next_pixels);
        fill_rect_alpha(line_buf, 0, height_ - 1, width_, 1, 0x000000, 0.25f);
        next_pixels = std::move(line_buf.pixels);
    }

    if (animate && !panel_live_glass_active_ && bg_strip_.width == width_ && bg_strip_.height == height_ &&
        bg_strip_.pixels.size() == next_pixels.size() && bg_strip_.pixels != next_pixels) {
        bg_fade_active_ = true;
        bg_fade_start_ = std::chrono::steady_clock::now();
        bg_fade_last_step_ = bg_fade_start_ - std::chrono::milliseconds(30);
        bg_fade_from_ = bg_strip_.pixels;
        bg_fade_to_ = std::move(next_pixels);
        return;
    }

    bg_fade_active_ = false;
    bg_fade_from_.clear();
    bg_fade_from_.shrink_to_fit();
    bg_fade_to_.clear();
    bg_fade_to_.shrink_to_fit();
    bg_strip_.width = width_;
    bg_strip_.height = height_;
    bg_strip_.pixels = std::move(next_pixels);
    trim_panel_heap();
}

void Panel::send_wm_action(uint32_t action, uint32_t arg1) {
    if (lunar_wm_action_atom_ == XCB_ATOM_NONE) return;
    xcb_client_message_event_t msg{};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = screen_->root;
    msg.type = lunar_wm_action_atom_;
    msg.data.data32[0] = action;
    msg.data.data32[1] = arg1;
    xcb_send_event(conn_, 0, screen_->root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&msg));
    xcb_flush(conn_);
}

void Panel::send_wm_reload_wallpaper() {
    send_wm_action(ipc::kWmReloadWallpaper);
}

void Panel::create_window_and_gc() {
    win_ = xcb_generate_id(conn_);
    const uint32_t event_mask =
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
        XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
        XCB_EVENT_MASK_POINTER_MOTION;
    if (argb_visual_ != XCB_NONE && argb_colormap_ != XCB_NONE) {
        panel_depth_ = 32;
        const uint32_t win_mask =
            XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
        const uint32_t win_vals[] = {0u, 0u, event_mask, argb_colormap_};
        xcb_create_window(conn_, 32, win_, screen_->root,
                          panel_x_, panel_y_, width_, height_, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT,
                          argb_visual_, win_mask, win_vals);
    } else {
        panel_depth_ = screen_->root_depth;
        const uint32_t win_mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
        const uint32_t win_vals[] = {theme::kPanelBg, event_mask};
        xcb_create_window(conn_, XCB_COPY_FROM_PARENT, win_, screen_->root,
                          panel_x_, panel_y_, width_, height_, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT,
                          screen_->root_visual, win_mask, win_vals);
    }

    gc_ = xcb_generate_id(conn_);
    const uint32_t gc_mask = XCB_GC_FOREGROUND | XCB_GC_BACKGROUND | XCB_GC_GRAPHICS_EXPOSURES;
    const uint32_t gc_vals[] = {theme::kTextPrimary, 0u, 0u};
    xcb_create_gc(conn_, gc_, win_, gc_mask, gc_vals);

    recreate_backbuffer();
    apply_panel_window_geometry();
}

void Panel::create_popup_window() {
    popup_win_ = xcb_generate_id(conn_);
    const uint32_t event_mask =
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS |
        XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION |
        XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE;
    if (argb_visual_ != XCB_NONE && argb_colormap_ != XCB_NONE) {
        popup_depth_ = 32;
        const uint32_t mask =
            XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT |
            XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
        const uint32_t vals[] = {0u, 0u, 1u, event_mask, argb_colormap_};
        xcb_create_window(conn_, 32, popup_win_, screen_->root,
                          0, height_ + 4, 200, 200, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT,
                          argb_visual_, mask, vals);
    } else {
        popup_depth_ = screen_->root_depth;
        const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
        const uint32_t vals[] = {0x161a22, 1u, event_mask};
        xcb_create_window(conn_, XCB_COPY_FROM_PARENT, popup_win_, screen_->root,
                          0, height_ + 4, 200, 200, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT,
                          screen_->root_visual, mask, vals);
    }
    if (ewmh_initialized_) {
        xcb_ewmh_set_wm_name(&ewmh_, popup_win_, 11, "lunar-popup");
    }

    popup_gc_ = xcb_generate_id(conn_);
    const uint32_t gc_mask = XCB_GC_FOREGROUND | XCB_GC_BACKGROUND | XCB_GC_GRAPHICS_EXPOSURES;
    const uint32_t gc_vals[] = {theme::kTextPrimary, 0u, 0u};
    xcb_create_gc(conn_, popup_gc_, popup_win_, gc_mask, gc_vals);
}

void Panel::recreate_backbuffer() {
    if (backbuf_ != XCB_PIXMAP_NONE) xcb_free_pixmap(conn_, backbuf_);
    backbuf_ = xcb_generate_id(conn_);
    xcb_create_pixmap(conn_, panel_depth_, backbuf_, win_, width_, height_);
    canvas_.width = width_;
    canvas_.height = height_;
    canvas_.pixels.resize(static_cast<size_t>(width_) * height_);
}

void Panel::set_popup_wm_name(const char* name) {
    if (!ewmh_initialized_ || popup_win_ == XCB_WINDOW_NONE || !name) return;
    xcb_ewmh_set_wm_name(&ewmh_, popup_win_,
                         static_cast<uint32_t>(std::char_traits<char>::length(name)), name);
}

void Panel::publish_dock_properties() {
    if (!ewmh_initialized_) return;
    xcb_ewmh_set_wm_name(&ewmh_, win_, 11, "lunar-panel");

    xcb_atom_t dock_type = ewmh_._NET_WM_WINDOW_TYPE_DOCK;
    xcb_ewmh_set_wm_window_type(&ewmh_, win_, 1, &dock_type);

    xcb_ewmh_wm_strut_partial_t strut{};
    if (is_taskbar_hidden()) {
        xcb_ewmh_set_wm_strut_partial(&ewmh_, win_, strut);
        xcb_ewmh_set_wm_strut(&ewmh_, win_, 0, 0, 0, 0);
        return;
    }
    if (is_bottom_bar()) {
        int root_h = static_cast<int>(screen_->height_in_pixels);
        auto gcookie = xcb_get_geometry(conn_, screen_->root);
        UniqueMalloc<xcb_get_geometry_reply_t> greply(
            xcb_get_geometry_reply(conn_, gcookie, nullptr));
        if (greply && greply->height > 0) {
            root_h = static_cast<int>(greply->height);
        }
        const int mon_bottom = primary_mon_rect_.y + primary_mon_rect_.height;
        const int extra_bottom = std::max(0, root_h - mon_bottom);
        const int gap_bot = is_floating_dock() ? 10 : 0;
        strut.bottom = static_cast<uint32_t>(extra_bottom + height_ + gap_bot);
        strut.bottom_start_x = static_cast<uint32_t>(std::max<int>(0, primary_mon_rect_.x));
        strut.bottom_end_x = static_cast<uint32_t>(
            std::max<int>(0, primary_mon_rect_.x + static_cast<int>(primary_mon_rect_.width) - 1));
        xcb_ewmh_set_wm_strut_partial(&ewmh_, win_, strut);
        xcb_ewmh_set_wm_strut(&ewmh_, win_, 0, 0, 0, strut.bottom);
    } else {
        strut.top = static_cast<uint32_t>(std::max<int>(0, panel_y_) + height_);
        strut.top_start_x = static_cast<uint32_t>(std::max<int>(0, primary_mon_rect_.x));
        strut.top_end_x = static_cast<uint32_t>(
            std::max<int>(0, primary_mon_rect_.x + static_cast<int>(primary_mon_rect_.width) - 1));
        xcb_ewmh_set_wm_strut_partial(&ewmh_, win_, strut);
        xcb_ewmh_set_wm_strut(&ewmh_, win_, 0, 0, strut.top, 0);
    }
}

int Panel::run() {
    running_ = true;
    panel_dirty_ = false;
    popup_dirty_ = false;
    const int xfd = xcb_get_file_descriptor(conn_);
    auto prev_tick = std::chrono::steady_clock::now();
    UniqueMalloc<xcb_generic_event_t> next_ev;

    while (running_) {
        UniqueMalloc<xcb_generic_event_t> pending_motion;
        while (xcb_generic_event_t* raw_ev =
                   next_ev ? next_ev.release() : xcb_poll_for_event(conn_)) {
            const uint8_t etype = raw_ev->response_type & ~0x80;
            if (etype == XCB_MOTION_NOTIFY) {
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

        const std::time_t now_s = std::time(nullptr);
        if (now_s != last_clock_sec_) {
            last_clock_sec_ = now_s;
            const std::string now_clock = format_clock();
            if (now_clock != last_clock_) {
                last_clock_ = now_clock;
                panel_dirty_ = true;
                if (popup_kind_ == PopupKind::GnomeAppGrid) {
                    popup_dirty_ = true;
                }
            }
            if (inotify_fd_ < 0 || recording_active_) {
                if (refresh_recording_status()) {
                    panel_dirty_ = true;
                }
            }
            if (inotify_fd_ < 0) {
                if (refresh_tray_items()) {
                    panel_dirty_ = true;
                }
            }
            if (notify_fd_ < 0 &&
                (last_notify_retry_time_ == std::chrono::steady_clock::time_point{} ||
                 std::chrono::duration_cast<std::chrono::seconds>(tick_now - last_notify_retry_time_).count() >= 1)) {
                last_notify_retry_time_ = tick_now;
                connect_notify_daemon();
            }
            const int64_t bg_interval = (popup_kind_ == PopupKind::BackgroundApps) ? 2 : 15;
            if (last_bg_scan_time_ == std::chrono::steady_clock::time_point{} ||
                std::chrono::duration_cast<std::chrono::seconds>(tick_now - last_bg_scan_time_).count() >= bg_interval) {
                const int prev_bg_only = bg_only_count_;
                const size_t prev_bg_total = bg_apps_.size();
                refresh_background_apps();
                if (bg_only_count_ != prev_bg_only) {
                    panel_dirty_ = true;
                }
                if (popup_kind_ == PopupKind::BackgroundApps &&
                    (bg_only_count_ != prev_bg_only || bg_apps_.size() != prev_bg_total)) {
                    popup_dirty_ = true;
                }
            }
        }
        if (bg_pending_refresh_ && tick_now >= bg_pending_refresh_at_) {
            bg_pending_refresh_ = false;
            refresh_background_apps();
            panel_dirty_ = true;
            if (popup_kind_ == PopupKind::BackgroundApps) {
                popup_dirty_ = true;
            }
        }
        if (quick_pending_refresh_ && tick_now >= quick_pending_refresh_at_) {
            quick_pending_refresh_ = false;
            refresh_quick_status();
        }
        if (inotify_fd_ < 0 || popup_kind_ == PopupKind::GeminiLive) {
            if (refresh_live_status(false)) {
                panel_dirty_ = true;
                if (popup_kind_ == PopupKind::GeminiLive) {
                    popup_dirty_ = true;
                }
            }
        }
        if (quick_async_ && quick_async_->ready.exchange(false, std::memory_order_acq_rel)) {
            QuickStatus next_qs;
            std::vector<AppAudioStream> next_streams;
            uint64_t rgen = 0;
            {
                std::lock_guard<std::mutex> lk(quick_async_->mtx);
                next_qs = quick_async_->result;
                next_streams = quick_async_->streams;
                rgen = quick_async_->result_gen;
            }
            if (!dragging_volume_ && dragging_app_stream_idx_ < 0 &&
                rgen == quick_async_->gen.load(std::memory_order_acquire)) {
                quick_status_ = std::move(next_qs);
                app_audio_streams_ = std::move(next_streams);
                if (popup_kind_ == PopupKind::QuickSettings) {
                    resize_quick_settings_for_mixer();
                    popup_dirty_ = true;
                }
            }
        }
        if (popup_kind_ == PopupKind::QuickSettings && !dragging_volume_ &&
            dragging_app_stream_idx_ < 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(
                tick_now - last_qs_mixer_refresh_).count() >= 2000) {
            last_qs_mixer_refresh_ = tick_now;
            refresh_quick_status();
        }
        if (wallpaper_cycle_) {
            const int interval = std::max(5, settings_.wallpaper_cycle_seconds);
            if (last_cycle_time_ == std::chrono::steady_clock::time_point{} ||
                std::chrono::duration_cast<std::chrono::seconds>(tick_now - last_cycle_time_).count() >= interval) {
                last_cycle_time_ = tick_now;
                advance_cycle_wallpaper();
                panel_dirty_ = true;
            }
        }

        if (popup_kind_ != PopupKind::None && !popup_kb_grabbed_) {
            popup_kb_grabbed_ = acquire_popup_keyboard_grab();
        }
        if (step_popup_animations(dt)) {
            popup_dirty_ = true;
        }
        if (bg_fade_active_) {
            const float elapsed = std::chrono::duration<float>(tick_now - bg_fade_start_).count();
            const float t = std::clamp(elapsed / 0.55f, 0.0f, 1.0f);
            if (t >= 1.0f) {
                bg_fade_active_ = false;
                bg_strip_.pixels = std::move(bg_fade_to_);
                bg_fade_from_.clear();
                panel_dirty_ = true;
            } else if (std::chrono::duration_cast<std::chrono::milliseconds>(
                           tick_now - bg_fade_last_step_).count() >= 16) {
                bg_fade_last_step_ = tick_now;
                const float e = t * t * (3.0f - 2.0f * t);
                const uint32_t a_w = static_cast<uint32_t>(std::lround(e * 256.0f));
                const uint32_t inv_w = 256u - a_w;
                const size_t n = std::min(bg_fade_from_.size(), bg_fade_to_.size());
                if (bg_strip_.pixels.size() != n) bg_strip_.pixels.resize(n);
                for (size_t i = 0; i < n; ++i) {
                    const uint32_t p0 = bg_fade_from_[i];
                    const uint32_t p1 = bg_fade_to_[i];
                    const uint32_t rb =
                        (((p0 & 0x00FF00FFu) * inv_w + (p1 & 0x00FF00FFu) * a_w) >> 8) & 0x00FF00FFu;
                    const uint32_t g =
                        (((p0 & 0x0000FF00u) * inv_w + (p1 & 0x0000FF00u) * a_w) >> 8) & 0x0000FF00u;
                    bg_strip_.pixels[i] = rb | g;
                }
                panel_dirty_ = true;
            }
        }

        bool need_flush = false;
        if (panel_dirty_) {
            redraw();
            panel_dirty_ = false;
            need_flush = true;
        }
        if (popup_dirty_ && popup_kind_ != PopupKind::None) {
            redraw_popup();
            popup_dirty_ = false;
            need_flush = true;
        } else if (popup_kind_ == PopupKind::None) {
            popup_dirty_ = false;
        }
        if (need_flush) {
            xcb_flush(conn_);
        }

        if (xcb_connection_has_error(conn_)) {
            std::cerr << "lunar-panel: X connection lost\n";
            return 1;
        }
        if (!running_) break;

        next_ev.reset(xcb_poll_for_queued_event(conn_));
        if (next_ev) {
            continue;
        }

        struct pollfd pfds[3]{};
        nfds_t nfds = 1;
        int notify_pfd_idx = -1;
        int inotify_pfd_idx = -1;
        pfds[0].fd = xfd;
        pfds[0].events = POLLIN;
        if (notify_fd_ >= 0) {
            notify_pfd_idx = static_cast<int>(nfds);
            pfds[nfds].fd = notify_fd_;
            pfds[nfds].events = static_cast<short>(POLLIN | (!notify_tx_buf_.empty() ? POLLOUT : 0));
            ++nfds;
        }
        if (inotify_fd_ >= 0) {
            inotify_pfd_idx = static_cast<int>(nfds);
            pfds[nfds].fd = inotify_fd_;
            pfds[nfds].events = POLLIN;
            ++nfds;
        }
        int poll_ms = 1000;
        if (has_active_popup_animation() || bg_fade_active_) {
            poll_ms = 14;
        } else if (quick_async_ && quick_async_->pending.load(std::memory_order_acquire)) {
            poll_ms = 35;
        } else if (popup_kind_ != PopupKind::None && !popup_kb_grabbed_) {
            poll_ms = 25;
        } else if (popup_kind_ != PopupKind::None) {
            poll_ms = 250;
        } else if (recording_active_ || settings_.clock_show_seconds || inotify_fd_ < 0 || notify_fd_ < 0) {
            poll_ms = 500;
        } else {
            const std::time_t cur_s = std::time(nullptr);
            const int ms_next_min = static_cast<int>((60 - (cur_s % 60)) * 1000 + 50);
            poll_ms = std::clamp(ms_next_min, 250, 15000);
            if (wallpaper_cycle_) {
                const int interval_ms = std::max(5, settings_.wallpaper_cycle_seconds) * 1000;
                const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - last_cycle_time_).count();
                const int rem_cycle = static_cast<int>(std::clamp<long long>(interval_ms - elapsed_ms, 50, 15000));
                poll_ms = std::min(poll_ms, rem_cycle);
            }
        }
        if (bg_pending_refresh_) {
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                bg_pending_refresh_at_ - std::chrono::steady_clock::now()).count();
            poll_ms = std::min(poll_ms, static_cast<int>(std::clamp<long long>(rem, 10, 400)));
        }
        if (quick_pending_refresh_) {
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                quick_pending_refresh_at_ - std::chrono::steady_clock::now()).count();
            poll_ms = std::min(poll_ms, static_cast<int>(std::clamp<long long>(rem, 10, 150)));
        }
        int ret = poll(pfds, nfds, poll_ms);
        if (ret < 0 && errno != EINTR) {
            break;
        }
        if (ret > 0 && notify_pfd_idx >= 0) {
            if (notify_fd_ >= 0 && (pfds[notify_pfd_idx].revents & POLLOUT)) {
                int so_err = 0;
                socklen_t so_len = sizeof(so_err);
                if (getsockopt(notify_fd_, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 && so_err != 0) {
                    close(notify_fd_);
                    notify_fd_ = -1;
                    notify_rx_buf_.clear();
                    notify_tx_buf_.clear();
                } else {
                    flush_notify_tx();
                }
            }
            if (notify_fd_ >= 0 && (pfds[notify_pfd_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
                if (poll_notify_ipc()) {
                    panel_dirty_ = true;
                    if (popup_kind_ == PopupKind::NotificationCenter) {
                        popup_dirty_ = true;
                    }
                }
            }
        }
        if (ret > 0 && inotify_pfd_idx >= 0 && (pfds[inotify_pfd_idx].revents & POLLIN)) {
            poll_inotify();
        }
    }
    return 0;
}

void Panel::handle_event(xcb_generic_event_t* event) {
    const uint8_t type = event->response_type & ~0x80;
    switch (type) {
    case 0: {
        const auto* err = reinterpret_cast<const xcb_generic_error_t*>(event);
        if (err->error_code != XCB_WINDOW && err->error_code != XCB_DRAWABLE) {
            std::cerr << "lunar-panel: X11 error code=" << static_cast<int>(err->error_code) << '\n';
        }
        break;
    }
    case XCB_EXPOSE: {
        const auto* ex = reinterpret_cast<const xcb_expose_event_t*>(event);
        if (ex->count > 0) break;
        if (ex->window == popup_win_ && popup_kind_ != PopupKind::None) {
            popup_dirty_ = true;
        } else if (ex->window == win_) {
            panel_dirty_ = true;
        }
        break;
    }
    case XCB_PROPERTY_NOTIFY:
        on_property_notify(reinterpret_cast<const xcb_property_notify_event_t*>(event));
        break;
    case XCB_CONFIGURE_NOTIFY:
        on_configure_notify(reinterpret_cast<const xcb_configure_notify_event_t*>(event));
        break;
    case XCB_BUTTON_PRESS:
        on_button_press(reinterpret_cast<const xcb_button_press_event_t*>(event));
        break;
    case XCB_BUTTON_RELEASE:
        on_button_release(reinterpret_cast<const xcb_button_release_event_t*>(event));
        break;
    case XCB_MOTION_NOTIFY:
        on_motion_notify(reinterpret_cast<const xcb_motion_notify_event_t*>(event));
        break;
    case XCB_KEY_PRESS:
        on_key_press(reinterpret_cast<const xcb_key_press_event_t*>(event));
        break;
    case XCB_KEY_RELEASE:
        on_key_release(reinterpret_cast<const xcb_key_release_event_t*>(event));
        break;
    case XCB_CLIENT_MESSAGE:
        on_client_message(reinterpret_cast<const xcb_client_message_event_t*>(event));
        break;
    default:
        if (randr_event_base_ != 0 &&
            (type == randr_event_base_ + XCB_RANDR_SCREEN_CHANGE_NOTIFY ||
             type == randr_event_base_ + XCB_RANDR_NOTIFY)) {
            recheck_primary_monitor();
        }
        break;
    }
}

void Panel::on_property_notify(const xcb_property_notify_event_t* ev) {
    if (!ewmh_initialized_) return;
    if (ev->window == screen_->root) {
        if (ev->atom == ewmh_._NET_ACTIVE_WINDOW) {
            const xcb_window_t prev_active = active_window_;
            const std::string prev_title = active_title_;
            refresh_active_window();
            bool known = (active_window_ == XCB_WINDOW_NONE);
            if (!known) {
                for (const auto& item : task_items_) {
                    if (item.window == active_window_) {
                        known = true;
                        break;
                    }
                }
            }
            if (!known) {
                refresh_client_list();
                panel_dirty_ = true;
            } else if (active_window_ != prev_active || active_title_ != prev_title) {
                panel_dirty_ = true;
            }
        } else if (ev->atom == ewmh_._NET_CLIENT_LIST) {
            refresh_client_list();
            bg_pending_refresh_ = true;
            bg_pending_refresh_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
            panel_dirty_ = true;
            if (popup_kind_ == PopupKind::GnomeAppGrid) {
                popup_dirty_ = true;
            }
        } else if (ev->atom == ewmh_._NET_CURRENT_DESKTOP ||
                   ev->atom == ewmh_._NET_NUMBER_OF_DESKTOPS) {
            refresh_current_desktop();
            if (ev->atom == ewmh_._NET_NUMBER_OF_DESKTOPS) {
                refresh_client_list();
            }
            panel_dirty_ = true;
            if (popup_kind_ == PopupKind::GnomeAppGrid) {
                popup_dirty_ = true;
            }
        }
    } else if (ev->atom == ewmh_._NET_WM_NAME || ev->atom == XCB_ATOM_WM_NAME) {
        const std::string new_title = read_window_title(ev->window);
        bool changed = false;
        if (ev->window == active_window_ && new_title != active_title_) {
            active_title_ = new_title;
            changed = true;
        }
        bool found = false;
        for (auto& item : task_items_) {
            if (item.window == ev->window) {
                found = true;
                if (item.title != new_title) {
                    item.title = new_title;
                    changed = true;
                }
                break;
            }
        }
        if (!found && ev->window == active_window_) {
            refresh_client_list();
            changed = true;
        }
        if (changed) {
            panel_dirty_ = true;
        }
    } else if (ev->atom == ewmh_._NET_WM_DESKTOP || ev->atom == XCB_ATOM_WM_HINTS ||
               ev->atom == ewmh_._NET_WM_STATE) {
        refresh_client_list();
        panel_dirty_ = true;
    }
}

void Panel::recheck_primary_monitor() {
    if (!conn_ || !screen_) return;
    const MonitorInfo pmon = primary_monitor(query_monitors(conn_, screen_));
    int16_t next_x = 0, next_y = 0;
    uint16_t next_w = 0, next_h = 0;
    compute_bar_geometry(pmon.rect, bar_layout_, next_x, next_y, next_w, next_h);
    if (next_x != panel_x_ || next_y != panel_y_ || next_w != width_ ||
        next_h != height_ || pmon.rect.height != screen_height_ ||
        pmon.rect.width != primary_mon_rect_.width ||
        pmon.rect.x != primary_mon_rect_.x || pmon.rect.y != primary_mon_rect_.y) {
        primary_mon_rect_ = pmon.rect;
        panel_x_ = next_x;
        panel_y_ = next_y;
        width_ = next_w;
        height_ = next_h;
        screen_height_ = pmon.rect.height;
        apply_panel_window_geometry();
        recreate_backbuffer();
        rebuild_background_strip();
        publish_dock_properties();
        gnome_bg_key_.clear();
        close_popup();
        panel_dirty_ = true;
    }
}

void Panel::on_configure_notify(const xcb_configure_notify_event_t* ev) {
    if (ev->window == screen_->root && ev->width > 0 && ev->height > 0) {
        recheck_primary_monitor();
    }
}

void Panel::activate_pinned_item(const PinnedItem& pin, bool shift_held) {
    if (!pin.running_windows.empty() && !shift_held) {
        close_popup();
        if (pin.running_windows.size() == 1) {
            const xcb_window_t w = pin.running_windows[0];
            if (w == active_window_ && !pin.all_minimized) {
                send_toggle_minimize(w);
            } else {
                send_activate_window(w);
            }
        } else {
            size_t next_idx = 0;
            for (size_t i = 0; i < pin.running_windows.size(); ++i) {
                if (pin.running_windows[i] == active_window_) {
                    next_idx = (i + 1) % pin.running_windows.size();
                    break;
                }
            }
            send_activate_window(pin.running_windows[next_idx]);
        }
    } else if (pin.app.id == "zorin-appearance.desktop") {
        open_popup(PopupKind::Appearance);
    } else {
        close_popup();
        AppRegistry::launch_app(pin.app);
    }
}

void Panel::on_button_press(const xcb_button_press_event_t* ev) {
    if (ev->event == popup_win_) {
        handle_popup_button_press(ev);
        return;
    }
    if (ev->event != win_) return;

    // Check pinned taskbar icons first:
    // - LMB: drag-to-reorder on motion, or activate/minimize/cycle/launch on release
    // - MMB: launch new
    // - RMB: open taskbar app context menu (Start, Pin/Unpin, Close All)
    for (const auto& pin : pinned_hit_items_) {
        if (ev->event_x >= pin.x1 && ev->event_x <= pin.x2) {
            if (ev->detail == XCB_BUTTON_INDEX_3) {
                clear_desktop_context_hint();
                taskbar_ctx_target_ = TaskbarCtxTarget{};
                taskbar_ctx_target_.valid = true;
                taskbar_ctx_target_.has_app = true;
                taskbar_ctx_target_.app = pin.app;
                taskbar_ctx_target_.title = pin.app.name;
                if (!pin.running_windows.empty()) {
                    taskbar_ctx_target_.window = pin.running_windows.front();
                }
                const int16_t ctx_x = static_cast<int16_t>(panel_x_ + (pin.x1 + pin.x2) / 2);
                const int16_t ctx_y = is_bottom_bar()
                                          ? static_cast<int16_t>(panel_y_ - 4)
                                          : static_cast<int16_t>(panel_y_ + height_ + 4);
                open_popup(PopupKind::ContextMenu, ctx_x, ctx_y);
            } else if (ev->detail == XCB_BUTTON_INDEX_2) {
                close_popup();
                AppRegistry::launch_app(pin.app);
            } else if (ev->detail == XCB_BUTTON_INDEX_1) {
                task_drag_kind_ = TaskDragKind::Pinned;
                task_drag_active_ = false;
                task_drag_shift_ = (ev->state & XCB_MOD_MASK_SHIFT) != 0;
                task_drag_start_x_ = ev->event_x;
                task_drag_cur_x_ = ev->event_x;
                task_drag_pin_id_ = pin.app.id;
                task_drag_win_ = XCB_WINDOW_NONE;
                xcb_grab_pointer(conn_, 0, win_,
                                 XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
                                 XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                                 XCB_WINDOW_NONE, XCB_CURSOR_NONE, ev->time);
            }
            return;
        }
    }

    // Check taskbar window pills next (LMB drag-to-reorder or click activate/minimize, MMB closes, RMB context menu)
    for (const auto& item : task_items_) {
        if (ev->event_x >= item.x1 && ev->event_x <= item.x2) {
            if (ev->detail == XCB_BUTTON_INDEX_3) {
                clear_desktop_context_hint();
                taskbar_ctx_target_ = TaskbarCtxTarget{};
                taskbar_ctx_target_.valid = true;
                taskbar_ctx_target_.window = item.window;
                taskbar_ctx_target_.wm_instance = item.wm_instance;
                taskbar_ctx_target_.wm_class = item.wm_class;
                taskbar_ctx_target_.title = item.title;
                if (const DesktopApp* matched = find_app_for_task(item)) {
                    taskbar_ctx_target_.has_app = true;
                    taskbar_ctx_target_.app = *matched;
                }
                const int16_t ctx_x = static_cast<int16_t>(panel_x_ + (item.x1 + item.x2) / 2);
                const int16_t ctx_y = is_bottom_bar()
                                          ? static_cast<int16_t>(panel_y_ - 4)
                                          : static_cast<int16_t>(panel_y_ + height_ + 4);
                open_popup(PopupKind::ContextMenu, ctx_x, ctx_y);
            } else if (ev->detail == XCB_BUTTON_INDEX_2) {
                close_popup();
                send_close_window(item.window);
            } else if (ev->detail == XCB_BUTTON_INDEX_1) {
                task_drag_kind_ = TaskDragKind::Task;
                task_drag_active_ = false;
                task_drag_shift_ = false;
                task_drag_start_x_ = ev->event_x;
                task_drag_cur_x_ = ev->event_x;
                task_drag_pin_id_.clear();
                task_drag_win_ = item.window;
                xcb_grab_pointer(conn_, 0, win_,
                                 XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
                                 XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                                 XCB_WINDOW_NONE, XCB_CURSOR_NONE, ev->time);
            }
            return;
        }
    }

    // RMB anywhere else on panel opens panel context menu (clear any stale desktop/taskbar hint)
    if (ev->detail == XCB_BUTTON_INDEX_3) {
        if (ws_add_max_x_ >= ws_add_min_x_ &&
            ev->event_x >= ws_add_min_x_ && ev->event_x <= ws_add_max_x_ && num_desktops_ > 1) {
            close_popup();
            send_set_num_desktops(num_desktops_ - 1);
            return;
        }
        taskbar_ctx_target_ = TaskbarCtxTarget{};
        if (ev->event_x >= tray_hit_min_x_) {
            open_popup(popup_kind_ == PopupKind::QuickSettings
                           ? PopupKind::None
                           : PopupKind::QuickSettings);
        } else {
            clear_desktop_context_hint();
            const int16_t ctx_y = is_bottom_bar()
                                      ? static_cast<int16_t>(panel_y_ - 4)
                                      : static_cast<int16_t>(panel_y_ + height_ + 4);
            open_popup(PopupKind::ContextMenu, ev->root_x, ctx_y);
        }
        return;
    }

    // Scroll wheel over workspace bar cycles workspaces smoothly
    if ((ev->detail == XCB_BUTTON_INDEX_4 || ev->detail == XCB_BUTTON_INDEX_5) &&
        ev->event_x >= ws_hit_min_x_ && ev->event_x <= ws_hit_max_x_ && num_desktops_ > 1) {
        close_popup();
        const uint32_t next_ws = (ev->detail == XCB_BUTTON_INDEX_4)
            ? ((current_desktop_ + num_desktops_ - 1) % num_desktops_)
            : ((current_desktop_ + 1) % num_desktops_);
        send_switch_desktop(next_ws);
        return;
    }

    if (ev->detail != XCB_BUTTON_INDEX_1) return;

    if (ev->event_x >= apps_hit_min_x_ && ev->event_x <= apps_hit_max_x_) {
        const auto now = std::chrono::steady_clock::now();
        const bool dbl = (popup_kind_ == PopupKind::AppMenu &&
                          std::chrono::duration_cast<std::chrono::milliseconds>(
                              now - last_apps_btn_click_time_).count() <= 450);
        last_apps_btn_click_time_ = now;
        open_popup(dbl ? PopupKind::GnomeAppGrid
                       : (popup_kind_ == PopupKind::AppMenu ? PopupKind::None : PopupKind::AppMenu));
    } else if (ws_add_max_x_ >= ws_add_min_x_ &&
               ev->event_x >= ws_add_min_x_ && ev->event_x <= ws_add_max_x_) {
        close_popup();
        const uint32_t next_idx = num_desktops_;
        send_set_num_desktops(num_desktops_ + 1);
        send_switch_desktop(next_idx);
    } else if (ev->event_x >= ws_hit_min_x_ && ev->event_x <= ws_hit_max_x_) {
        close_popup();
        bool switched = false;
        for (const auto& pill : ws_pill_hits_) {
            if (ev->event_x >= pill.x1 && ev->event_x <= pill.x2) {
                send_switch_desktop(pill.desktop);
                switched = true;
                break;
            }
        }
        if (!switched) {
            send_switch_desktop((current_desktop_ + 1) % num_desktops_);
        }
    } else if (sni_arrow_max_x_ >= sni_arrow_min_x_ &&
               ev->event_x >= sni_arrow_min_x_ && ev->event_x <= sni_arrow_max_x_) {
        if (popup_kind_ == PopupKind::SystemTray) {
            close_popup();
        } else {
            refresh_tray_items();
            const int16_t anchor_x = static_cast<int16_t>(panel_x_ + (sni_arrow_min_x_ + sni_arrow_max_x_) / 2);
            open_popup(PopupKind::SystemTray, anchor_x, panel_y_);
        }
    } else if (recording_active_ && ev->event_x >= rec_hit_min_x_ && ev->event_x <= rec_hit_max_x_) {
        close_popup();
        spawn_lunar_capture("stop");
    } else if (ev->event_x >= bg_hit_min_x_ && ev->event_x <= bg_hit_max_x_) {
        open_popup(popup_kind_ == PopupKind::BackgroundApps
                       ? PopupKind::None
                       : PopupKind::BackgroundApps);
    } else if (ev->event_x >= live_hit_min_x_ && ev->event_x <= live_hit_max_x_) {
        if (popup_kind_ != PopupKind::GeminiLive) {
            ensure_gemini_live_daemon_running();
            open_popup(PopupKind::GeminiLive);
        } else {
            open_popup(PopupKind::None);
        }
    } else if (ev->event_x >= term_hit_min_x_ && ev->event_x <= term_hit_max_x_) {
        close_popup();
        spawn_terminal();
    } else if (ev->event_x >= notif_hit_min_x_ && ev->event_x <= notif_hit_max_x_) {
        open_popup(popup_kind_ == PopupKind::NotificationCenter
                       ? PopupKind::None
                       : PopupKind::NotificationCenter);
    } else if (ev->event_x >= tray_hit_min_x_) {
        open_popup(popup_kind_ == PopupKind::QuickSettings
                       ? PopupKind::None
                       : PopupKind::QuickSettings);
    } else {
        close_popup();
    }
}

void Panel::on_button_release(const xcb_button_release_event_t* ev) {
    if (dragging_volume_) {
        dragging_volume_ = false;
        if (pending_drag_volume_ >= 0) {
            const int final_pct = pending_drag_volume_;
            pending_drag_volume_ = -1;
            set_system_volume(final_pct);
        }
    }
    if (dragging_app_stream_idx_ >= 0) {
        const size_t idx = static_cast<size_t>(dragging_app_stream_idx_);
        dragging_app_stream_idx_ = -1;
        if (pending_drag_app_vol_ >= 0) {
            const int final_pct = pending_drag_app_vol_;
            pending_drag_app_vol_ = -1;
            set_app_stream_volume(idx, final_pct);
        }
    }
    if (task_drag_kind_ == TaskDragKind::None) return;

    xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
    const TaskDragKind kind = task_drag_kind_;
    const bool was_drag = task_drag_active_;
    const bool shift_held = task_drag_shift_;
    const std::string pin_id = task_drag_pin_id_;
    const xcb_window_t dwin = task_drag_win_;

    task_drag_kind_ = TaskDragKind::None;
    task_drag_active_ = false;
    task_drag_shift_ = false;
    task_drag_pin_id_.clear();
    task_drag_win_ = XCB_WINDOW_NONE;

    if (ev->detail != XCB_BUTTON_INDEX_1) {
        panel_dirty_ = true;
        return;
    }

    if (was_drag) {
        if (kind == TaskDragKind::Pinned) {
            save_taskbar_pins(taskbar_pins_);
        }
        panel_dirty_ = true;
        return;
    }

    // Short click (below drag threshold): trigger normal click action
    if (kind == TaskDragKind::Pinned) {
        for (const auto& pin : pinned_hit_items_) {
            if (pin.app.id == pin_id) {
                activate_pinned_item(pin, shift_held);
                break;
            }
        }
    } else if (kind == TaskDragKind::Task) {
        for (const auto& item : task_items_) {
            if (item.window == dwin) {
                close_popup();
                if (item.window == active_window_ && !item.minimized) {
                    send_toggle_minimize(item.window);
                } else {
                    send_activate_window(item.window);
                }
                break;
            }
        }
    }
    panel_dirty_ = true;
}

void Panel::on_motion_notify(const xcb_motion_notify_event_t* ev) {
    if (ev->event == win_ && task_drag_kind_ != TaskDragKind::None) {
        task_drag_cur_x_ = ev->event_x;
        if (!task_drag_active_ && std::abs(ev->event_x - task_drag_start_x_) >= 6) {
            task_drag_active_ = true;
            close_popup();
            panel_dirty_ = true;
        }
        if (task_drag_active_) {
            if (task_drag_kind_ == TaskDragKind::Pinned && !pinned_hit_items_.empty()) {
                int cur_idx = -1;
                for (size_t i = 0; i < taskbar_pins_.size(); ++i) {
                    if (taskbar_pins_[i].id == task_drag_pin_id_) {
                        cur_idx = static_cast<int>(i);
                        break;
                    }
                }
                int target_idx = cur_idx;
                if (cur_idx >= 0 && static_cast<size_t>(cur_idx) < pinned_hit_items_.size()) {
                    const int cur_x1 = pinned_hit_items_[cur_idx].x1;
                    const int cur_x2 = pinned_hit_items_[cur_idx].x2;
                    if (ev->event_x < cur_x1 || ev->event_x > cur_x2) {
                        if (ev->event_x < pinned_hit_items_.front().x1) {
                            target_idx = 0;
                        } else if (ev->event_x > pinned_hit_items_.back().x2) {
                            target_idx = static_cast<int>(pinned_hit_items_.size()) - 1;
                        } else {
                            for (size_t i = 0; i < pinned_hit_items_.size(); ++i) {
                                if (ev->event_x >= pinned_hit_items_[i].x1 &&
                                    ev->event_x <= pinned_hit_items_[i].x2) {
                                    target_idx = static_cast<int>(i);
                                    break;
                                }
                            }
                        }
                    }
                    if (target_idx != cur_idx && target_idx >= 0 &&
                        static_cast<size_t>(target_idx) < taskbar_pins_.size()) {
                        DesktopApp moved = std::move(taskbar_pins_[cur_idx]);
                        taskbar_pins_.erase(taskbar_pins_.begin() + cur_idx);
                        taskbar_pins_.insert(taskbar_pins_.begin() + target_idx, std::move(moved));
                        rebind_task_pins();
                        panel_dirty_ = true;
                    }
                }
            } else if (task_drag_kind_ == TaskDragKind::Task) {
                std::vector<size_t> vis_indices;
                for (size_t i = 0; i < task_items_.size(); ++i) {
                    if (task_items_[i].pinned_idx < 0 && task_items_[i].x2 > task_items_[i].x1) {
                        vis_indices.push_back(i);
                    }
                }
                int cur_pos = -1;
                for (size_t k = 0; k < vis_indices.size(); ++k) {
                    if (task_items_[vis_indices[k]].window == task_drag_win_) {
                        cur_pos = static_cast<int>(k);
                        break;
                    }
                }
                if (cur_pos >= 0) {
                    const auto& cur_item = task_items_[vis_indices[cur_pos]];
                    int target_pos = cur_pos;
                    if (ev->event_x < cur_item.x1 || ev->event_x > cur_item.x2) {
                        if (ev->event_x < task_items_[vis_indices.front()].x1) {
                            target_pos = 0;
                        } else if (ev->event_x > task_items_[vis_indices.back()].x2) {
                            target_pos = static_cast<int>(vis_indices.size()) - 1;
                        } else {
                            for (size_t k = 0; k < vis_indices.size(); ++k) {
                                const auto& cand = task_items_[vis_indices[k]];
                                if (ev->event_x >= cand.x1 && ev->event_x <= cand.x2) {
                                    target_pos = static_cast<int>(k);
                                    break;
                                }
                            }
                        }
                    }
                    if (target_pos != cur_pos) {
                        const xcb_window_t target_win = task_items_[vis_indices[target_pos]].window;
                        const size_t src_ti = vis_indices[cur_pos];
                        const size_t dst_ti = vis_indices[target_pos];
                        TaskItem moved = std::move(task_items_[src_ti]);
                        task_items_.erase(task_items_.begin() + static_cast<ptrdiff_t>(src_ti));
                        task_items_.insert(task_items_.begin() + static_cast<ptrdiff_t>(dst_ti), std::move(moved));
                        std::erase(custom_task_order_, task_drag_win_);
                        auto ins_it = std::find(custom_task_order_.begin(), custom_task_order_.end(), target_win);
                        if (target_pos > cur_pos && ins_it != custom_task_order_.end()) {
                            ++ins_it;
                        }
                        custom_task_order_.insert(ins_it, task_drag_win_);
                        panel_dirty_ = true;
                    }
                }
            }
        }
        return;
    }

    if (popup_kind_ == PopupKind::None || ev->event != popup_win_) return;
    popup_hover_x_ = ev->event_x;
    popup_hover_y_ = ev->event_y;

    if (popup_kind_ == PopupKind::QuickSettings && dragging_volume_) {
        const int pct = std::clamp(
            ((ev->event_x - kSliderX) * 100) / std::max(1, kSliderW), 0, 100);
        if (pct != quick_status_.volume_pct) {
            quick_status_.volume_pct = pct;
            if (quick_async_) quick_async_->gen.fetch_add(1, std::memory_order_acq_rel);
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_vol_apply_time_).count() >= 50) {
                set_system_volume(pct);
                last_vol_apply_time_ = now;
                pending_drag_volume_ = -1;
            } else {
                pending_drag_volume_ = pct;
            }
            popup_dirty_ = true;
        }
    }
    if (popup_kind_ == PopupKind::QuickSettings && dragging_app_stream_idx_ >= 0 &&
        static_cast<size_t>(dragging_app_stream_idx_) < app_audio_streams_.size()) {
        const size_t idx = static_cast<size_t>(dragging_app_stream_idx_);
        const int pct = std::clamp(
            ((ev->event_x - kMixerSliderX) * 100) / std::max(1, kMixerSliderW), 0, 100);
        if (pct != app_audio_streams_[idx].volume) {
            app_audio_streams_[idx].volume = pct;
            if (quick_async_) quick_async_->gen.fetch_add(1, std::memory_order_acq_rel);
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_app_vol_apply_time_).count() >= 50) {
                set_app_stream_volume(idx, pct);
                last_app_vol_apply_time_ = now;
                pending_drag_app_vol_ = -1;
            } else {
                pending_drag_app_vol_ = pct;
            }
            popup_dirty_ = true;
        }
    }

    const int next_hover_id = compute_popup_hover_id(ev->event_x, ev->event_y);
    if (next_hover_id != last_popup_hover_id_) {
        last_popup_hover_id_ = next_hover_id;
        popup_dirty_ = true;
    }
}

void Panel::on_key_press(const xcb_key_press_event_t* ev) {
    if (popup_kind_ == PopupKind::None || !keysyms_) return;

    const int col = (ev->state & XCB_MOD_MASK_SHIFT) ? 1 : 0;
    const xcb_keysym_t ks = xcb_key_symbols_get_keysym(keysyms_, ev->detail, col);

    if (ks == XK_Super_L || ks == XK_Super_R) {
        super_tap_pending_ = true;
        super_keycode_ = ev->detail;
        return;
    }
    super_tap_pending_ = false;

    if (ks == XK_Escape) {
        close_popup();
        return;
    }

    if (popup_kind_ == PopupKind::GnomeAppGrid) {
        handle_gnome_app_grid_key(ev, ks);
        if (popup_kind_ != PopupKind::None) popup_dirty_ = true;
        return;
    }

    if (popup_kind_ == PopupKind::WallpaperPicker) {
        const int total_rows = static_cast<int>(
            (filtered_wp_indices_.size() + kWpCols - 1) / kWpCols);
        const int max_scroll = std::max(0, total_rows - kWpVisibleRows);
        if (ks == XK_Down || ks == XK_Page_Down) {
            wp_scroll_row_ = std::min(max_scroll, wp_scroll_row_ + 1);
            popup_dirty_ = true;
        } else if (ks == XK_Up || ks == XK_Page_Up) {
            wp_scroll_row_ = std::max(0, wp_scroll_row_ - 1);
            popup_dirty_ = true;
        }
        return;
    }

    if (popup_kind_ == PopupKind::BackgroundApps) {
        const int max_vis = std::max(1, (static_cast<int>(popup_h_) - 68) / 48);
        const int max_scroll = std::max(0, static_cast<int>(bg_apps_.size()) - max_vis);
        if (ks == XK_Down || ks == XK_Page_Down) {
            bg_scroll_offset_ = std::min(max_scroll, bg_scroll_offset_ + 1);
            popup_dirty_ = true;
        } else if (ks == XK_Up || ks == XK_Page_Up) {
            bg_scroll_offset_ = std::max(0, bg_scroll_offset_ - 1);
            popup_dirty_ = true;
        }
        return;
    }

    if (popup_kind_ == PopupKind::GeminiLive && editing_api_key_) {
        if (ks == XK_BackSpace) {
            if (!api_key_input_.empty()) {
                api_key_input_.pop_back();
                popup_dirty_ = true;
            }
        } else if (ks == XK_Return || ks == XK_KP_Enter) {
            save_gemini_api_key(api_key_input_);
            editing_api_key_ = false;
            popup_dirty_ = true;
        } else if (!(ev->state & (XCB_MOD_MASK_1 | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_4)) &&
                   ks >= 0x20 && ks <= 0x7E) {
            if (api_key_input_.size() < 128) {
                api_key_input_.push_back(static_cast<char>(ks));
                popup_dirty_ = true;
            }
        }
        return;
    }

    if (popup_kind_ == PopupKind::RunHelp) {
        if (ks == XK_Down) {
            ++run_help_scroll_;
            popup_dirty_ = true;
        } else if (ks == XK_Up) {
            run_help_scroll_ = std::max(0, run_help_scroll_ - 1);
            popup_dirty_ = true;
        } else if (ks == XK_Page_Down) {
            run_help_scroll_ += 8;
            popup_dirty_ = true;
        } else if (ks == XK_Page_Up) {
            run_help_scroll_ = std::max(0, run_help_scroll_ - 8);
            popup_dirty_ = true;
        } else if (ks == XK_BackSpace) {
            open_popup(PopupKind::RunDialog);
        }
        return;
    }

    if (popup_kind_ == PopupKind::RunDialog) {
        const ParsedShortcut run_sc = parse_shortcut_spec(settings_.shortcut_run_dialog);
        const uint16_t pressed_mods = ev->state &
            (XCB_MOD_MASK_SHIFT | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_4);
        xcb_keysym_t ks0 = xcb_key_symbols_get_keysym(keysyms_, ev->detail, 0);
        if (ks0 >= XK_A && ks0 <= XK_Z) ks0 = static_cast<xcb_keysym_t>(ks0 - XK_A + XK_a);
        if ((run_sc.valid && pressed_mods == run_sc.mods && ks0 == run_sc.keysym) ||
            ((ev->state & XCB_MOD_MASK_1) && ks == XK_F2)) {
            close_popup();
            return;
        }
        if ((ev->state & XCB_MOD_MASK_CONTROL) && (ks == XK_u || ks == XK_U)) {
            run_query_.clear();
            update_run_suggestions();
            popup_dirty_ = true;
            return;
        }
        if (ks == XK_Down) {
            if (!run_suggestions_.empty()) {
                run_selected_idx_ = (run_selected_idx_ + 1) % static_cast<int>(run_suggestions_.size());
                popup_dirty_ = true;
            }
            return;
        }
        if (ks == XK_Up) {
            if (!run_suggestions_.empty()) {
                const int n = static_cast<int>(run_suggestions_.size());
                run_selected_idx_ = (run_selected_idx_ - 1 + n) % n;
                popup_dirty_ = true;
            }
            return;
        }
        if (ks == XK_Tab) {
            if (run_selected_idx_ >= 0 &&
                static_cast<size_t>(run_selected_idx_) < run_suggestions_.size()) {
                const RunSuggestion& sug = run_suggestions_[run_selected_idx_];
                if (!sug.payload.empty()) {
                    run_query_ = (sug.kind == "calc") ? ("=" + sug.payload) : sug.payload;
                    update_run_suggestions();
                    popup_dirty_ = true;
                }
            }
            return;
        }
        if (ks == XK_BackSpace) {
            if (!run_query_.empty()) {
                run_query_.pop_back();
                update_run_suggestions();
                popup_dirty_ = true;
            }
        } else if (ks == XK_Return || ks == XK_KP_Enter) {
            if (run_selected_idx_ >= 0 &&
                static_cast<size_t>(run_selected_idx_) < run_suggestions_.size() &&
                !(trim_copy(run_query_).empty() && run_suggestions_.empty())) {
                execute_run_suggestion(run_suggestions_[run_selected_idx_]);
            } else {
                execute_run_command(run_query_);
            }
        } else if (!(ev->state & (XCB_MOD_MASK_1 | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_4)) &&
                   ks >= 0x20 && ks <= 0x7E) {
            if (run_query_.size() < 120) {
                run_query_.push_back(static_cast<char>(ks));
                update_run_suggestions();
                popup_dirty_ = true;
            }
        }
        return;
    }

    if (popup_kind_ != PopupKind::AppMenu) return;

    if ((ev->state & XCB_MOD_MASK_CONTROL) && (ks == XK_u || ks == XK_U)) {
        if (!search_query_.empty()) {
            search_query_.clear();
            update_filtered_apps();
            popup_dirty_ = true;
        }
        return;
    }

    if (ks == XK_Tab || ks == XK_ISO_Left_Tab) {
        size_t cur_i = 0;
        for (size_t i = 0; i < kCategories.size(); ++i) {
            if (active_category_ == kCategories[i]) { cur_i = i; break; }
        }
        const int step = (ev->state & XCB_MOD_MASK_SHIFT) ? -1 : 1;
        cur_i = (cur_i + kCategories.size() + step) % kCategories.size();
        active_category_ = kCategories[cur_i];
        update_filtered_apps();
        popup_dirty_ = true;
        return;
    }

    const int pal_count = std::min<int>(static_cast<int>(palette_items_.size()), kMaxPaletteItems);
    const int pal_section_h = (pal_count > 0) ? (pal_count * kPaletteRowH + 10) : 0;
    const int grid_top_y = kGridTopY + pal_section_h;
    const int vis_app_rows = std::max(1, (static_cast<int>(popup_h_) - 38 - grid_top_y) / kCellH);

    if (ks == XK_BackSpace) {
        if (!search_query_.empty()) {
            search_query_.pop_back();
            update_filtered_apps();
            popup_dirty_ = true;
        }
    } else if (ks == XK_Return || ks == XK_KP_Enter) {
        if (selected_palette_pos_ >= 0 && selected_palette_pos_ < pal_count) {
            const PaletteItem item = palette_items_[selected_palette_pos_];
            execute_palette_item(item);
            return;
        }
        if (selected_app_pos_ >= 0 &&
            static_cast<size_t>(selected_app_pos_) < filtered_app_indices_.size()) {
            const DesktopApp app = app_registry_.apps()[filtered_app_indices_[selected_app_pos_]];
            if (app.id == "zorin-appearance.desktop") {
                open_popup(PopupKind::Appearance);
                return;
            }
            close_popup();
            AppRegistry::launch_app(app);
        }
    } else if (ks == XK_Page_Down || ks == XK_Next) {
        const int total_rows = static_cast<int>((filtered_app_indices_.size() + kAppCols - 1) / kAppCols);
        const int max_scroll = std::max(0, total_rows - vis_app_rows);
        app_scroll_row_ = std::min(max_scroll, app_scroll_row_ + 1);
        selected_palette_pos_ = -1;
        selected_app_pos_ = std::min(static_cast<int>(filtered_app_indices_.size()) - 1,
                                     std::max(0, app_scroll_row_ * kAppCols));
        popup_dirty_ = true;
        return;
    } else if (ks == XK_Page_Up || ks == XK_Prior) {
        app_scroll_row_ = std::max(0, app_scroll_row_ - 1);
        selected_palette_pos_ = -1;
        selected_app_pos_ = std::max(0, app_scroll_row_ * kAppCols);
        popup_dirty_ = true;
        return;
    } else if (ks == XK_Right) {
        if (selected_palette_pos_ < 0 &&
            selected_app_pos_ + 1 < static_cast<int>(filtered_app_indices_.size())) {
            ++selected_app_pos_;
            popup_dirty_ = true;
        }
    } else if (ks == XK_Left) {
        if (selected_palette_pos_ < 0 && selected_app_pos_ > 0) {
            --selected_app_pos_;
            popup_dirty_ = true;
        }
    } else if (ks == XK_Down) {
        if (selected_palette_pos_ >= 0) {
            if (selected_palette_pos_ + 1 < pal_count) {
                ++selected_palette_pos_;
                popup_dirty_ = true;
            } else if (!filtered_app_indices_.empty()) {
                selected_palette_pos_ = -1;
                selected_app_pos_ = 0;
                app_scroll_row_ = 0;
                popup_dirty_ = true;
            }
        } else if (selected_app_pos_ + kAppCols < static_cast<int>(filtered_app_indices_.size())) {
            selected_app_pos_ += kAppCols;
            popup_dirty_ = true;
        }
    } else if (ks == XK_Up) {
        if (selected_palette_pos_ >= 0) {
            if (selected_palette_pos_ > 0) {
                --selected_palette_pos_;
                popup_dirty_ = true;
            }
        } else if (selected_app_pos_ - kAppCols >= 0) {
            selected_app_pos_ -= kAppCols;
            popup_dirty_ = true;
        } else if (pal_count > 0) {
            selected_app_pos_ = -1;
            selected_palette_pos_ = pal_count - 1;
            popup_dirty_ = true;
        }
    } else if (!(ev->state & (XCB_MOD_MASK_1 | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_4)) &&
               ks >= 0x20 && ks <= 0x7E) {
        if (search_query_.size() < 64) {
            search_query_.push_back(static_cast<char>(ks));
            update_filtered_apps();
            popup_dirty_ = true;
        }
    }

    if (selected_app_pos_ >= 0) {
        const int sel_row = selected_app_pos_ / kAppCols;
        if (sel_row < app_scroll_row_) app_scroll_row_ = sel_row;
        if (sel_row >= app_scroll_row_ + vis_app_rows) {
            app_scroll_row_ = sel_row - vis_app_rows + 1;
        }
    }
}

void Panel::on_key_release(const xcb_key_release_event_t* ev) {
    if (popup_kind_ == PopupKind::None || !keysyms_) return;
    const xcb_keysym_t ks = xcb_key_symbols_get_keysym(keysyms_, ev->detail, 0);
    if (ks == XK_Super_L || ks == XK_Super_R || ev->detail == super_keycode_) {
        const bool was_tap = super_tap_pending_;
        super_tap_pending_ = false;
        super_keycode_ = 0;
        if (was_tap) {
            const auto now = std::chrono::steady_clock::now();
            if (popup_kind_ == PopupKind::AppMenu &&
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_super_open_time_).count() <= 450) {
                open_popup(PopupKind::GnomeAppGrid);
            } else if (popup_kind_ == PopupKind::GnomeAppGrid) {
                if (std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - gnome_opened_time_).count() >= 120) {
                    close_popup();
                }
            } else {
                close_popup();
            }
        }
    }
}

void Panel::on_client_message(const xcb_client_message_event_t* ev) {
    if (ev->type != lunar_panel_action_atom_) return;
    const uint32_t action = ev->data.data32[0];
    switch (action) {
    case ipc::kPanelToggleAppMenu:
        if ((ev->data.data32[1] == 1 && settings_.super_opens_fullscreen_grid) ||
            is_taskbar_hidden()) {
            open_popup(popup_kind_ == PopupKind::GnomeAppGrid
                           ? PopupKind::None
                           : PopupKind::GnomeAppGrid);
        } else if (popup_kind_ == PopupKind::AppMenu) {
            close_popup();
        } else {
            if (ev->data.data32[1] == 1) {
                last_super_open_time_ = std::chrono::steady_clock::now();
            }
            open_popup(PopupKind::AppMenu);
        }
        break;
    case ipc::kPanelOpenGnomeAppGrid:
        open_popup(PopupKind::GnomeAppGrid);
        break;
    case ipc::kPanelToggleGnomeAppGrid:
        open_popup(popup_kind_ == PopupKind::GnomeAppGrid
                       ? PopupKind::None
                       : PopupKind::GnomeAppGrid);
        break;
    case ipc::kPanelToggleQuickSettings:
        open_popup(popup_kind_ == PopupKind::QuickSettings
                       ? PopupKind::None
                       : PopupKind::QuickSettings);
        break;
    case ipc::kPanelOpenContextMenu:
        open_popup(PopupKind::ContextMenu,
                   static_cast<int16_t>(ev->data.data32[1]),
                   static_cast<int16_t>(ev->data.data32[2]));
        break;
    case ipc::kPanelDismissPopups:
        close_popup();
        break;
    case ipc::kPanelOpenWallpaperPicker:
        open_popup(PopupKind::WallpaperPicker);
        break;
    case ipc::kPanelReloadWallpaper:
        wallpaper_cycle_ = is_wallpaper_cycle_enabled();
        if (wallpaper_cycle_) {
            last_cycle_time_ = std::chrono::steady_clock::now();
            std::error_code ec;
            if (!std::filesystem::exists(kCycleActiveFile, ec)) {
                advance_cycle_wallpaper();
                break;
            }
        }
        rebuild_background_strip(true);
        gnome_bg_key_.clear();
        panel_dirty_ = true;
        if (popup_kind_ == PopupKind::GnomeAppGrid) {
            ensure_gnome_backdrop();
            popup_dirty_ = true;
        }
        break;
    case ipc::kPanelToggleGeminiLive:
        if (ev->data.data32[1] == 1) {
            ensure_gemini_live_daemon_running();
            refresh_live_status(true);
            const bool active = (live_status_.status == "live" ||
                                 live_status_.status == "connecting" ||
                                 live_status_.status == "speaking");
            if (!active) {
                send_live_command("start_live");
                open_popup(PopupKind::GeminiLive);
            } else if (popup_kind_ == PopupKind::GeminiLive) {
                send_live_command("stop_live");
                close_popup();
            } else {
                open_popup(PopupKind::GeminiLive);
            }
        } else {
            if (popup_kind_ != PopupKind::GeminiLive) {
                ensure_gemini_live_daemon_running();
                open_popup(PopupKind::GeminiLive);
            } else {
                open_popup(PopupKind::None);
            }
        }
        break;
    case ipc::kPanelToggleBackgroundApps:
        open_popup(popup_kind_ == PopupKind::BackgroundApps
                       ? PopupKind::None
                       : PopupKind::BackgroundApps);
        break;
    case ipc::kPanelToggleNotifications:
        open_popup(popup_kind_ == PopupKind::NotificationCenter
                       ? PopupKind::None
                       : PopupKind::NotificationCenter);
        break;
    case ipc::kPanelOpenAppearance:
        open_popup(popup_kind_ == PopupKind::Appearance
                       ? PopupKind::None
                       : PopupKind::Appearance);
        break;
    case ipc::kPanelToggleRunDialog:
        open_popup(popup_kind_ == PopupKind::RunDialog
                       ? PopupKind::None
                       : PopupKind::RunDialog);
        break;
    case ipc::kPanelReloadSettings:
        reload_settings();
        break;
    case ipc::kPanelReloadPins:
        reload_pins();
        break;
    default:
        break;
    }
}

Panel::GnomeLayout Panel::compute_gnome_layout() const {
    GnomeLayout gl;
    const int pw = std::max<int>(640, popup_w_);
    const int ph = std::max<int>(480, popup_h_);

    gl.top_bar_h = (ph >= 860) ? 38 : 34;
    gl.search_w = std::clamp(pw * 30 / 100, 320, 480);
    gl.search_h = (ph >= 860) ? 42 : 38;
    gl.search_x = (pw - gl.search_w) / 2;
    gl.search_y = gl.top_bar_h + ((ph >= 860) ? 14 : 10);

    gl.cat_h = (ph >= 860) ? 28 : 26;
    gl.cat_y = gl.search_y + gl.search_h + ((ph >= 860) ? 14 : 10);

    gl.dock_h = (ph >= 860) ? 68 : 60;
    gl.dock_slot = (ph >= 860) ? 56 : 48;
    gl.dock_icon = (ph >= 860) ? 44 : 36;
    gl.dock_y = ph - gl.dock_h - ((ph >= 860) ? 24 : 18);
    gl.dots_y = gl.dock_y - ((ph >= 860) ? 26 : 22);

    const int n_pins = static_cast<int>(taskbar_pins_.size());
    const int n_open = static_cast<int>(collect_gnome_dock_open_tasks().size());
    const int max_dock_w = std::max(200, pw - 80);
    const int extra_div = (n_pins > 0 && n_open > 0) ? 14 : 0;
    const int desired_dock_w = (n_pins + n_open + 1) * gl.dock_slot + 36 + extra_div;
    gl.dock_w = std::min(max_dock_w, std::max(gl.dock_slot + 40, desired_dock_w));
    gl.dock_x = (pw - gl.dock_w) / 2;

    if (pw >= 1560) gl.cols = 6;
    else if (pw >= 1060) gl.cols = 5;
    else gl.cols = 4;

    gl.rows = (ph >= 880) ? 4 : 3;
    gl.per_page = gl.cols * gl.rows;

    const int grid_top_bound = gl.cat_y + gl.cat_h + 14;
    const int grid_bot_bound = gl.dots_y - 12;
    const int avail_h = std::max(240, grid_bot_bound - grid_top_bound);
    const int avail_w = std::max(400, pw - 160);

    gl.cell_w = std::clamp(avail_w / gl.cols, 128, 176);
    gl.cell_h = std::clamp(avail_h / gl.rows, 110, 152);
    gl.grid_w = gl.cols * gl.cell_w;
    gl.grid_h = gl.rows * gl.cell_h;
    gl.grid_x = (pw - gl.grid_w) / 2;
    gl.grid_y = grid_top_bound + std::max(0, (avail_h - gl.grid_h) / 2);
    gl.icon_sz = (gl.cell_h >= 148 && pw >= 1500) ? 64 : ((gl.cell_h >= 132) ? 52 : 44);
    return gl;
}

void Panel::ensure_gnome_backdrop() {
    if (popup_w_ == 0 || popup_h_ == 0) return;
    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    active_live_wp_ = read_active_live_wallpaper();

    if (active_live_wp_.active) {
        if (popup_depth_ == 32 && compositor_active_) {
            gnome_live_glass_active_ = true;
            const std::string key = "live-glass|" + active_live_wp_.id + "|" +
                                    std::to_string(popup_w_) + "x" + std::to_string(popup_h_);
            if (gnome_bg_key_ == key && !gnome_bg_cache_.pixels.empty()) {
                return;
            }
            gnome_bg_cache_.width = 1;
            gnome_bg_cache_.height = 1;
            gnome_bg_cache_.pixels.assign(1, 0x080c16u);
            gnome_bg_key_ = key;
            return;
        }
        gnome_live_glass_active_ = false;
        const std::string wp_src = !active_live_wp_.thumbnail.empty()
            ? active_live_wp_.thumbnail
            : resolve_wallpaper_path();
        const std::string key = "live-thumb|" + wp_src + "|" +
                                std::to_string(popup_w_) + "x" + std::to_string(popup_h_);
        if (gnome_bg_key_ == key && !gnome_bg_cache_.pixels.empty()) {
            return;
        }
        gnome_bg_cache_ = make_blurred_backdrop_small(wp_src, popup_w_, popup_h_, 0x0b101b, 0.68f);
        gnome_bg_key_ = key;
        return;
    }

    gnome_live_glass_active_ = false;
    const std::string wp_path = resolve_wallpaper_path();
    const std::string key = wp_path + "|" + std::to_string(popup_w_) + "x" + std::to_string(popup_h_);
    if (gnome_bg_key_ == key && !gnome_bg_cache_.pixels.empty()) {
        return;
    }
    gnome_bg_cache_ = make_blurred_backdrop_small(wp_path, popup_w_, popup_h_, 0x0b101b, 0.72f);
    gnome_bg_key_ = key;
}

void Panel::set_gnome_page(int next_page) {
    const GnomeLayout gl = compute_gnome_layout();
    const int total_pages = std::max(1, static_cast<int>(
        (filtered_app_indices_.size() + gl.per_page - 1) / gl.per_page));
    const int clamped = std::clamp(next_page, 0, total_pages - 1);
    if (clamped == gnome_page_) return;
    const int dir = (clamped > gnome_page_) ? 1 : -1;
    gnome_prev_page_ = gnome_page_;
    gnome_page_ = clamped;
    gnome_page_anim_offset_ = static_cast<float>(dir * (gl.grid_w + 80));
    popup_dirty_ = true;
}

bool Panel::has_active_popup_animation() const noexcept {
    if (popup_kind_ == PopupKind::NotificationCenter) {
        return notify_slide_anim_;
    }
    if (popup_kind_ != PopupKind::GnomeAppGrid) return false;
    return gnome_opening_anim_ || std::fabs(gnome_page_anim_offset_) > 0.5f;
}

bool Panel::step_popup_animations(float dt) {
    if (popup_kind_ == PopupKind::NotificationCenter && notify_slide_anim_) {
        const float elapsed = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - notify_slide_start_).count();
        const float t = std::clamp(elapsed / 0.15f, 0.0f, 1.0f);
        const float ease = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
        const int16_t cur_x = static_cast<int16_t>(
            notify_target_x_ + static_cast<int>(std::lround((1.0f - ease) * 64.0f)));
        const uint32_t xy[] = {
            static_cast<uint32_t>(static_cast<int32_t>(cur_x)),
            static_cast<uint32_t>(static_cast<int32_t>(notify_target_y_))
        };
        xcb_configure_window(conn_, popup_win_, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, xy);
        if (compositor_active_) {
            set_window_opacity(conn_, net_wm_opacity_atom_, popup_win_, 0.35f + 0.65f * ease);
        }
        xcb_flush(conn_);
        if (t >= 1.0f) {
            notify_slide_anim_ = false;
            if (compositor_active_) {
                set_window_opacity(conn_, net_wm_opacity_atom_, popup_win_, 1.0f);
            }
            xcb_flush(conn_);
        }
        return false;
    }
    if (popup_kind_ != PopupKind::GnomeAppGrid) return false;
    bool changed = false;
    if (gnome_opening_anim_) {
        const float elapsed = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - gnome_open_anim_start_).count();
        const float t = std::clamp(elapsed / 0.16f, 0.0f, 1.0f);
        gnome_open_progress_ = t;
        if (compositor_active_) {
            const float ease = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
            set_window_opacity(conn_, net_wm_opacity_atom_, popup_win_, 0.35f + 0.65f * ease);
        }
        if (t >= 1.0f) {
            gnome_opening_anim_ = false;
            gnome_open_progress_ = 1.0f;
            if (compositor_active_) {
                set_window_opacity(conn_, net_wm_opacity_atom_, popup_win_, 1.0f);
            }
            changed = true;
        } else if (!compositor_active_) {
            changed = true;
        } else {
            xcb_flush(conn_);
        }
    }
    if (std::fabs(gnome_page_anim_offset_) > 0.5f) {
        gnome_page_anim_offset_ *= std::exp(-18.0f * dt);
        if (std::fabs(gnome_page_anim_offset_) <= 1.0f) {
            gnome_page_anim_offset_ = 0.0f;
        }
        changed = true;
    }
    return changed;
}

int Panel::compute_popup_hover_id(int16_t x, int16_t y) const {
    if (popup_kind_ == PopupKind::None || x < 0 || y < 0 || x >= popup_w_ || y >= popup_h_) {
        return -1;
    }
    if (popup_kind_ == PopupKind::AppMenu) {
        if (y >= kSearchBoxY && y <= kSearchBoxY + kSearchBoxH) {
            if (x >= popup_w_ - kAppPadX - 30 && x <= popup_w_ - kAppPadX) return 100;
            const int search_w = popup_w_ - 2 * kAppPadX - 36;
            if (!search_query_.empty() &&
                x >= kAppPadX + search_w - 30 && x <= kAppPadX + search_w) {
                return 401;
            }
        }
        if (y >= kCatRowY && y <= kCatRowY + kCatRowH) {
            const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
            int cx = kAppPadX;
            for (size_t i = 0; i < kCategories.size(); ++i) {
                const int chip_w = f_bold.measure_text(kCategories[i], 11) + 18;
                if (cx + chip_w > popup_w_ - kAppPadX) break;
                if (x >= cx && x <= cx + chip_w) {
                    return 200 + static_cast<int>(i);
                }
                cx += chip_w + 6;
            }
            return 0;
        }
        const int pal_count = std::min<int>(static_cast<int>(palette_items_.size()), kMaxPaletteItems);
        if (pal_count > 0 && x >= kAppPadX && x <= popup_w_ - kAppPadX &&
            y >= kGridTopY && y < kGridTopY + pal_count * kPaletteRowH) {
            return 500 + (y - kGridTopY) / kPaletteRowH;
        }
        const int pal_section_h = (pal_count > 0) ? (pal_count * kPaletteRowH + 10) : 0;
        const int grid_top_y = kGridTopY + pal_section_h;
        const int vis_app_rows = std::max(1, (static_cast<int>(popup_h_) - 38 - grid_top_y) / kCellH);
        if (y >= grid_top_y && y < grid_top_y + vis_app_rows * kCellH &&
            x >= kAppPadX && x < kAppPadX + kAppCols * kCellW) {
            return 300 + ((y - grid_top_y) / kCellH) * kAppCols + ((x - kAppPadX) / kCellW);
        }
        if (y >= popup_h_ - 28 && x >= popup_w_ - kAppPadX - 104) {
            return 400;
        }
        if (y >= popup_h_ - 28 && x >= popup_w_ - kAppPadX - 194 && x < popup_w_ - kAppPadX - 110) {
            return 402;
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::GnomeAppGrid) {
        const GnomeLayout gl = compute_gnome_layout();
        if (y <= gl.top_bar_h && x >= popup_w_ - 42) return 10;
        if (y <= gl.top_bar_h && x >= popup_w_ - 154 && x <= popup_w_ - 46) return 12;
        if (y >= gl.search_y && y <= gl.search_y + gl.search_h &&
            x >= gl.search_x + gl.search_w - 38 && x <= gl.search_x + gl.search_w) {
            return 11;
        }
        if (y >= gl.cat_y && y <= gl.cat_y + gl.cat_h) {
            const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
            int total_cw = 0;
            for (size_t i = 0; i < kCategories.size(); ++i) {
                total_cw += f_bold.measure_text(kCategories[i], 11) + 20 + (i + 1 < kCategories.size() ? 8 : 0);
            }
            int cx = (static_cast<int>(popup_w_) - total_cw) / 2;
            for (size_t i = 0; i < kCategories.size(); ++i) {
                const int cw = f_bold.measure_text(kCategories[i], 11) + 20;
                if (x >= cx && x <= cx + cw) {
                    return 100 + static_cast<int>(i);
                }
                cx += cw + 8;
            }
            return 0;
        }
        if (x >= gl.grid_x && x < gl.grid_x + gl.grid_w &&
            y >= gl.grid_y && y < gl.grid_y + gl.grid_h) {
            return 1000 + ((y - gl.grid_y) / gl.cell_h) * gl.cols + ((x - gl.grid_x) / gl.cell_w);
        }
        if (y >= gl.grid_y + gl.grid_h / 2 - 28 && y <= gl.grid_y + gl.grid_h / 2 + 28) {
            if (x >= gl.grid_x - 62 && x < gl.grid_x) return 20;
            if (x > gl.grid_x + gl.grid_w && x <= gl.grid_x + gl.grid_w + 62) return 21;
        }
        if (y >= gl.dock_y && y <= gl.dock_y + gl.dock_h &&
            x >= gl.dock_x && x <= gl.dock_x + gl.dock_w) {
            const auto open_tasks = collect_gnome_dock_open_tasks();
            const int n_pins = static_cast<int>(taskbar_pins_.size());
            const int n_open = static_cast<int>(open_tasks.size());
            const int max_total = std::max(0, (gl.dock_w - 36 - gl.dock_slot) / std::max(1, gl.dock_slot));
            const int vis_pins = std::min(n_pins, max_total);
            const int vis_open = std::min(n_open, std::max(0, max_total - vis_pins));
            const int extra_div = (vis_pins > 0 && vis_open > 0) ? 14 : 0;
            const int content_w = (vis_pins + vis_open) * gl.dock_slot + extra_div + 14 + gl.dock_slot;
            int ix = gl.dock_x + (gl.dock_w - content_w) / 2;
            for (int i = 0; i < vis_pins; ++i) {
                if (x >= ix && x < ix + gl.dock_slot) return 500 + i;
                ix += gl.dock_slot;
            }
            if (vis_pins > 0 && vis_open > 0) ix += 14;
            for (int i = 0; i < vis_open; ++i) {
                if (x >= ix && x < ix + gl.dock_slot) return 600 + i;
                ix += gl.dock_slot;
            }
            ix += 14;
            if (x >= ix && x <= ix + gl.dock_slot) return 700;
            return 0;
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::QuickSettings) {
        if (y >= 12 && y <= 44 && x >= popup_w_ - 46) return 10;
        if (y >= 12 && y <= 44 && x >= popup_w_ - 82 && x < popup_w_ - 48) return 11;
        if (y >= kTileY1 && y <= kTileY3 + kTileH) {
            const int row = (y - kTileY1) / 60;
            const int local_y = (y - kTileY1) % 60;
            if (row >= 0 && row < 3 && local_y <= kTileH) {
                if (x >= kTileX1 && x <= kTileX1 + kTileW) {
                    return 20 + row * 2;
                }
                if (x >= kTileX2 && x <= kTileX2 + kTileW) {
                    return 20 + row * 2 + 1;
                }
            }
        }
        if (y >= kMediaCardY && y <= kMediaCardY + kMediaCardH) {
            if (x >= popup_w_ - 114 && x < popup_w_ - 82) return 30;
            if (x >= popup_w_ - 82 && x < popup_w_ - 48) return 31;
            if (x >= popup_w_ - 48 && x <= popup_w_ - 16) return 32;
        }
        const int vis_streams = std::min<int>(static_cast<int>(app_audio_streams_.size()), kMaxMixerStreams);
        if (vis_streams > 0 && y >= kMixerRowStartY && y < kMixerRowStartY + vis_streams * kMixerRowH) {
            const int row = (y - kMixerRowStartY) / kMixerRowH;
            if (x >= kMixerMuteX && x <= kMixerMuteX + kMixerMuteW) return 100 + row * 2;
            if (x >= kMixerSliderX - 4 && x <= kMixerSliderX + kMixerSliderW + 4) return 101 + row * 2;
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::PowerMenu) {
        if (x >= popup_w_ - 36 && y <= 36) return 10;
        if (y >= kPowerRowY && y < kPowerRowY + 5 * kPowerRowH) {
            return 20 + (y - kPowerRowY) / kPowerRowH;
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::SystemTray) {
        if (x >= 12 && y >= 44 && !tray_items_.empty()) {
            const int cols = std::min<int>(4, std::max<int>(1, static_cast<int>(tray_items_.size())));
            const int max_rows = std::max(1, (static_cast<int>(popup_h_) - 44) / 64);
            const int col = (x - 12) / 68;
            const int row = (y - 44) / 64;
            const int local_x = (x - 12) % 68;
            const int local_y = (y - 44) % 64;
            if (col >= 0 && col < cols && row >= 0 && row < max_rows &&
                local_x < 62 && local_y < 58) {
                const int idx = row * cols + col;
                if (idx >= 0 && static_cast<size_t>(idx) < tray_items_.size()) {
                    return 20 + idx;
                }
            }
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::Appearance) {
        if (x >= popup_w_ - 36 && y <= 36) return 10;
        if (y >= 56 && y < 344) {
            const int card_w = (static_cast<int>(popup_w_) - 60) / 3;
            const int row = (y >= 204) ? 1 : 0;
            const int col = std::clamp((x - 18) / std::max(1, card_w + 12), 0, 2);
            return 100 + row * 3 + col;
        }
        if (y >= 358 && y <= 394) {
            const int btn_w = std::max(80, (static_cast<int>(popup_w_) - 72) / 4);
            return 200 + std::clamp((x - 18) / std::max(1, btn_w + 12), 0, 3);
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::ContextMenu) {
        if (y < 6) return 0;
        const int idx = (y - 6) / kCtxRowH;
        if (idx >= 0 && static_cast<size_t>(idx) < ctx_items_.size()) {
            return 10 + idx;
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::WallpaperPicker) {
        if (y >= 14 && y <= 44 && x >= popup_w_ - kAppPadX - 28) return 10;
        if (y >= kWpGridY && x >= kAppPadX && x < kAppPadX + kWpCols * kWpCellW) {
            return 100 + ((y - kWpGridY) / kWpCellH) * kWpCols + ((x - kAppPadX) / kWpCellW);
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::BackgroundApps) {
        if (y >= 10 && y <= 34 && x >= popup_w_ - 34 && x <= popup_w_ - 10) return 10;
        if (y >= 11 && y <= 33 && x >= popup_w_ - 126 && x <= popup_w_ - 42) return 11;
        if (y >= 52) {
            const int max_vis = std::max(1, (static_cast<int>(popup_h_) - 68) / 48);
            const int vis = (y - 52) / 48;
            const int local_y = (y - 52) % 48;
            if (vis >= 0 && vis < max_vis && local_y <= 42) {
                const int idx = bg_scroll_offset_ + vis;
                if (idx >= 0 && static_cast<size_t>(idx) < bg_apps_.size()) {
                    if (x >= popup_w_ - 72 && x <= popup_w_ - 18 && local_y >= 9 && local_y <= 33) {
                        return 200 + vis;
                    }
                    return 100 + vis;
                }
            }
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::NotificationCenter) {
        if (y >= 12 && y <= 36 && x >= popup_w_ - 36 && x <= popup_w_ - 12) return 10; // Close X
        if (y >= 48 && y <= 74 && x >= 14 && x <= 186) return 11; // DND toggle
        if (!notify_state_.notifications.empty() &&
            y >= 48 && y <= 74 && x >= popup_w_ - 96 && x <= popup_w_ - 14) return 12; // Clear All
        for (size_t i = 0; i < notif_card_hits_.size(); ++i) {
            const auto& c = notif_card_hits_[i];
            if (y >= c.y && y <= c.y + c.h) {
                if (x >= c.dismiss_x && x <= c.dismiss_x + c.dismiss_w &&
                    y >= c.dismiss_y && y <= c.dismiss_y + c.dismiss_h) {
                    return 200 + static_cast<int>(i);
                }
                for (size_t a = 0; a < c.actions.size(); ++a) {
                    const auto& ar = c.actions[a];
                    if (x >= ar.x && x <= ar.x + ar.w && y >= ar.y && y <= ar.y + ar.h) {
                        return 400 + static_cast<int>(i) * 8 + static_cast<int>(a);
                    }
                }
                return 100 + static_cast<int>(i);
            }
        }
        return 0;
    }
    if (popup_kind_ == PopupKind::RunHelp) {
        if (x >= popup_w_ - 38 && y <= 38) return 10;
        if (x >= popup_w_ - 116 && x <= popup_w_ - 46 && y >= 12 && y <= 36) return 11;
        if (y >= kRunHelpListY) return 20 + (y - kRunHelpListY) / kRunHelpRowH;
        return 0;
    }
    if (popup_kind_ == PopupKind::RunDialog) {
        if (x >= popup_w_ - 38 && y <= 38) return 10;
        if (x >= 210 && x <= 274 && y >= 13 && y <= 35) return 12;
        if (!run_query_.empty() && y >= 46 && y <= 86 && x >= popup_w_ - 52 && x <= popup_w_ - 18) return 11;
        if (y >= kRunListY) return 20 + (y - kRunListY) / kRunRowH;
        return 0;
    }
    return 0;
}

void Panel::open_popup(PopupKind kind, int16_t anchor_x, int16_t anchor_y) {
    if (kind == PopupKind::None) {
        close_popup();
        return;
    }

    // Unmap before resizing/renaming when switching directly between popups to
    // prevent picom v10 GLX win_bind_mask assertions on mapped resize transitions.
    if (popup_kind_ != PopupKind::None && conn_ && popup_win_ != XCB_WINDOW_NONE) {
        xcb_unmap_window(conn_, popup_win_);
        xcb_flush(conn_);
    }

    compositor_active_ = is_compositor_active(conn_, screen_idx_);
    popup_kind_ = kind;
    popup_hover_x_ = -1;
    popup_hover_y_ = -1;
    last_popup_hover_id_ = -1;
    dragging_volume_ = false;
    pending_drag_volume_ = -1;
    dragging_app_stream_idx_ = -1;
    pending_drag_app_vol_ = -1;
    gnome_opening_anim_ = false;
    gnome_open_progress_ = 1.0f;
    gnome_page_anim_offset_ = 0.0f;

    const bool is_bottom = is_bottom_bar();
    const int mon_w = std::max<int>(360, primary_mon_rect_.width);
    const int gap_y = is_floating_dock() ? 8 : 6;
    int16_t px = static_cast<int16_t>(primary_mon_rect_.x + 10);
    int16_t py = static_cast<int16_t>(panel_y_ + height_ + 6);

    if (kind == PopupKind::AppMenu) {
        popup_w_ = std::min<uint16_t>(kAppMenuW, static_cast<uint16_t>(std::max<int>(320, mon_w - 20)));
        popup_h_ = std::min<uint16_t>(kAppMenuH, static_cast<uint16_t>(std::max<int>(240, screen_height_ - height_ - 24)));
        px = is_taskbar_style()
                 ? static_cast<int16_t>(primary_mon_rect_.x + std::max<int>(10, (mon_w - popup_w_) / 2))
                 : static_cast<int16_t>(primary_mon_rect_.x + 10);
        py = is_bottom
                 ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                 : static_cast<int16_t>(panel_y_ + height_ + gap_y);
        search_query_.clear();
        active_category_ = "All";
        desktop_icons_ = load_desktop_icons(app_registry_);
        taskbar_pins_ = load_taskbar_pins(app_registry_);
        update_filtered_apps();
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::GnomeAppGrid) {
        popup_w_ = std::max<uint16_t>(320, primary_mon_rect_.width);
        popup_h_ = std::max<uint16_t>(240, primary_mon_rect_.height);
        px = primary_mon_rect_.x;
        py = primary_mon_rect_.y;
        search_query_.clear();
        active_category_ = "All";
        desktop_icons_ = load_desktop_icons(app_registry_);
        taskbar_pins_ = load_taskbar_pins(app_registry_);
        update_filtered_apps();
        ensure_gnome_backdrop();
        gnome_opened_time_ = std::chrono::steady_clock::now();
        gnome_opening_anim_ = true;
        gnome_open_progress_ = 0.0f;
        gnome_open_anim_start_ = gnome_opened_time_;
        gnome_page_ = 0;
        gnome_prev_page_ = 0;
        gnome_page_anim_offset_ = 0.0f;
        set_popup_wm_name("lunar-app-overview");
    } else if (kind == PopupKind::QuickSettings) {
        popup_w_ = kQuickW;
        const int vis_streams = std::min<int>(static_cast<int>(app_audio_streams_.size()), kMaxMixerStreams);
        const int extra_mixer_h = (vis_streams > 0) ? (26 + vis_streams * kMixerRowH + 8) : 0;
        const int max_qs_h = std::max<int>(kQuickH, static_cast<int>(screen_height_) - static_cast<int>(height_) - 20);
        popup_h_ = static_cast<uint16_t>(std::min<int>(kQuickH + extra_mixer_h, max_qs_h));
        px = static_cast<int16_t>(panel_x_ + std::max<int>(8, static_cast<int>(width_) - popup_w_ - 10));
        py = is_bottom
                 ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                 : static_cast<int16_t>(panel_y_ + height_ + gap_y);
        last_qs_mixer_refresh_ = std::chrono::steady_clock::now();
        refresh_quick_status();
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::ContextMenu) {
        build_context_menu_items();
        popup_w_ = kCtxW;
        popup_h_ = static_cast<uint16_t>(12 + ctx_items_.size() * kCtxRowH);
        const Rect mon = monitor_for_point(query_monitors(conn_, screen_), anchor_x, anchor_y);
        const int min_x = mon.x + 4;
        const int max_x = std::max<int>(min_x, mon.x + static_cast<int>(mon.width) - popup_w_ - 8);
        const int min_y = is_bottom ? (mon.y + 4) : (mon.y + height_ + 4);
        const int max_y = std::max<int>(min_y, mon.y + static_cast<int>(mon.height) - (is_bottom ? height_ + 14 : 8) - popup_h_);
        const bool flip_above =
            (is_bottom && !ctx_desktop_hint_.valid && anchor_y >= panel_y_ - 12) ||
            (static_cast<int>(anchor_y) + static_cast<int>(popup_h_) > mon.y + static_cast<int>(mon.height) - 10);
        const int eff_y = flip_above
                              ? (static_cast<int>(anchor_y) - static_cast<int>(popup_h_) - 4)
                              : static_cast<int>(anchor_y);
        px = static_cast<int16_t>(std::clamp<int>(anchor_x, min_x, max_x));
        py = static_cast<int16_t>(std::clamp<int>(eff_y, min_y, max_y));
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::WallpaperPicker) {
        popup_w_ = std::min<uint16_t>(kAppMenuW, static_cast<uint16_t>(std::max<int>(360, mon_w - 20)));
        popup_h_ = std::min<uint16_t>(kAppMenuH, static_cast<uint16_t>(std::max<int>(260, screen_height_ - height_ - 28)));
        px = static_cast<int16_t>(primary_mon_rect_.x + std::max<int>(10, (mon_w - popup_w_) / 2));
        py = is_bottom
                 ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                 : static_cast<int16_t>(panel_y_ + height_ + 10);
        active_live_wp_ = read_active_live_wallpaper();
        wallpapers_ = collect_wallpapers();
        update_filtered_wallpapers();
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::GeminiLive) {
        ensure_gemini_live_daemon_running();
        refresh_live_status(true);
        popup_w_ = 380;
        popup_h_ = 328;
        px = static_cast<int16_t>(panel_x_ + std::max<int>(10, static_cast<int>(width_) - popup_w_ - 12));
        py = is_bottom
                 ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                 : static_cast<int16_t>(panel_y_ + height_ + 8);
        editing_api_key_ = false;
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::BackgroundApps) {
        refresh_background_apps();
        bg_scroll_offset_ = 0;
        popup_w_ = 392;
        const int max_h = std::max(220, std::min(436, static_cast<int>(screen_height_) - static_cast<int>(height_) - 28));
        const int desired_h = 82 + std::max(1, static_cast<int>(bg_apps_.size())) * 48;
        popup_h_ = static_cast<uint16_t>(std::clamp(desired_h, 190, max_h));
        px = static_cast<int16_t>(panel_x_ + std::max<int>(10, static_cast<int>(width_) - popup_w_ - 12));
        py = is_bottom
                 ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                 : static_cast<int16_t>(panel_y_ + height_ + gap_y);
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::NotificationCenter) {
        if (notify_fd_ < 0) connect_notify_daemon();
        notify_scroll_offset_ = 0;
        popup_w_ = 396;
        const int avail_h = static_cast<int>(screen_height_) - static_cast<int>(height_) - 20;
        popup_h_ = static_cast<uint16_t>(std::clamp(avail_h, 300, 760));
        notify_target_x_ = static_cast<int16_t>(
            primary_mon_rect_.x + std::max<int>(10, static_cast<int>(primary_mon_rect_.width) - popup_w_ - 10));
        notify_target_y_ = is_bottom
                               ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                               : static_cast<int16_t>(panel_y_ + height_ + gap_y);
        px = static_cast<int16_t>(notify_target_x_ + 64);
        py = notify_target_y_;
        notify_slide_anim_ = true;
        notify_slide_start_ = std::chrono::steady_clock::now();
        if (notify_state_.unread_count > 0) {
            send_notify_command("{\"cmd\":\"mark_read\"}");
        }
        set_popup_wm_name("lunar-notification-center");
    } else if (kind == PopupKind::Appearance) {
        popup_w_ = std::min<uint16_t>(680, static_cast<uint16_t>(std::max<int>(360, mon_w - 20)));
        popup_h_ = std::min<uint16_t>(412, static_cast<uint16_t>(std::max<int>(320, screen_height_ - height_ - 28)));
        px = static_cast<int16_t>(primary_mon_rect_.x + std::max<int>(10, (mon_w - popup_w_) / 2));
        py = is_bottom
                 ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                 : static_cast<int16_t>(panel_y_ + height_ + 10);
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::RunDialog) {
        popup_w_ = std::min<uint16_t>(kRunDialogW, static_cast<uint16_t>(std::max<int>(360, mon_w - 20)));
        popup_h_ = std::min<uint16_t>(kRunDialogH, static_cast<uint16_t>(std::max<int>(260, screen_height_ - height_ - 32)));
        px = static_cast<int16_t>(primary_mon_rect_.x + std::max<int>(10, (mon_w - popup_w_) / 2));
        py = static_cast<int16_t>(primary_mon_rect_.y +
                                  std::max<int>(is_bottom ? 48 : height_ + 36,
                                                static_cast<int>(screen_height_) / 4 - popup_h_ / 4));
        run_query_.clear();
        update_run_suggestions();
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::RunHelp) {
        popup_w_ = std::min<uint16_t>(kRunHelpW, static_cast<uint16_t>(std::max<int>(420, mon_w - 24)));
        popup_h_ = std::min<uint16_t>(kRunHelpH, static_cast<uint16_t>(std::max<int>(300, screen_height_ - height_ - 32)));
        px = static_cast<int16_t>(primary_mon_rect_.x + std::max<int>(10, (mon_w - popup_w_) / 2));
        py = static_cast<int16_t>(primary_mon_rect_.y + std::max<int>(is_bottom ? 24 : height_ + 20,
                                                                      (static_cast<int>(screen_height_) - popup_h_) / 2));
        run_help_scroll_ = 0;
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::PowerMenu) {
        popup_w_ = kPowerMenuW;
        popup_h_ = kPowerMenuH;
        px = static_cast<int16_t>(primary_mon_rect_.x + std::max<int>(10, (mon_w - popup_w_) / 2));
        py = static_cast<int16_t>(primary_mon_rect_.y + std::max<int>(is_bottom ? 24 : height_ + 20,
                                                                      (static_cast<int>(screen_height_) - popup_h_) / 2));
        set_popup_wm_name("lunar-popup");
    } else if (kind == PopupKind::SystemTray) {
        const int n = static_cast<int>(tray_items_.size());
        const int cols = std::clamp(n, 1, 4);
        const int rows = n > 0 ? ((n + cols - 1) / cols) : 0;
        const int max_tray_h = std::max(160, static_cast<int>(primary_mon_rect_.height) - 96);
        popup_w_ = static_cast<uint16_t>(n > 0 ? std::max(180, 24 + cols * 68) : 210);
        popup_h_ = static_cast<uint16_t>(n > 0 ? std::min<int>(54 + rows * 64, max_tray_h) : 84);
        const int min_x = primary_mon_rect_.x + 8;
        const int max_x = std::max(min_x, primary_mon_rect_.x + mon_w - static_cast<int>(popup_w_) - 8);
        const int desired_x = (anchor_x > 0) ? (static_cast<int>(anchor_x) - static_cast<int>(popup_w_) / 2) : max_x;
        px = static_cast<int16_t>(std::clamp(desired_x, min_x, max_x));
        py = is_bottom
                 ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                 : static_cast<int16_t>(panel_y_ + height_ + gap_y);
        set_popup_wm_name("lunar-popup");
    }

    if (popup_backbuf_ == XCB_PIXMAP_NONE || popup_backbuf_w_ != popup_w_ || popup_backbuf_h_ != popup_h_) {
        if (popup_backbuf_ != XCB_PIXMAP_NONE) {
            xcb_free_pixmap(conn_, popup_backbuf_);
        }
        popup_backbuf_ = xcb_generate_id(conn_);
        xcb_create_pixmap(conn_, popup_depth_, popup_backbuf_, popup_win_, popup_w_, popup_h_);
        popup_backbuf_w_ = popup_w_;
        popup_backbuf_h_ = popup_h_;
    }
    popup_canvas_.width = popup_w_;
    popup_canvas_.height = popup_h_;
    popup_canvas_.pixels.assign(static_cast<size_t>(popup_w_) * popup_h_, 0x161a22);
    if (lunar_popup_win_atom_ != XCB_ATOM_NONE) {
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, screen_->root,
                            lunar_popup_win_atom_, XCB_ATOM_WINDOW, 32, 1, &popup_win_);
    }
    if (lunar_popup_open_atom_ != XCB_ATOM_NONE) {
        const uint32_t mode = (kind == PopupKind::GnomeAppGrid) ? 2u : 1u;
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, screen_->root,
                            lunar_popup_open_atom_, XCB_ATOM_CARDINAL, 32, 1, &mode);
    }

    if (kind == PopupKind::GnomeAppGrid && compositor_active_ && panel_mapped_ && !is_taskbar_hidden()) {
        if (!panel_hidden_for_grid_ && win_ != XCB_WINDOW_NONE) {
            set_window_opacity(conn_, net_wm_opacity_atom_, win_, 0.0f);
            panel_hidden_for_grid_ = true;
        }
    } else if (panel_hidden_for_grid_) {
        if (win_ != XCB_WINDOW_NONE && panel_mapped_ && !is_taskbar_hidden()) {
            set_window_opacity(conn_, net_wm_opacity_atom_, win_, 1.0f);
        }
        panel_hidden_for_grid_ = false;
    }

    if (compositor_active_) {
        set_window_opacity(conn_, net_wm_opacity_atom_, popup_win_,
                           kind == PopupKind::GnomeAppGrid ? 0.30f : 1.0f);
    } else {
        set_window_opacity(conn_, net_wm_opacity_atom_, popup_win_, 1.0f);
    }

    const uint32_t vals[] = {
        static_cast<uint32_t>(static_cast<int32_t>(px)),
        static_cast<uint32_t>(static_cast<int32_t>(py)),
        popup_w_,
        popup_h_,
        XCB_STACK_MODE_ABOVE
    };
    xcb_configure_window(conn_, popup_win_,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                             XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
                             XCB_CONFIG_WINDOW_STACK_MODE,
                         vals);
    if (compositor_active_ || kind == PopupKind::GnomeAppGrid) {
        if (popup_has_xshape_) {
            apply_rounded_shape(conn_, popup_win_, popup_w_, popup_h_, 0, 0);
            popup_has_xshape_ = false;
        }
    } else {
        apply_rounded_shape(conn_, popup_win_, popup_w_, popup_h_, 12, 0);
        popup_has_xshape_ = true;
    }

    xcb_map_window(conn_, popup_win_);
    redraw_popup();

    xcb_grab_pointer(conn_, 1, popup_win_,
                     XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                         XCB_EVENT_MASK_POINTER_MOTION,
                     XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                     XCB_WINDOW_NONE, XCB_CURSOR_NONE, XCB_CURRENT_TIME);
    popup_kb_grabbed_ = acquire_popup_keyboard_grab();
    xcb_flush(conn_);
}

namespace {
void sync_panel_user_kbd_focus(xcb_connection_t* conn, xcb_window_t root, xcb_window_t target) {
    if (!conn || root == XCB_WINDOW_NONE || target == XCB_WINDOW_NONE) return;
    static xcb_atom_t user_kbd_atom = XCB_ATOM_NONE;
    if (user_kbd_atom == XCB_ATOM_NONE) {
        auto ck = xcb_intern_atom(conn, 0, 15, "_LUNAR_USER_KBD");
        UniqueMalloc<xcb_intern_atom_reply_t> rep(xcb_intern_atom_reply(conn, ck, nullptr));
        if (rep) user_kbd_atom = rep->atom;
    }
    if (user_kbd_atom == XCB_ATOM_NONE) return;
    auto ck = xcb_get_property(conn, 0, root, user_kbd_atom, XCB_ATOM_CARDINAL, 0, 1);
    UniqueMalloc<xcb_get_property_reply_t> rep(xcb_get_property_reply(conn, ck, nullptr));
    if (!rep || rep->format != 32 || xcb_get_property_value_length(rep.get()) < 4) return;
    const uint32_t kbd_id = *reinterpret_cast<const uint32_t*>(xcb_get_property_value(rep.get()));
    if (kbd_id <= 3 || kbd_id > 0xFFFFu) return;

    using XiSetFocusFn = xcb_void_cookie_t (*)(xcb_connection_t*, xcb_window_t, xcb_timestamp_t, uint16_t);
    static void* xi_h = dlopen("libxcb-xinput.so.0", RTLD_LAZY | RTLD_LOCAL);
    static auto fn_set_focus = xi_h ? reinterpret_cast<XiSetFocusFn>(dlsym(xi_h, "xcb_input_xi_set_focus")) : nullptr;
    if (fn_set_focus) {
        fn_set_focus(conn, target, XCB_CURRENT_TIME, static_cast<uint16_t>(kbd_id));
    }
}
} // namespace

bool Panel::acquire_popup_keyboard_grab() {
    if (!conn_ || popup_win_ == XCB_WINDOW_NONE || popup_kind_ == PopupKind::None) {
        return false;
    }
    if (screen_) {
        sync_panel_user_kbd_focus(conn_, screen_->root, popup_win_);
    }
    auto cookie = xcb_grab_keyboard(conn_, 0, popup_win_, XCB_CURRENT_TIME,
                                    XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
    UniqueMalloc<xcb_grab_keyboard_reply_t> reply(
        xcb_grab_keyboard_reply(conn_, cookie, nullptr));
    return reply && reply->status == XCB_GRAB_STATUS_SUCCESS;
}

void Panel::close_popup() {
    if (popup_kind_ == PopupKind::None) return;
    const PopupKind prev_kind = popup_kind_;
    const bool was_ctx = (prev_kind == PopupKind::ContextMenu);
    popup_kind_ = PopupKind::None;
    dragging_volume_ = false;
    pending_drag_volume_ = -1;
    dragging_app_stream_idx_ = -1;
    pending_drag_app_vol_ = -1;
    popup_kb_grabbed_ = false;
    gnome_opening_anim_ = false;
    notify_slide_anim_ = false;
    gnome_page_anim_offset_ = 0.0f;
    last_popup_hover_id_ = -1;
    if (was_ctx) {
        taskbar_ctx_target_ = TaskbarCtxTarget{};
    }
    if (conn_ && popup_win_ != XCB_WINDOW_NONE) {
        if (lunar_popup_open_atom_ != XCB_ATOM_NONE && screen_) {
            const uint32_t zero = 0;
            xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, screen_->root,
                                lunar_popup_open_atom_, XCB_ATOM_CARDINAL, 32, 1, &zero);
        }
        if (lunar_popup_win_atom_ != XCB_ATOM_NONE && screen_) {
            xcb_delete_property(conn_, screen_->root, lunar_popup_win_atom_);
        }
        if (panel_hidden_for_grid_) {
            if (win_ != XCB_WINDOW_NONE) {
                set_window_opacity(conn_, net_wm_opacity_atom_, win_, 1.0f);
            }
            panel_hidden_for_grid_ = false;
        }
        set_window_opacity(conn_, net_wm_opacity_atom_, popup_win_, 1.0f);
        if (!task_drag_active_ && task_drag_kind_ == TaskDragKind::None) {
            xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
        }
        xcb_ungrab_keyboard(conn_, XCB_CURRENT_TIME);
        if (screen_) {
            const xcb_window_t restore =
                (active_window_ != XCB_WINDOW_NONE) ? active_window_ : screen_->root;
            sync_panel_user_kbd_focus(conn_, screen_->root, restore);
        }
        xcb_unmap_window(conn_, popup_win_);
        // Free oversized popup backing buffers and wallpaper thumbnail cache on close
        const bool big_popup = (prev_kind == PopupKind::GnomeAppGrid) ||
                               (static_cast<size_t>(popup_backbuf_w_) * popup_backbuf_h_ > 640u * 480u);
        if (big_popup) {
            if (popup_backbuf_ != XCB_PIXMAP_NONE) {
                xcb_free_pixmap(conn_, popup_backbuf_);
                popup_backbuf_ = XCB_PIXMAP_NONE;
            }
            popup_backbuf_w_ = 0;
            popup_backbuf_h_ = 0;
            popup_shm_.release(conn_);
            popup_canvas_.pixels.clear();
            popup_canvas_.pixels.shrink_to_fit();
            popup_canvas_.width = 0;
            popup_canvas_.height = 0;
            popup_argb_buf_.clear();
            popup_argb_buf_.shrink_to_fit();
        }
        if (prev_kind == PopupKind::GnomeAppGrid) {
            std::vector<uint32_t>().swap(gnome_bg_cache_.pixels);
            gnome_bg_cache_.width = 0;
            gnome_bg_cache_.height = 0;
            gnome_bg_key_.clear();
        }
        if (prev_kind == PopupKind::WallpaperPicker) {
            std::unordered_map<std::string, ImageBuffer>().swap(wp_thumbs_);
        }
        if (big_popup || prev_kind == PopupKind::WallpaperPicker || prev_kind == PopupKind::GnomeAppGrid) {
            trim_panel_heap();
        }
        xcb_flush(conn_);
    }
}

void Panel::update_filtered_apps() {
    filtered_app_indices_.clear();
    const std::string q = to_lower_copy(search_query_);
    const auto& all = app_registry_.apps();
    for (size_t i = 0; i < all.size(); ++i) {
        if (active_category_ == "Pinned") {
            if (!is_on_desktop(taskbar_pins_, all[i].id)) continue;
        } else if (active_category_ != "All" && all[i].category != active_category_) {
            continue;
        }
        if (!q.empty()) {
            const std::string n = to_lower_copy(all[i].name);
            const std::string c = to_lower_copy(all[i].comment);
            if (n.find(q) == std::string::npos && c.find(q) == std::string::npos) {
                continue;
            }
        }
        filtered_app_indices_.push_back(i);
    }
    app_scroll_row_ = 0;
    gnome_page_ = 0;
    gnome_prev_page_ = 0;
    gnome_page_anim_offset_ = 0.0f;
    update_palette_items();
    if (!palette_items_.empty()) {
        selected_palette_pos_ = 0;
        selected_app_pos_ = -1;
    } else {
        selected_palette_pos_ = -1;
        selected_app_pos_ = filtered_app_indices_.empty() ? -1 : 0;
    }
}

void Panel::update_palette_items() {
    palette_items_.clear();
    const std::string q = trim_copy(search_query_);
    if (q.empty()) return;
    const std::string ql = to_lower_copy(q);

    auto add_item = [&](PaletteItem item) {
        if (static_cast<int>(palette_items_.size()) >= kMaxPaletteItems) return;
        for (const auto& ex : palette_items_) {
            if (ex.kind == item.kind && ex.title == item.title && ex.payload == item.payload &&
                ex.window == item.window) {
                return;
            }
        }
        palette_items_.push_back(std::move(item));
    };

    // 1. Instant Math Evaluator
    {
        std::string math_res;
        if (try_eval_math_expr(q, math_res)) {
            add_item(PaletteItem{
                "calc", "=", "= " + math_res,
                "Press Enter to copy result", math_res, XCB_WINDOW_NONE
            });
        }
    }

    // 2. Unit Conversion (<num> <unit> to|in <unit>)
    {
        std::string conv_title;
        std::string conv_copy;
        if (try_eval_unit_conversion(q, conv_title, conv_copy)) {
            add_item(PaletteItem{
                "unit", "UNIT", conv_title,
                "Press Enter to copy (" + conv_copy + ")", conv_copy, XCB_WINDOW_NONE
            });
        }
    }

    // 3. Ask Gemini Live (? <question>)
    if (q.front() == '?') {
        const std::string question = trim_copy(q.substr(1));
        if (!question.empty()) {
            add_item(PaletteItem{
                "gemini", "AI", "Ask Gemini Live: \"" + question + "\"",
                "Send to Gemini Live assistant", question, XCB_WINDOW_NONE
            });
        }
        return;
    }

    // 4. Emoji Picker (: or emoji <query>)
    if (q.front() == ':' || ql == "emoji" || ql.rfind("emoji ", 0) == 0) {
        std::string sub = (q.front() == ':') ? trim_copy(ql.substr(1))
                                             : (ql.size() > 5 ? trim_copy(ql.substr(5)) : "");
        for (const auto& e : kPaletteEmojis) {
            const std::string name_l(e.name);
            const std::string kw_l(e.keywords);
            if (sub.empty() || name_l.find(sub) != std::string::npos ||
                kw_l.find(sub) != std::string::npos) {
                add_item(PaletteItem{
                    "emoji", e.emoji, std::string(e.emoji) + "  " + e.name,
                    "Copy emoji to clipboard", e.emoji, XCB_WINDOW_NONE
                });
            }
        }
        return;
    }

    // 5. Clipboard History (clip)
    if (ql.rfind("clip", 0) == 0 ||
        (ql.size() >= 3 && std::string("clipboard history").find(ql) != std::string::npos)) {
        add_item(PaletteItem{
            "clip", "CLIP", "Clipboard History",
            "Open Lunar Clipboard Manager (lunar-clip)", "", XCB_WINDOW_NONE
        });
    }

    // 6. Cursor Themes (cursor <q>)
    if (ql == "cursor" || ql.rfind("cursor ", 0) == 0) {
        const std::string sub = (ql.size() > 6) ? trim_copy(ql.substr(6)) : "";
        for (const char* theme : kLunarCursorThemes) {
            const std::string tl = to_lower_copy(theme);
            if (sub.empty() || tl.find(sub) != std::string::npos) {
                add_item(PaletteItem{
                    "cursor", "CURSOR", std::string("Cursor Theme: ") + theme,
                    std::string("lunar-cursor set ") + theme, theme, XCB_WINDOW_NONE
                });
            }
        }
    }

    // 7. Pin PiP (pip <q>)
    if (ql == "pip" || ql.rfind("pip ", 0) == 0) {
        const std::string sub = (ql.size() > 3) ? trim_copy(ql.substr(3)) : "";
        for (const auto& t : task_items_) {
            if (t.window == XCB_WINDOW_NONE) continue;
            const std::string title_l = to_lower_copy(t.title);
            const std::string cls_l = to_lower_copy(t.wm_class);
            if (sub.empty() || fuzzy_match_score(title_l, sub) > 0 || fuzzy_match_score(cls_l, sub) > 0) {
                const std::string disp = t.title.empty() ? t.wm_class : t.title;
                add_item(PaletteItem{
                    "pip", "PIP", "Pin PiP: " + disp,
                    "Float window in Picture-in-Picture", std::to_string(t.window), t.window
                });
            }
        }
    }

    // 8. Workspace Profiles (profile <q>)
    if (ql == "profile" || ql.rfind("profile ", 0) == 0 ||
        ql == "profiles" || ql.rfind("profiles ", 0) == 0) {
        const size_t sp = ql.find(' ');
        const std::string sub = (sp == std::string::npos) ? "" : trim_copy(ql.substr(sp + 1));
        for (const auto& prof : load_workspace_profile_names()) {
            const std::string pl = to_lower_copy(prof);
            if (sub.empty() || pl.find(sub) != std::string::npos) {
                add_item(PaletteItem{
                    "profile", "PROF", "Profile: " + prof,
                    "lunar-profiles apply " + prof, prof, XCB_WINDOW_NONE
                });
            }
        }
    }

    // 9. Game Mode (gamemode / game mode)
    if (ql.find("gamemode") != std::string::npos || ql.find("game mode") != std::string::npos ||
        (ql.size() >= 4 && std::string("gamemode").rfind(ql, 0) == 0)) {
        add_item(PaletteItem{
            "gamemode", "GAME", "Toggle Game Mode",
            "Run lunar-gamemode toggle", "", XCB_WINDOW_NONE
        });
    }

    // 10. Color / Accent Sync (sync / color sync)
    if (ql.rfind("sync", 0) == 0 || ql.find("color sync") != std::string::npos ||
        ql.find("accent sync") != std::string::npos) {
        add_item(PaletteItem{
            "sync", "SYNC", "Sync Accent & Cursor from Wallpaper",
            "Run lunar-theme-sync sync --cursor", "", XCB_WINDOW_NONE
        });
    }

    // 11. Window Scripts (script <q> or matching saved script name)
    {
        const bool explicit_script =
            (ql == "script" || ql.rfind("script ", 0) == 0 ||
             ql == "scripts" || ql.rfind("scripts ", 0) == 0);
        const size_t sp = ql.find(' ');
        const std::string sub = explicit_script
                                    ? ((sp == std::string::npos) ? "" : trim_copy(ql.substr(sp + 1)))
                                    : ql;
        if (explicit_script || ql.size() >= 2) {
            const auto scripts = load_window_scripts_list();
            for (const auto& [sid, sname] : scripts) {
                const std::string id_l = to_lower_copy(sid);
                const std::string nm_l = to_lower_copy(sname);
                if ((explicit_script && sub.empty()) ||
                    id_l.find(sub) != std::string::npos ||
                    nm_l.find(sub) != std::string::npos) {
                    add_item(PaletteItem{
                        "script", "SCRIPT", "Toggle Script: " + sname,
                        "lunar-scripts toggle " + sid, sid, XCB_WINDOW_NONE
                    });
                }
            }
        }
    }

    // 12. Window Jumping (up to 3 fuzzy-matched open windows)
    {
        struct WinCandidate {
            int score = 0;
            size_t idx = 0;
        };
        std::vector<WinCandidate> cands;
        for (size_t i = 0; i < task_items_.size(); ++i) {
            const auto& t = task_items_[i];
            if (t.window == XCB_WINDOW_NONE) continue;
            const int s1 = fuzzy_match_score(to_lower_copy(t.title), ql);
            const int s2 = fuzzy_match_score(to_lower_copy(t.wm_class), ql);
            const int s3 = fuzzy_match_score(to_lower_copy(t.wm_instance), ql);
            const int best = std::max({s1, s2, s3});
            if (best > 0) {
                cands.push_back(WinCandidate{best, i});
            }
        }
        std::sort(cands.begin(), cands.end(), [](const WinCandidate& a, const WinCandidate& b) {
            return a.score > b.score;
        });
        int added_wins = 0;
        for (const auto& c : cands) {
            if (added_wins >= 3) break;
            const auto& t = task_items_[c.idx];
            uint32_t desk = current_desktop_;
            if (ewmh_initialized_) {
                uint32_t dval = 0;
                if (xcb_ewmh_get_wm_desktop_reply(
                        &ewmh_, xcb_ewmh_get_wm_desktop(&ewmh_, t.window), &dval, nullptr)) {
                    desk = dval;
                }
            }
            const std::string ws_label =
                (desk == 0xFFFFFFFFu) ? "All WS" : ("WS " + std::to_string(desk + 1));
            const std::string disp = t.title.empty() ? t.wm_class : t.title;
            add_item(PaletteItem{
                "window", "WIN", "Jump to: " + disp + " (" + ws_label + ")",
                t.wm_class.empty() ? "Activate window" : t.wm_class, "", t.window
            });
            ++added_wins;
        }
    }
}

void Panel::execute_palette_item(const PaletteItem& item) {
    if (item.kind == "calc" || item.kind == "unit" || item.kind == "emoji") {
        close_popup();
        const std::string cmd =
            "printf '%s' " + shell_single_quote(item.payload) +
            " | (xclip -in -selection clipboard >/dev/null 2>&1 || "
            "xsel --clipboard --input >/dev/null 2>&1)";
        spawn_command(cmd.c_str());
        return;
    }
    if (item.kind == "window") {
        close_popup();
        if (item.window != XCB_WINDOW_NONE) {
            send_activate_window(item.window);
        }
        return;
    }
    if (item.kind == "gemini") {
        ensure_gemini_live_daemon_running();
        send_live_command(("prompt:" + item.payload).c_str());
        open_popup(PopupKind::GeminiLive);
        return;
    }
    if (item.kind == "clip") {
        close_popup();
        const std::string tool = resolve_lunar_tool("lunar-clip");
        spawn_command(shell_single_quote(tool).c_str());
        return;
    }
    if (item.kind == "cursor") {
        close_popup();
        const std::string cmd =
            shell_single_quote(resolve_lunar_tool("lunar-cursor")) +
            " set " + shell_single_quote(item.payload);
        spawn_command(cmd.c_str());
        return;
    }
    if (item.kind == "pip") {
        close_popup();
        const std::string cmd =
            shell_single_quote(resolve_lunar_tool("lunar-pip")) +
            " " + shell_single_quote(item.payload);
        spawn_command(cmd.c_str());
        return;
    }
    if (item.kind == "profile") {
        close_popup();
        const std::string cmd =
            shell_single_quote(resolve_lunar_tool("lunar-profiles")) +
            " apply " + shell_single_quote(item.payload);
        spawn_command(cmd.c_str());
        return;
    }
    if (item.kind == "gamemode") {
        close_popup();
        const std::string cmd =
            shell_single_quote(resolve_lunar_tool("lunar-gamemode")) + " toggle";
        spawn_command(cmd.c_str());
        return;
    }
    if (item.kind == "sync") {
        close_popup();
        const std::string cmd =
            shell_single_quote(resolve_lunar_tool("lunar-theme-sync")) + " sync --cursor";
        spawn_command(cmd.c_str());
        return;
    }
    if (item.kind == "script") {
        close_popup();
        const std::string cmd =
            shell_single_quote(resolve_lunar_tool("lunar-scripts")) +
            " toggle " + shell_single_quote(item.payload);
        spawn_command(cmd.c_str());
        return;
    }
}

void Panel::handle_popup_button_press(const xcb_button_press_event_t* ev) {
    if (popup_kind_ == PopupKind::None) return;

    // Click outside popup closes it cleanly — unless double-clicking Start button into GnomeAppGrid
    if (ev->event_x < 0 || ev->event_y < 0 ||
        ev->event_x >= popup_w_ || ev->event_y >= popup_h_) {
        const auto now = std::chrono::steady_clock::now();
        const bool hit_apps_btn =
            ev->root_x >= panel_x_ + apps_hit_min_x_ &&
            ev->root_x <= panel_x_ + apps_hit_max_x_ &&
            ev->root_y >= panel_y_ &&
            ev->root_y <= panel_y_ + static_cast<int>(height_);
        if (popup_kind_ == PopupKind::AppMenu && ev->detail == XCB_BUTTON_INDEX_1 &&
            hit_apps_btn &&
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now - last_apps_btn_click_time_).count() <= 450) {
            open_popup(PopupKind::GnomeAppGrid);
            return;
        }
        close_popup();
        return;
    }

    if (popup_kind_ == PopupKind::AppMenu) {
        handle_app_menu_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::GnomeAppGrid) {
        handle_gnome_app_grid_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::QuickSettings) {
        handle_quick_settings_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::ContextMenu) {
        if (ev->detail == XCB_BUTTON_INDEX_1 || ev->detail == XCB_BUTTON_INDEX_3) {
            handle_context_menu_click(ev->event_x, ev->event_y);
        }
    } else if (popup_kind_ == PopupKind::WallpaperPicker) {
        handle_wallpaper_picker_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::GeminiLive) {
        handle_gemini_live_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::BackgroundApps) {
        handle_background_apps_click(ev->event_x, ev->event_y, ev->detail, ev->state);
    } else if (popup_kind_ == PopupKind::NotificationCenter) {
        handle_notification_center_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::Appearance) {
        handle_appearance_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::RunDialog) {
        handle_run_dialog_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::RunHelp) {
        handle_run_help_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::PowerMenu) {
        handle_power_menu_click(ev->event_x, ev->event_y, ev->detail);
    } else if (popup_kind_ == PopupKind::SystemTray) {
        handle_system_tray_click(ev->event_x, ev->event_y, ev->detail, ev->root_x, ev->root_y);
    }
    if (popup_kind_ != PopupKind::None) {
        popup_dirty_ = true;
    }
}

void Panel::handle_gnome_app_grid_key(const xcb_key_press_event_t* ev, xcb_keysym_t ks) {
    const GnomeLayout gl = compute_gnome_layout();
    const int n_apps = static_cast<int>(filtered_app_indices_.size());
    const int total_pages = std::max(1, (n_apps + gl.per_page - 1) / gl.per_page);

    if ((ev->state & XCB_MOD_MASK_CONTROL) && (ks == XK_u || ks == XK_U)) {
        if (!search_query_.empty()) {
            search_query_.clear();
            update_filtered_apps();
        }
        return;
    }

    if (ks == XK_BackSpace) {
        if (!search_query_.empty()) {
            search_query_.pop_back();
            update_filtered_apps();
        }
        return;
    }

    if (ks == XK_Return || ks == XK_KP_Enter) {
        if (selected_app_pos_ >= 0 &&
            static_cast<size_t>(selected_app_pos_) < filtered_app_indices_.size()) {
            const DesktopApp app = app_registry_.apps()[filtered_app_indices_[selected_app_pos_]];
            if (app.id == "zorin-appearance.desktop") {
                open_popup(PopupKind::Appearance);
                return;
            }
            close_popup();
            AppRegistry::launch_app(app);
        }
        return;
    }

    if (ks == XK_Tab || ks == XK_ISO_Left_Tab) {
        size_t cur_i = 0;
        for (size_t i = 0; i < kCategories.size(); ++i) {
            if (active_category_ == kCategories[i]) { cur_i = i; break; }
        }
        const int step = (ev->state & XCB_MOD_MASK_SHIFT) ? -1 : 1;
        cur_i = (cur_i + kCategories.size() + step) % kCategories.size();
        active_category_ = kCategories[cur_i];
        update_filtered_apps();
        return;
    }

    if (ks == XK_Home) {
        if (n_apps > 0) {
            selected_app_pos_ = 0;
            if (gnome_page_ != 0) set_gnome_page(0);
        }
        return;
    }
    if (ks == XK_End) {
        if (n_apps > 0) {
            selected_app_pos_ = n_apps - 1;
            const int target_page = selected_app_pos_ / gl.per_page;
            if (target_page != gnome_page_) set_gnome_page(target_page);
        }
        return;
    }

    if (ks == XK_Page_Down || ks == XK_Next) {
        if (gnome_page_ + 1 < total_pages) {
            set_gnome_page(gnome_page_ + 1);
            if (n_apps > 0) {
                selected_app_pos_ = std::min(n_apps - 1, gnome_page_ * gl.per_page);
            }
        }
        return;
    }
    if (ks == XK_Page_Up || ks == XK_Prior) {
        if (gnome_page_ > 0) {
            set_gnome_page(gnome_page_ - 1);
            if (n_apps > 0) {
                selected_app_pos_ = gnome_page_ * gl.per_page;
            }
        }
        return;
    }

    if (ks == XK_Right || ks == XK_Left || ks == XK_Down || ks == XK_Up) {
        if (n_apps <= 0) return;
        int next = selected_app_pos_ < 0 ? 0 : selected_app_pos_;
        if (ks == XK_Right && next + 1 < n_apps) ++next;
        else if (ks == XK_Left && next > 0) --next;
        else if (ks == XK_Down && next + gl.cols < n_apps) next += gl.cols;
        else if (ks == XK_Up && next - gl.cols >= 0) next -= gl.cols;
        selected_app_pos_ = next;
        const int target_page = selected_app_pos_ / gl.per_page;
        if (target_page != gnome_page_) {
            set_gnome_page(target_page);
        }
        return;
    }

    if (!(ev->state & (XCB_MOD_MASK_1 | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_4)) && ks >= 0x20 && ks <= 0x7E) {
        if (search_query_.size() < 40) {
            search_query_.push_back(static_cast<char>(ks));
            update_filtered_apps();
        }
    }
}

void Panel::handle_gnome_app_grid_click(int16_t x, int16_t y, uint8_t button) {
    const GnomeLayout gl = compute_gnome_layout();
    const int n_apps = static_cast<int>(filtered_app_indices_.size());
    const int total_pages = std::max(1, (n_apps + gl.per_page - 1) / gl.per_page);

    if (button == XCB_BUTTON_INDEX_4) {
        set_gnome_page(gnome_page_ - 1);
        return;
    }
    if (button == XCB_BUTTON_INDEX_5) {
        set_gnome_page(gnome_page_ + 1);
        return;
    }
    if (button != XCB_BUTTON_INDEX_1 && button != XCB_BUTTON_INDEX_2 &&
        button != XCB_BUTTON_INDEX_3) {
        return;
    }

    // Top bar: workspace pills on left, Lunar Settings + Close X on right
    if (y <= gl.top_bar_h) {
        if (x >= popup_w_ - 42 && x <= popup_w_ - 8) {
            close_popup();
            return;
        }
        if (x >= popup_w_ - 154 && x < popup_w_ - 46) {
            close_popup();
            spawn_lunar_settings();
            return;
        }
        const uint32_t max_top_ws = 10u;
        const uint32_t ws_start = (num_desktops_ > max_top_ws && current_desktop_ >= max_top_ws)
            ? (current_desktop_ - max_top_ws + 1u) : 0u;
        const uint32_t vis_ws = (ws_start < num_desktops_)
            ? std::min<uint32_t>(num_desktops_ - ws_start, max_top_ws) : 0u;
        if (vis_ws > 0 && x >= 16 && x < 16 + static_cast<int>(vis_ws) * 28) {
            const uint32_t clicked_ws = ws_start + static_cast<uint32_t>((x - 16) / 28);
            if (clicked_ws < num_desktops_) {
                send_switch_desktop(clicked_ws);
            }
            return;
        }
        return;
    }

    // Search bar pill (click X inside pill clears search; click pill keeps open)
    if (y >= gl.search_y && y <= gl.search_y + gl.search_h &&
        x >= gl.search_x && x <= gl.search_x + gl.search_w) {
        if (!search_query_.empty() && x >= gl.search_x + gl.search_w - 38) {
            search_query_.clear();
            update_filtered_apps();
        }
        return;
    }

    // Centered Category Pills
    if (y >= gl.cat_y && y <= gl.cat_y + gl.cat_h) {
        const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
        int total_cw = 0;
        for (size_t i = 0; i < kCategories.size(); ++i) {
            total_cw += f_bold.measure_text(kCategories[i], 11) + 20 + (i + 1 < kCategories.size() ? 8 : 0);
        }
        int cx = (popup_w_ - total_cw) / 2;
        for (const char* cat : kCategories) {
            const int cw = f_bold.measure_text(cat, 11) + 20;
            if (x >= cx && x <= cx + cw) {
                active_category_ = cat;
                update_filtered_apps();
                return;
            }
            cx += cw + 8;
        }
        return;
    }

    // Page arrow chevrons
    if (total_pages > 1 &&
        y >= gl.grid_y + gl.grid_h / 2 - 32 && y <= gl.grid_y + gl.grid_h / 2 + 32) {
        if (x >= gl.grid_x - 66 && x < gl.grid_x - 6) {
            set_gnome_page(gnome_page_ - 1);
            return;
        }
        if (x > gl.grid_x + gl.grid_w + 6 && x <= gl.grid_x + gl.grid_w + 66) {
            set_gnome_page(gnome_page_ + 1);
            return;
        }
    }

    // Paginated App Grid Tiles
    if (x >= gl.grid_x && x < gl.grid_x + gl.grid_w &&
        y >= gl.grid_y && y < gl.grid_y + gl.grid_h) {
        const int col = (x - gl.grid_x) / gl.cell_w;
        const int row = (y - gl.grid_y) / gl.cell_h;
        if (col >= 0 && col < gl.cols && row >= 0 && row < gl.rows) {
            const int idx = gnome_page_ * gl.per_page + row * gl.cols + col;
            if (idx >= 0 && static_cast<size_t>(idx) < filtered_app_indices_.size()) {
                const DesktopApp app = app_registry_.apps()[filtered_app_indices_[idx]];
                if (button == XCB_BUTTON_INDEX_2) {
                    toggle_taskbar_pin(app_registry_, app);
                    taskbar_pins_ = load_taskbar_pins(app_registry_);
                    if (active_category_ == "Pinned") {
                        update_filtered_apps();
                    }
                    panel_dirty_ = true;
                    return;
                }
                if (button == XCB_BUTTON_INDEX_3) {
                    toggle_desktop_icon(app_registry_, app);
                    desktop_icons_ = load_desktop_icons(app_registry_);
                    send_wm_reload_desktop_icons();
                    return;
                }
                if (app.id == "zorin-appearance.desktop") {
                    open_popup(PopupKind::Appearance);
                    return;
                }
                close_popup();
                AppRegistry::launch_app(app);
                return;
            }
        }
    }

    // Bottom Page Indicator Dots
    if (total_pages > 1 && y >= gl.dots_y - 6 && y <= gl.dots_y + 16) {
        int total_dw = (total_pages - 1) * 16 + 24;
        int dx = (popup_w_ - total_dw) / 2;
        for (int p = 0; p < total_pages; ++p) {
            const int w = (p == gnome_page_) ? 24 : 8;
            if (x >= dx - 4 && x <= dx + w + 4) {
                set_gnome_page(p);
                return;
            }
            dx += w + 8;
        }
        return;
    }

    // Bottom Floating GNOME Dock (Pinned Apps + Open Apps + Close Overview)
    if (y >= gl.dock_y && y <= gl.dock_y + gl.dock_h &&
        x >= gl.dock_x && x <= gl.dock_x + gl.dock_w) {
        const auto open_tasks = collect_gnome_dock_open_tasks();
        const int n_pins = static_cast<int>(taskbar_pins_.size());
        const int n_open = static_cast<int>(open_tasks.size());
        const int max_total = std::max(0, (gl.dock_w - 36 - gl.dock_slot) / gl.dock_slot);
        const int vis_pins = std::min(n_pins, max_total);
        const int vis_open = std::min(n_open, std::max(0, max_total - vis_pins));
        const int extra_div = (vis_pins > 0 && vis_open > 0) ? 14 : 0;
        const int content_w = (vis_pins + vis_open) * gl.dock_slot + extra_div + 14 + gl.dock_slot;
        int ix = gl.dock_x + (gl.dock_w - content_w) / 2;

        for (int i = 0; i < vis_pins; ++i) {
            if (x >= ix && x < ix + gl.dock_slot) {
                const DesktopApp pin = taskbar_pins_[i];
                PinnedItem pitem;
                pitem.app = pin;
                bool any_non_min = false;
                for (const auto& t : task_items_) {
                    if (match_task_to_pin_score(t, pin) > 0) {
                        pitem.running_windows.push_back(t.window);
                        if (t.window == active_window_ && !t.minimized) {
                            pitem.has_active = true;
                        }
                        if (!t.minimized) {
                            any_non_min = true;
                        }
                    }
                }
                pitem.all_minimized = !pitem.running_windows.empty() && !any_non_min;

                if (button == XCB_BUTTON_INDEX_3) {
                    clear_desktop_context_hint();
                    taskbar_ctx_target_ = TaskbarCtxTarget{};
                    taskbar_ctx_target_.valid = true;
                    taskbar_ctx_target_.has_app = true;
                    taskbar_ctx_target_.app = pin;
                    taskbar_ctx_target_.title = pin.name;
                    if (!pitem.running_windows.empty()) {
                        taskbar_ctx_target_.window = pitem.running_windows.front();
                    }
                    const int16_t ctx_x = static_cast<int16_t>(primary_mon_rect_.x + ix + gl.dock_slot / 2);
                    const int16_t ctx_y = static_cast<int16_t>(primary_mon_rect_.y + gl.dock_y - 4);
                    open_popup(PopupKind::ContextMenu, ctx_x, ctx_y);
                } else if (button == XCB_BUTTON_INDEX_2) {
                    close_popup();
                    AppRegistry::launch_app(pin);
                } else {
                    activate_pinned_item(pitem, false);
                }
                return;
            }
            ix += gl.dock_slot;
        }
        if (vis_pins > 0 && vis_open > 0) ix += 14;
        for (int i = 0; i < vis_open; ++i) {
            if (x >= ix && x < ix + gl.dock_slot) {
                const TaskItem& item = task_items_[open_tasks[i]];
                if (button == XCB_BUTTON_INDEX_3) {
                    clear_desktop_context_hint();
                    taskbar_ctx_target_ = TaskbarCtxTarget{};
                    taskbar_ctx_target_.valid = true;
                    taskbar_ctx_target_.window = item.window;
                    taskbar_ctx_target_.wm_instance = item.wm_instance;
                    taskbar_ctx_target_.wm_class = item.wm_class;
                    taskbar_ctx_target_.title = item.title;
                    if (const DesktopApp* matched = find_app_for_task(item)) {
                        taskbar_ctx_target_.has_app = true;
                        taskbar_ctx_target_.app = *matched;
                    }
                    const int16_t ctx_x = static_cast<int16_t>(primary_mon_rect_.x + ix + gl.dock_slot / 2);
                    const int16_t ctx_y = static_cast<int16_t>(primary_mon_rect_.y + gl.dock_y - 4);
                    open_popup(PopupKind::ContextMenu, ctx_x, ctx_y);
                } else if (button == XCB_BUTTON_INDEX_2) {
                    close_popup();
                    send_close_window(item.window);
                } else {
                    close_popup();
                    send_activate_window(item.window);
                }
                return;
            }
            ix += gl.dock_slot;
        }
        ix += 14;
        if (x >= ix && x <= ix + gl.dock_slot) {
            close_popup();
        }
        return;
    }

    // Click anywhere on empty backdrop closes GNOME Overview (stock GNOME behavior)
    if (button == XCB_BUTTON_INDEX_1) {
        close_popup();
    }
}

void Panel::handle_app_menu_click(int16_t x, int16_t y, uint8_t button) {
    const int pal_count = std::min<int>(static_cast<int>(palette_items_.size()), kMaxPaletteItems);
    const int pal_section_h = (pal_count > 0) ? (pal_count * kPaletteRowH + 10) : 0;
    const int grid_top_y = kGridTopY + pal_section_h;
    const int vis_app_rows = std::max(1, (static_cast<int>(popup_h_) - 38 - grid_top_y) / kCellH);

    const int total_rows = static_cast<int>(
        (filtered_app_indices_.size() + kAppCols - 1) / kAppCols);
    const int max_scroll = std::max(0, total_rows - vis_app_rows);

    if (button == XCB_BUTTON_INDEX_4) {
        app_scroll_row_ = std::max(0, app_scroll_row_ - 1);
        return;
    }
    if (button == XCB_BUTTON_INDEX_5) {
        app_scroll_row_ = std::min(max_scroll, app_scroll_row_ + 1);
        return;
    }
    if (button != XCB_BUTTON_INDEX_1 && button != XCB_BUTTON_INDEX_2 &&
        button != XCB_BUTTON_INDEX_3) {
        return;
    }

    // Bottom-right "All Apps Grid" + "Settings" pill buttons
    if (button == XCB_BUTTON_INDEX_1 && y >= popup_h_ - 28 && y <= popup_h_ - 4) {
        if (x >= popup_w_ - kAppPadX - 104 && x <= popup_w_ - kAppPadX) {
            open_popup(PopupKind::GnomeAppGrid);
            return;
        }
        if (x >= popup_w_ - kAppPadX - 194 && x <= popup_w_ - kAppPadX - 110) {
            close_popup();
            spawn_lunar_settings();
            return;
        }
    }

    // Clear search button or Top-right Close (X) button in App Menu header
    if (y >= kSearchBoxY && y <= kSearchBoxY + kSearchBoxH) {
        const int search_w = popup_w_ - 2 * kAppPadX - 36;
        if (x >= popup_w_ - kAppPadX - 30 && x <= popup_w_ - kAppPadX) {
            close_popup();
            return;
        }
        if (!search_query_.empty() &&
            x >= kAppPadX + search_w - 30 && x <= kAppPadX + search_w) {
            search_query_.clear();
            update_filtered_apps();
            return;
        }
    }

    // Category filter chip hit check
    if (y >= kCatRowY && y <= kCatRowY + kCatRowH) {
        const FontRenderer& font = has_bold_font_ ? font_bold_ : font_regular_;
        int cx = kAppPadX;
        for (const char* cat : kCategories) {
            const int cw = font.measure_text(cat, 11) + 18;
            if (x >= cx && x <= cx + cw) {
                active_category_ = cat;
                update_filtered_apps();
                return;
            }
            cx += cw + 6;
        }
        return;
    }

    // Smart Command Palette item hit check
    if (button == XCB_BUTTON_INDEX_1 && pal_count > 0 &&
        x >= kAppPadX && x <= popup_w_ - kAppPadX &&
        y >= kGridTopY && y < kGridTopY + pal_count * kPaletteRowH) {
        const int idx = (y - kGridTopY) / kPaletteRowH;
        if (idx >= 0 && idx < pal_count) {
            const PaletteItem item = palette_items_[idx];
            execute_palette_item(item);
            return;
        }
    }

    // App grid tile hit check
    if (y >= grid_top_y && x >= kAppPadX && x < kAppPadX + kAppCols * kCellW) {
        const int col = (x - kAppPadX) / kCellW;
        const int vis_row = (y - grid_top_y) / kCellH;
        if (col >= 0 && col < kAppCols && vis_row >= 0 && vis_row < vis_app_rows) {
            const int idx = (app_scroll_row_ + vis_row) * kAppCols + col;
            if (idx >= 0 && static_cast<size_t>(idx) < filtered_app_indices_.size()) {
                const DesktopApp app = app_registry_.apps()[filtered_app_indices_[idx]];
                if (button == XCB_BUTTON_INDEX_2) {
                    toggle_taskbar_pin(app_registry_, app);
                    taskbar_pins_ = load_taskbar_pins(app_registry_);
                    if (active_category_ == "Pinned") {
                        update_filtered_apps();
                    }
                    panel_dirty_ = true;
                    return;
                }
                if (button == XCB_BUTTON_INDEX_3) {
                    toggle_desktop_icon(app_registry_, app);
                    desktop_icons_ = load_desktop_icons(app_registry_);
                    send_wm_reload_desktop_icons();
                    return;
                }
                if (app.id == "zorin-appearance.desktop") {
                    open_popup(PopupKind::Appearance);
                    return;
                }
                close_popup();
                AppRegistry::launch_app(app);
            }
        }
    }
}

void Panel::handle_quick_settings_click(int16_t x, int16_t y, uint8_t button) {
    const int vis_streams = std::min<int>(static_cast<int>(app_audio_streams_.size()), kMaxMixerStreams);
    if (button == XCB_BUTTON_INDEX_4 || button == XCB_BUTTON_INDEX_5) {
        const int delta = (button == XCB_BUTTON_INDEX_4) ? 5 : -5;
        if (vis_streams > 0 && y >= kMixerRowStartY &&
            y < kMixerRowStartY + vis_streams * kMixerRowH) {
            const size_t row = static_cast<size_t>((y - kMixerRowStartY) / kMixerRowH);
            if (row < app_audio_streams_.size()) {
                set_app_stream_volume(row, std::clamp(app_audio_streams_[row].volume + delta, 0, 100));
                return;
            }
        }
        set_system_volume(std::clamp(quick_status_.volume_pct + delta, 0, 100));
        return;
    }
    if (button == XCB_BUTTON_INDEX_3) {
        if (y >= kTileY1 && y <= kTileY1 + kTileH && x >= kTileX1 && x <= kTileX1 + kTileW) {
            close_popup();
            spawn_command("env XDG_CURRENT_DESKTOP=GNOME gnome-control-center wifi");
        }
        return;
    }
    if (button != XCB_BUTTON_INDEX_1) {
        return;
    }

    // Top-right power circle button & Lunar Settings button in QuickSettings header
    if (y >= 12 && y <= 44 && x >= popup_w_ - 46 && x <= popup_w_ - 14) {
        open_popup(PopupKind::PowerMenu);
        return;
    }
    if (y >= 12 && y <= 44 && x >= popup_w_ - 82 && x < popup_w_ - 48) {
        close_popup();
        spawn_lunar_settings();
        return;
    }

    // Volume mute button
    if (y >= kVolRowY && y <= kVolRowY + 30 && x >= kVolMuteX && x <= kVolMuteX + kVolMuteW) {
        toggle_system_mute();
        return;
    }

    // Volume slider
    if (y >= kSliderY - 4 && y <= kSliderY + kSliderH + 4 &&
        x >= kSliderX - 4 && x <= kSliderX + kSliderW + 4) {
        dragging_volume_ = true;
        const int pct = std::clamp(((x - kSliderX) * 100) / std::max(1, kSliderW), 0, 100);
        set_system_volume(pct);
        last_vol_apply_time_ = std::chrono::steady_clock::now();
        pending_drag_volume_ = -1;
        return;
    }

    // 3x2 Quick Toggle Tiles
    if (y >= kTileY1 && y <= kTileY1 + kTileH) {
        if (x >= kTileX1 && x <= kTileX1 + kTileW) {
            toggle_wifi();
            return;
        }
        if (x >= kTileX2 && x <= kTileX2 + kTileW) {
            open_popup(PopupKind::WallpaperPicker);
            return;
        }
    }

    if (y >= kTileY2 && y <= kTileY2 + kTileH) {
        if (x >= kTileX1 && x <= kTileX1 + kTileW) {
            open_popup(PopupKind::AppMenu);
            return;
        }
        if (x >= kTileX2 && x <= kTileX2 + kTileW) {
            close_popup();
            spawn_terminal();
            return;
        }
    }

    if (y >= kTileY3 && y <= kTileY3 + kTileH) {
        if (x >= kTileX1 && x <= kTileX1 + kTileW) {
            open_popup(PopupKind::Appearance);
            return;
        } else if (x >= kTileX2 && x <= kTileX2 + kTileW) {
            open_popup(PopupKind::PowerMenu);
            return;
        }
    }

    // MPRIS Media Player controls (Prev / Play-Pause / Next)
    if (y >= kMediaCardY && y <= kMediaCardY + kMediaCardH) {
        const std::string osd = resolve_lunar_tool("lunar-osd-action");
        const bool osd_ok = has_lunar_tool(osd);
        auto schedule_media_refresh = [&]() {
            if (quick_async_) quick_async_->gen.fetch_add(1, std::memory_order_acq_rel);
            quick_pending_refresh_ = true;
            quick_pending_refresh_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
        };
        if (x >= popup_w_ - 114 && x < popup_w_ - 82) {
            if (osd_ok) spawn_command((shell_single_quote(osd) + " media-prev").c_str());
            else spawn_command("playerctl previous");
            schedule_media_refresh();
            return;
        }
        if (x >= popup_w_ - 82 && x < popup_w_ - 48) {
            if (osd_ok) spawn_command((shell_single_quote(osd) + " media-play-pause").c_str());
            else spawn_command("playerctl play-pause");
            quick_status_.media_playing = !quick_status_.media_playing;
            popup_dirty_ = true;
            schedule_media_refresh();
            return;
        }
        if (x >= popup_w_ - 48 && x <= popup_w_ - 16) {
            if (osd_ok) spawn_command((shell_single_quote(osd) + " media-next").c_str());
            else spawn_command("playerctl next");
            schedule_media_refresh();
            return;
        }
    }

    // Per-App Audio Mixer controls (Mute button + Volume slider)
    if (vis_streams > 0 && y >= kMixerRowStartY &&
        y < kMixerRowStartY + vis_streams * kMixerRowH) {
        const int row = (y - kMixerRowStartY) / kMixerRowH;
        const int local_y = (y - kMixerRowStartY) % kMixerRowH;
        if (row >= 0 && static_cast<size_t>(row) < app_audio_streams_.size() && local_y <= 38) {
            if (x >= kMixerMuteX - 2 && x <= kMixerMuteX + kMixerMuteW + 2) {
                toggle_app_stream_mute(static_cast<size_t>(row));
                return;
            }
            if (x >= kMixerSliderX - 4 && x <= kMixerSliderX + kMixerSliderW + 4) {
                dragging_app_stream_idx_ = row;
                const int pct = std::clamp(
                    ((x - kMixerSliderX) * 100) / std::max(1, kMixerSliderW), 0, 100);
                set_app_stream_volume(static_cast<size_t>(row), pct);
                last_app_vol_apply_time_ = std::chrono::steady_clock::now();
                pending_drag_app_vol_ = -1;
                return;
            }
        }
    }
}

std::string Panel::current_display_tag() {
    std::string tag = "0";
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
        if (!clean.empty()) tag = clean;
    }
    return tag;
}

Panel::DesktopCtxHint Panel::read_desktop_context_hint() const {
    DesktopCtxHint h;
    const std::string p = "/tmp/lunar-desktop-ctx-" + current_display_tag() + ".ini";
    std::ifstream in(p);
    if (!in.is_open()) return h;
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim_copy(line.substr(0, eq));
        const std::string v = trim_copy(line.substr(eq + 1));
        if (k == "col") {
            h.col = std::atoi(v.c_str());
            h.valid = true;
        } else if (k == "row") {
            h.row = std::atoi(v.c_str());
            h.valid = true;
        } else if (k == "has_item") {
            h.has_item = (v == "1" || v == "true");
        } else if (k == "kind") {
            h.kind = v;
        } else if (k == "key") {
            h.key = v;
        } else if (k == "name") {
            h.name = v;
        } else if (k == "path") {
            h.path = v;
        } else if (k == "app_id") {
            h.app_id = v;
        }
    }
    return h;
}

void Panel::clear_desktop_context_hint() const {
    const std::string p = "/tmp/lunar-desktop-ctx-" + current_display_tag() + ".ini";
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

void Panel::build_context_menu_items() {
    ctx_items_.clear();
    if (taskbar_ctx_target_.valid) {
        const auto matched_wins = collect_matching_windows_for_ctx(taskbar_ctx_target_);
        const std::string app_label = taskbar_ctx_target_.has_app
            ? taskbar_ctx_target_.app.name
            : (!taskbar_ctx_target_.wm_class.empty() ? taskbar_ctx_target_.wm_class : taskbar_ctx_target_.title);
        const std::string short_lbl = app_label.size() > 18 ? (app_label.substr(0, 17) + "…") : app_label;

        if (taskbar_ctx_target_.has_app) {
            ctx_items_.push_back({"Start " + short_lbl, "tb_start", false, false});
            const bool is_pinned = is_on_desktop(taskbar_pins_, taskbar_ctx_target_.app.id);
            ctx_items_.push_back({is_pinned ? "Unpin from Taskbar" : "Pin to Taskbar",
                                  "tb_toggle_pin", false, false});
        } else {
            ctx_items_.push_back({"Focus Window", "tb_focus", false, false});
        }

        ctx_items_.push_back({"Per-Window Scripts...", "tb_scripts", true, false});

        const std::string close_lbl = matched_wins.size() > 1
            ? ("Close All (" + std::to_string(matched_wins.size()) + " windows)")
            : (matched_wins.size() == 1 ? "Close All (1 window)" : "Close All (0 running)");
        ctx_items_.push_back({close_lbl, "tb_close_all", true, true});
        return;
    }

    ctx_desktop_hint_ = read_desktop_context_hint();

    if (ctx_desktop_hint_.valid && ctx_desktop_hint_.has_item) {
        ctx_items_.push_back({"Open", "open_item", false, false});
        if (ctx_desktop_hint_.kind == "app" && !ctx_desktop_hint_.app_id.empty()) {
            const bool is_pinned = is_on_desktop(taskbar_pins_, ctx_desktop_hint_.app_id);
            ctx_items_.push_back({is_pinned ? "Unpin from Taskbar" : "Pin to Taskbar",
                                  "desktop_toggle_pin_app", false, false});
        } else if (ctx_desktop_hint_.kind == "desktop" ||
                   (ctx_desktop_hint_.kind == "file" &&
                    is_pin_eligible_executable_file(ctx_desktop_hint_.path))) {
            const std::string norm_p =
                std::filesystem::path(ctx_desktop_hint_.path).lexically_normal().string();
            const bool is_pinned =
                (!norm_p.empty() && is_on_desktop(taskbar_pins_, norm_p)) ||
                (!ctx_desktop_hint_.app_id.empty() && is_on_desktop(taskbar_pins_, ctx_desktop_hint_.app_id));
            ctx_items_.push_back({is_pinned ? "Unpin from Taskbar" : "Pin to Taskbar",
                                  "desktop_toggle_pin_path", false, false});
        }
        if (ctx_desktop_hint_.kind == "folder" || ctx_desktop_hint_.kind == "file" ||
            ctx_desktop_hint_.kind == "desktop") {
            ctx_items_.push_back({"Rename...", "rename_item", false, false});
            ctx_items_.push_back({"Delete", "delete_item", false, true});
        } else {
            ctx_items_.push_back({"Remove from Desktop", "unpin_desktop_app", false, true});
        }
        ctx_items_.push_back({"New Folder...", "new_folder", true, false});
        ctx_items_.push_back({"New File...", "new_file", false, false});
        ctx_items_.push_back({"Open Desktop in Files", "open_desktop", false, false});
        ctx_items_.push_back({"Change Wallpaper...", "wallpaper", true, false});
        ctx_items_.push_back({"Lunar Settings", "settings", false, false});
        return;
    }

    if (ctx_desktop_hint_.valid) {
        ctx_items_.push_back({"New Folder...", "new_folder", false, false});
        ctx_items_.push_back({"New File...", "new_file", false, false});
        ctx_items_.push_back({"Open Desktop in Files", "open_desktop", false, false});
        ctx_items_.push_back({"Open Terminal Here", "terminal_desktop", false, false});
        ctx_items_.push_back({"All Applications", "apps", true, false});
        ctx_items_.push_back({"Change Wallpaper...", "wallpaper", false, false});
        ctx_items_.push_back({"Desktop Widgets...", "widgets", false, false});
        ctx_items_.push_back({"Appearance (6 Layouts)", "appearance", false, false});
        ctx_items_.push_back({"Lunar Settings", "settings", false, false});
        ctx_items_.push_back({"Display Settings", "displays", false, false});
        ctx_items_.push_back({"Switch Workspace", "workspace", true, false});
        ctx_items_.push_back({"Log Out", "exit", true, true});
        return;
    }

    // Panel right-click menu
    ctx_items_.push_back({"All Applications", "apps", false, false});
    ctx_items_.push_back({"Change Wallpaper (48+)", "wallpaper", false, false});
    ctx_items_.push_back({"Appearance (6 Layouts)", "appearance", false, false});
    ctx_items_.push_back({"Lunar Settings", "settings", true, false});
    ctx_items_.push_back({"Display Settings", "displays", false, false});
    ctx_items_.push_back({"Open Terminal", "terminal", false, false});
    ctx_items_.push_back({"Files (Desktop)", "open_desktop", false, false});
    ctx_items_.push_back({"Switch Workspace", "workspace", false, false});
    ctx_items_.push_back({"Log Out Lunar DE", "exit", true, true});
}

void Panel::handle_context_menu_click(int16_t x, int16_t y) {
    (void)x;
    if (y < 6) return;
    const int idx = (y - 6) / kCtxRowH;
    if (idx < 0 || static_cast<size_t>(idx) >= ctx_items_.size()) return;

    const std::string act = ctx_items_[idx].action;
    const DesktopCtxHint hint = ctx_desktop_hint_;
    const TaskbarCtxTarget tb_target = taskbar_ctx_target_;
    taskbar_ctx_target_ = TaskbarCtxTarget{};
    const std::string action_tool = shell_single_quote(resolve_lunar_tool("lunar-desktop-action"));

    if (act == "tb_start") {
        close_popup();
        if (tb_target.has_app) {
            if (tb_target.app.id == "zorin-appearance.desktop") {
                open_popup(PopupKind::Appearance);
            } else {
                AppRegistry::launch_app(tb_target.app);
            }
        }
    } else if (act == "tb_focus") {
        close_popup();
        if (tb_target.window != XCB_WINDOW_NONE) {
            send_activate_window(tb_target.window);
        }
    } else if (act == "tb_toggle_pin") {
        close_popup();
        if (tb_target.has_app) {
            toggle_taskbar_pin(app_registry_, tb_target.app);
            reload_pins();
        }
    } else if (act == "tb_scripts") {
        close_popup();
        const std::string tool = resolve_lunar_tool("lunar-settings");
        if (has_lunar_tool(tool)) {
            const std::string cmd = shell_single_quote(tool) + " --page scripts";
            spawn_command(cmd.c_str());
        } else {
            spawn_lunar_settings();
        }
    } else if (act == "tb_close_all") {
        close_popup();
        const auto wins = collect_matching_windows_for_ctx(tb_target);
        for (xcb_window_t w : wins) {
            send_close_window(w);
        }
    } else if (act == "apps") {
        open_popup(PopupKind::AppMenu);
    } else if (act == "wallpaper") {
        open_popup(PopupKind::WallpaperPicker);
    } else if (act == "widgets") {
        close_popup();
        const std::string tool = resolve_lunar_tool("lunar-settings");
        if (has_lunar_tool(tool)) {
            const std::string cmd = shell_single_quote(tool) + " --page widgets";
            spawn_command(cmd.c_str());
        } else {
            spawn_lunar_settings();
        }
    } else if (act == "appearance") {
        open_popup(PopupKind::Appearance);
    } else if (act == "settings") {
        close_popup();
        spawn_lunar_settings();
    } else if (act == "displays") {
        close_popup();
        spawn_display_settings();
    } else if (act == "terminal") {
        close_popup();
        spawn_terminal();
    } else if (act == "terminal_desktop") {
        close_popup();
        const std::string ddir = resolve_desktop_dir();
        if (!ddir.empty()) {
            const std::string lterm = resolve_lunar_tool("lunar-terminal");
            const std::string cmd = has_lunar_tool(lterm)
                ? (shell_single_quote(lterm) + " --workdir " + shell_single_quote(ddir))
                : ("cd " + shell_single_quote(ddir) + " && x-terminal-emulator");
            spawn_command(cmd.c_str());
        } else {
            spawn_terminal();
        }
    } else if (act == "open_desktop") {
        close_popup();
        const std::string cmd = action_tool + " open-desktop";
        spawn_command(cmd.c_str());
    } else if (act == "new_folder" || act == "new_file") {
        close_popup();
        std::string cmd = action_tool + (act == "new_folder" ? " new-folder" : " new-file");
        if (hint.valid && hint.col >= 0 && hint.row >= 0 && !hint.has_item) {
            cmd += " --col " + std::to_string(hint.col) + " --row " + std::to_string(hint.row);
        }
        spawn_command(cmd.c_str());
    } else if (act == "rename_item") {
        close_popup();
        if (!hint.path.empty()) {
            const std::string cmd = action_tool + " rename --path " + shell_single_quote(hint.path);
            spawn_command(cmd.c_str());
        }
    } else if (act == "delete_item") {
        close_popup();
        if (!hint.path.empty()) {
            const std::string cmd = action_tool + " delete --path " + shell_single_quote(hint.path);
            spawn_command(cmd.c_str());
        }
    } else if (act == "open_item") {
        close_popup();
        const auto items = load_desktop_items(app_registry_);
        for (const auto& di : items) {
            if (di.key == hint.key) {
                if ((di.kind == DesktopItemKind::PinnedApp || di.kind == DesktopItemKind::DesktopEntry) &&
                    di.app.id == "zorin-appearance.desktop") {
                    open_popup(PopupKind::Appearance);
                } else {
                    open_desktop_item(di);
                }
                break;
            }
        }
    } else if (act == "desktop_toggle_pin_app") {
        close_popup();
        for (const auto& app : app_registry_.apps()) {
            if (app.id == hint.app_id) {
                toggle_taskbar_pin(app_registry_, app);
                reload_pins();
                break;
            }
        }
    } else if (act == "desktop_toggle_pin_path") {
        close_popup();
        if (!hint.path.empty()) {
            const std::string cmd = action_tool + " toggle-pin-taskbar --path " + shell_single_quote(hint.path);
            spawn_command(cmd.c_str());
        }
    } else if (act == "unpin_desktop_app") {
        close_popup();
        for (const auto& app : app_registry_.apps()) {
            if (app.id == hint.app_id) {
                toggle_desktop_icon(app_registry_, app);
                send_wm_reload_desktop_icons();
                break;
            }
        }
    } else if (act == "workspace") {
        close_popup();
        send_switch_desktop((current_desktop_ + 1) % num_desktops_);
    } else if (act == "exit") {
        close_popup();
        send_wm_exit();
    }
}

void Panel::refresh_quick_status() {
    if (!quick_async_ || quick_async_->pending.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const std::shared_ptr<QuickAsyncState> state = quick_async_;
    const uint64_t req_gen = state->gen.load(std::memory_order_acquire);
    std::thread([state, req_gen]() {
        QuickStatus qs;
        FILE* pipe = popen(
            "{ printf '%s\\n' \"$(timeout 2 pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null | grep -oE '[0-9]+%' | head -n1 | tr -d '%')\";"
            "  printf '%s\\n' \"$(timeout 2 pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null | head -n1)\";"
            "  printf '%s\\n' \"$(timeout 2 nmcli radio wifi 2>/dev/null | head -n1)\";"
            "  printf '%s\\n' \"$(timeout 2 nmcli -t -f ACTIVE,SSID dev wifi 2>/dev/null | grep -m1 '^yes:')\";"
            "  printf '%s\\n' \"$(timeout 2 playerctl metadata --format '{{status}}\x1f" "{{playerName}}\x1f" "{{title}}\x1f" "{{artist}}' 2>/dev/null | head -n1)\";"
            "}",
            "re");
        std::array<std::string, 5> lines{};
        if (pipe) {
            for (int i = 0; i < 5; ++i) {
                std::string line;
                int ch = 0;
                bool got_any = false;
                while ((ch = std::fgetc(pipe)) != EOF) {
                    got_any = true;
                    if (ch == '\n') break;
                    if (line.size() < 4096) {
                        line.push_back(static_cast<char>(ch));
                    }
                }
                if (!got_any) break;
                while (!line.empty() && line.back() == '\r') line.pop_back();
                lines[i] = std::move(line);
            }
            pclose(pipe);
        }

        if (!lines[0].empty()) {
            qs.volume_pct = std::clamp(std::atoi(lines[0].c_str()), 0, 100);
        }
        qs.muted = (lines[1].find("yes") != std::string::npos);

        qs.wifi_enabled = (lines[2] != "disabled");
        if (lines[3].rfind("yes:", 0) == 0) {
            std::string ssid;
            ssid.reserve(lines[3].size() - 4);
            for (size_t i = 4; i < lines[3].size(); ++i) {
                if (lines[3][i] == '\\' && i + 1 < lines[3].size()) {
                    ssid.push_back(lines[3][++i]);
                } else {
                    ssid.push_back(lines[3][i]);
                }
            }
            qs.wifi_connected = true;
            qs.wifi_name = ssid.empty() ? "Connected" : std::move(ssid);
        } else {
            qs.wifi_connected = false;
            qs.wifi_name = qs.wifi_enabled ? "Disconnected" : "Wi-Fi Off";
        }

        if (!lines[4].empty()) {
            const size_t p1 = lines[4].find('\x1f');
            const size_t p2 = (p1 == std::string::npos) ? std::string::npos : lines[4].find('\x1f', p1 + 1);
            const size_t p3 = (p2 == std::string::npos) ? std::string::npos : lines[4].find('\x1f', p2 + 1);
            if (p1 != std::string::npos && p2 != std::string::npos && p3 != std::string::npos) {
                const std::string st = lines[4].substr(0, p1);
                qs.media_player = lines[4].substr(p1 + 1, p2 - p1 - 1);
                qs.media_title = lines[4].substr(p2 + 1, p3 - p2 - 1);
                qs.media_artist = lines[4].substr(p3 + 1);
                qs.media_playing = (st == "Playing");
                qs.media_active = (st == "Playing" || st == "Paused" || !qs.media_title.empty());
            }
        }

        qs.power_label = "AC Power";
        std::error_code ec;
        if (std::filesystem::exists("/sys/class/power_supply", ec)) {
            for (const auto& entry : std::filesystem::directory_iterator("/sys/class/power_supply", ec)) {
                const std::string fname = entry.path().filename().string();
                if (fname.rfind("BAT", 0) == 0) {
                    std::ifstream cap(entry.path() / "capacity");
                    int pct = 0;
                    if (cap >> pct) {
                        qs.power_label = "Battery " + std::to_string(pct) + "%";
                    }
                    break;
                }
            }
        }

        std::vector<AppAudioStream> streams;
        if (FILE* spipe = popen("timeout 2 pactl list sink-inputs 2>/dev/null", "re")) {
            AppAudioStream cur;
            std::string app_name;
            std::string media_name;
            auto flush_cur = [&]() {
                if (cur.index >= 0) {
                    cur.name = !app_name.empty()
                                   ? app_name
                                   : (!media_name.empty() ? media_name
                                                          : ("App #" + std::to_string(cur.index)));
                    streams.push_back(std::move(cur));
                }
                cur = AppAudioStream{};
                app_name.clear();
                media_name.clear();
            };

            auto extract_quoted = [](const std::string& ln) -> std::string {
                const size_t q1 = ln.find('"');
                if (q1 == std::string::npos) return {};
                const size_t q2 = ln.rfind('"');
                if (q2 == std::string::npos || q2 <= q1) return {};
                return ln.substr(q1 + 1, q2 - q1 - 1);
            };

            char lbuf[512];
            while (std::fgets(lbuf, sizeof(lbuf), spipe)) {
                std::string ln(lbuf);
                while (!ln.empty() && (ln.back() == '\n' || ln.back() == '\r')) ln.pop_back();
                const std::string tln = trim_copy(ln);
                if (tln.rfind("Sink Input #", 0) == 0) {
                    flush_cur();
                    cur.index = std::atoi(tln.c_str() + 12);
                    cur.volume = 100;
                    cur.muted = false;
                } else if (cur.index >= 0) {
                    if (tln.rfind("Mute:", 0) == 0) {
                        cur.muted = (tln.find("yes") != std::string::npos);
                    } else if (tln.rfind("Volume:", 0) == 0) {
                        const size_t pct_pos = tln.find('%');
                        if (pct_pos != std::string::npos && pct_pos > 0) {
                            size_t dstart = pct_pos;
                            while (dstart > 0 &&
                                   std::isdigit(static_cast<unsigned char>(tln[dstart - 1]))) {
                                --dstart;
                            }
                            if (dstart < pct_pos) {
                                cur.volume = std::clamp(
                                    std::atoi(tln.substr(dstart, pct_pos - dstart).c_str()), 0, 100);
                            }
                        }
                    } else if (tln.rfind("application.name =", 0) == 0) {
                        const std::string v = extract_quoted(tln);
                        if (!v.empty()) app_name = v;
                    } else if (tln.rfind("media.name =", 0) == 0) {
                        const std::string v = extract_quoted(tln);
                        if (!v.empty()) media_name = v;
                    }
                }
            }
            flush_cur();
            pclose(spipe);
        }

        {
            std::lock_guard<std::mutex> lk(state->mtx);
            state->result = std::move(qs);
            state->streams = std::move(streams);
            state->result_gen = req_gen;
        }
        state->ready.store(true, std::memory_order_release);
        state->pending.store(false, std::memory_order_release);
    }).detach();
}

void Panel::set_system_volume(int pct) {
    if (quick_async_) quick_async_->gen.fetch_add(1, std::memory_order_acq_rel);
    quick_status_.volume_pct = std::clamp(pct, 0, 100);
    const std::string pct_arg = std::to_string(quick_status_.volume_pct) + "%";
    spawn_argv_detached({"pactl", "set-sink-volume", "@DEFAULT_SINK@", pct_arg.c_str(), nullptr});
}

void Panel::toggle_system_mute() {
    if (quick_async_) quick_async_->gen.fetch_add(1, std::memory_order_acq_rel);
    quick_status_.muted = !quick_status_.muted;
    spawn_argv_detached({"pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle", nullptr});
}

void Panel::set_app_stream_volume(size_t stream_pos, int pct) {
    if (stream_pos >= app_audio_streams_.size()) return;
    if (quick_async_) quick_async_->gen.fetch_add(1, std::memory_order_acq_rel);
    auto& st = app_audio_streams_[stream_pos];
    st.volume = std::clamp(pct, 0, 100);
    const std::string idx_arg = std::to_string(st.index);
    const std::string pct_arg = std::to_string(st.volume) + "%";
    spawn_argv_detached({"pactl", "set-sink-input-volume", idx_arg.c_str(), pct_arg.c_str(), nullptr});
    popup_dirty_ = true;
}

void Panel::toggle_app_stream_mute(size_t stream_pos) {
    if (stream_pos >= app_audio_streams_.size()) return;
    if (quick_async_) quick_async_->gen.fetch_add(1, std::memory_order_acq_rel);
    auto& st = app_audio_streams_[stream_pos];
    st.muted = !st.muted;
    const std::string idx_arg = std::to_string(st.index);
    spawn_argv_detached({"pactl", "set-sink-input-mute", idx_arg.c_str(), "toggle", nullptr});
    popup_dirty_ = true;
}

void Panel::resize_quick_settings_for_mixer() {
    if (popup_kind_ != PopupKind::QuickSettings || !conn_ || popup_win_ == XCB_WINDOW_NONE) return;
    const int vis_streams = std::min<int>(static_cast<int>(app_audio_streams_.size()), kMaxMixerStreams);
    const int extra_mixer_h = (vis_streams > 0) ? (26 + vis_streams * kMixerRowH + 8) : 0;
    const int max_qs_h = std::max<int>(kQuickH, static_cast<int>(screen_height_) - static_cast<int>(height_) - 20);
    const uint16_t target_h = static_cast<uint16_t>(std::min<int>(kQuickH + extra_mixer_h, max_qs_h));
    if (target_h == popup_h_) return;

    popup_h_ = target_h;
    const bool is_bottom = is_bottom_bar();
    const int gap_y = is_floating_dock() ? 8 : 6;
    const int16_t px = static_cast<int16_t>(panel_x_ + std::max<int>(8, static_cast<int>(width_) - popup_w_ - 10));
    const int16_t py = is_bottom
                           ? static_cast<int16_t>(panel_y_ - popup_h_ - gap_y)
                           : static_cast<int16_t>(panel_y_ + height_ + gap_y);

    if (popup_backbuf_ != XCB_PIXMAP_NONE) {
        xcb_free_pixmap(conn_, popup_backbuf_);
    }
    popup_backbuf_ = xcb_generate_id(conn_);
    xcb_create_pixmap(conn_, popup_depth_, popup_backbuf_, popup_win_, popup_w_, popup_h_);
    popup_backbuf_w_ = popup_w_;
    popup_backbuf_h_ = popup_h_;
    popup_canvas_.width = popup_w_;
    popup_canvas_.height = popup_h_;
    popup_canvas_.pixels.assign(static_cast<size_t>(popup_w_) * popup_h_, 0x161a22);

    const uint32_t vals[] = {
        static_cast<uint32_t>(static_cast<int32_t>(px)),
        static_cast<uint32_t>(static_cast<int32_t>(py)),
        popup_w_,
        popup_h_
    };
    xcb_configure_window(conn_, popup_win_,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                             XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                         vals);
    if (!compositor_active_) {
        apply_rounded_shape(conn_, popup_win_, popup_w_, popup_h_, 12, 0);
        popup_has_xshape_ = true;
    }
    xcb_flush(conn_);
}

void Panel::toggle_wifi() {
    if (quick_async_) quick_async_->gen.fetch_add(1, std::memory_order_acq_rel);
    const bool next_on = !quick_status_.wifi_enabled;
    quick_status_.wifi_enabled = next_on;
    if (!next_on) {
        quick_status_.wifi_connected = false;
        quick_status_.wifi_name = "Wi-Fi Off";
        spawn_argv_detached({"nmcli", "radio", "wifi", "off", nullptr});
    } else {
        quick_status_.wifi_name = "Connecting...";
        spawn_argv_detached({"nmcli", "radio", "wifi", "on", nullptr});
    }
}

void Panel::redraw_popup() {
    if (popup_kind_ == PopupKind::None || popup_backbuf_ == XCB_PIXMAP_NONE) return;

    if (popup_kind_ == PopupKind::GnomeAppGrid) {
        draw_gnome_app_grid();
    } else {
        std::fill(popup_canvas_.pixels.begin(), popup_canvas_.pixels.end(), 0x161a22);

        if (popup_kind_ == PopupKind::AppMenu) {
            draw_app_menu();
        } else if (popup_kind_ == PopupKind::QuickSettings) {
            draw_quick_settings();
        } else if (popup_kind_ == PopupKind::ContextMenu) {
            draw_context_menu();
        } else if (popup_kind_ == PopupKind::WallpaperPicker) {
            draw_wallpaper_picker();
        } else if (popup_kind_ == PopupKind::GeminiLive) {
            draw_gemini_live();
        } else if (popup_kind_ == PopupKind::BackgroundApps) {
            draw_background_apps();
        } else if (popup_kind_ == PopupKind::NotificationCenter) {
            draw_notification_center();
        } else if (popup_kind_ == PopupKind::Appearance) {
            draw_appearance();
        } else if (popup_kind_ == PopupKind::RunDialog) {
            draw_run_dialog();
        } else if (popup_kind_ == PopupKind::RunHelp) {
            draw_run_help();
        } else if (popup_kind_ == PopupKind::PowerMenu) {
            draw_power_menu();
        } else if (popup_kind_ == PopupKind::SystemTray) {
            draw_system_tray();
        }

        stroke_rounded_rect_aa(popup_canvas_, 0.5f, 0.5f,
                               static_cast<float>(popup_w_ - 1),
                               static_cast<float>(popup_h_ - 1),
                               11.5f, 1.0f, 0x334155, 0.85f);
    }

    if (popup_depth_ == 32) {
        const bool use_glass =
            (popup_kind_ == PopupKind::GnomeAppGrid && gnome_live_glass_active_);
        fill_argb32_premul_buffer(popup_canvas_.pixels, popup_argb_buf_, use_glass,
                                  0x080c16u, 148);
        popup_shm_.upload_subrect(conn_, screen_, popup_backbuf_, popup_gc_,
                                  popup_w_, popup_h_, 0, 0, 0, 0, popup_w_, popup_h_,
                                  popup_argb_buf_, popup_depth_);
    } else {
        popup_shm_.upload(conn_, screen_, popup_backbuf_, popup_gc_,
                          popup_w_, popup_h_, popup_canvas_.pixels);
    }
    xcb_copy_area(conn_, popup_backbuf_, popup_win_, popup_gc_, 0, 0, 0, 0, popup_w_, popup_h_);
}

void Panel::draw_app_menu() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);

    // Subtle glass header backdrop + hairline divider above app grid
    fill_rect_alpha(popup_canvas_, 0, 0, popup_w_, kGridTopY - 4, 0xffffff, 0.025f);
    fill_rect_alpha(popup_canvas_, kAppPadX, kGridTopY - 4,
                    popup_w_ - 2 * kAppPadX, 1, 0xffffff, 0.08f);

    // Search input bar (leave room on right for Close 'X' button)
    const int search_w = popup_w_ - 2 * kAppPadX - 36;
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kAppPadX), static_cast<float>(kSearchBoxY),
                         static_cast<float>(search_w), static_cast<float>(kSearchBoxH),
                         9.0f, 0x202736, 1.0f);
    stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(kAppPadX) + 0.5f,
                           static_cast<float>(kSearchBoxY) + 0.5f,
                           static_cast<float>(search_w - 1), static_cast<float>(kSearchBoxH - 1),
                           8.5f, 1.0f,
                           !search_query_.empty() ? acc : 0x334155,
                           !search_query_.empty() ? 0.85f : 0.65f);

    // Magnifier icon inside search box
    stroke_circle_aa(popup_canvas_, kAppPadX + 16.0f, kSearchBoxY + 15.0f, 5.0f, 1.6f,
                     !search_query_.empty() ? acc : 0x9ca3af, 0.95f);
    draw_line_aa(popup_canvas_, kAppPadX + 19.5f, kSearchBoxY + 18.5f,
                 kAppPadX + 23.5f, kSearchBoxY + 22.5f, 1.8f,
                 !search_query_.empty() ? acc : 0x9ca3af, 0.95f);

    if (search_query_.empty()) {
        f_reg.draw_text(popup_canvas_, kAppPadX + 34, kSearchBoxY + 22,
                        "Search apps, math, units, windows, :emoji, ?ask...", 13, 0x9ca3af);
    } else {
        const std::string q_disp = ellipsize(f_bold, search_query_ + "|", 13, search_w - 110);
        f_bold.draw_text(popup_canvas_, kAppPadX + 34, kSearchBoxY + 22, q_disp, 13, 0xf3f4f6);
    }

    const std::string count_str = std::to_string(filtered_app_indices_.size()) + " apps";
    const int cw_count = f_reg.measure_text(count_str, 11);
    const int count_right = search_query_.empty() ? (kAppPadX + search_w - 12)
                                                  : (kAppPadX + search_w - 34);
    f_reg.draw_text(popup_canvas_, count_right - cw_count,
                    kSearchBoxY + 21, count_str, 11, 0x9ca3af);

    // Clickable 'x' clear pill when search query is non-empty
    if (!search_query_.empty()) {
        const float clr_x = static_cast<float>(kAppPadX + search_w - 15);
        const float clr_y = static_cast<float>(kSearchBoxY) + static_cast<float>(kSearchBoxH) * 0.5f;
        const bool clr_hov = (last_popup_hover_id_ == 401);
        fill_circle_aa(popup_canvas_, clr_x, clr_y, 9.5f, clr_hov ? 0x475569 : 0x2b3446, 1.0f);
        draw_line_aa(popup_canvas_, clr_x - 3.0f, clr_y - 3.0f, clr_x + 3.0f, clr_y + 3.0f,
                     1.4f, 0xe2e8f0, 0.95f);
        draw_line_aa(popup_canvas_, clr_x + 3.0f, clr_y - 3.0f, clr_x - 3.0f, clr_y + 3.0f,
                     1.4f, 0xe2e8f0, 0.95f);
    }

    // Top-right Close (X) button
    {
        const float cx = static_cast<float>(popup_w_ - kAppPadX - 13);
        const float cy = static_cast<float>(kSearchBoxY + kSearchBoxH / 2);
        const bool hov = (last_popup_hover_id_ == 100);
        fill_circle_aa(popup_canvas_, cx, cy, 13.0f, hov ? 0xef4444 : 0x262d3b, 1.0f);
        const uint32_t xcol = hov ? 0xffffff : 0xcbd5e1;
        draw_line_aa(popup_canvas_, cx - 4.0f, cy - 4.0f, cx + 4.0f, cy + 4.0f, 1.6f, xcol, 0.95f);
        draw_line_aa(popup_canvas_, cx + 4.0f, cy - 4.0f, cx - 4.0f, cy + 4.0f, 1.6f, xcol, 0.95f);
    }

    // Category filter chips
    int cx = kAppPadX;
    for (const char* cat : kCategories) {
        const bool is_active = (active_category_ == cat);
        const int chip_w = f_bold.measure_text(cat, 11) + 18;
        if (cx + chip_w > popup_w_ - kAppPadX) break;
        const bool chip_hov = (popup_hover_y_ >= kCatRowY && popup_hover_y_ <= kCatRowY + kCatRowH &&
                               popup_hover_x_ >= cx && popup_hover_x_ <= cx + chip_w);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(cx), static_cast<float>(kCatRowY),
                             static_cast<float>(chip_w), static_cast<float>(kCatRowH),
                             13.0f, is_active ? acc_fill : (chip_hov ? 0x2b3447 : 0x202736), 1.0f);
        f_bold.draw_text(popup_canvas_, cx + 9, kCatRowY + 17, cat, 11,
                         is_active ? 0xffffff : 0xcbd5e1);
        cx += chip_w + 6;
    }

    // Unified Smart Command Palette top section (when search_query_ has smart hits)
    const int pal_count = std::min<int>(static_cast<int>(palette_items_.size()), kMaxPaletteItems);
    const int pal_section_h = (pal_count > 0) ? (pal_count * kPaletteRowH + 10) : 0;
    const int grid_top_y = kGridTopY + pal_section_h;
    const int vis_app_rows = std::max(1, (static_cast<int>(popup_h_) - 38 - grid_top_y) / kCellH);

    if (pal_count > 0) {
        const int row_w = popup_w_ - 2 * kAppPadX;
        for (int i = 0; i < pal_count; ++i) {
            const auto& item = palette_items_[i];
            const int ry = kGridTopY + i * kPaletteRowH;
            const bool hov = (last_popup_hover_id_ == 500 + i);
            const bool sel = (selected_palette_pos_ == i);
            const bool is_math_or_unit = (item.kind == "calc" || item.kind == "unit");

            uint32_t bg = (hov || sel) ? 0x28354b : (is_math_or_unit ? 0x1e2c3e : 0x1e2534);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kAppPadX),
                                 static_cast<float>(ry + 2),
                                 static_cast<float>(row_w),
                                 static_cast<float>(kPaletteRowH - 4),
                                 8.0f, bg, 1.0f);
            if (hov || sel || is_math_or_unit) {
                stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(kAppPadX) + 0.5f,
                                       static_cast<float>(ry) + 2.5f,
                                       static_cast<float>(row_w - 1),
                                       static_cast<float>(kPaletteRowH - 5),
                                       8.0f, 1.0f, (hov || sel) ? acc : 0x3b82f6,
                                       (hov || sel) ? 0.90f : 0.45f);
            }

            uint32_t badge_bg = acc_fill;
            if (item.kind == "calc" || item.kind == "unit") badge_bg = 0x10b981;
            else if (item.kind == "window") badge_bg = 0x3b82f6;
            else if (item.kind == "gemini") badge_bg = 0x8b5cf6;
            else if (item.kind == "gamemode") badge_bg = 0xf59e0b;
            else if (item.kind == "sync") badge_bg = 0x06b6d4;
            else if (item.kind == "script") badge_bg = 0xec4899;

            const int badge_w = std::max(38, f_bold.measure_text(item.badge, 10) + 14);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kAppPadX + 8),
                                 static_cast<float>(ry + 7),
                                 static_cast<float>(badge_w), 20.0f, 6.0f, badge_bg, 0.92f);
            const int bw_txt = f_bold.measure_text(item.badge, 10);
            f_bold.draw_text(popup_canvas_, kAppPadX + 8 + (badge_w - bw_txt) / 2,
                             ry + 21, item.badge, 10, 0xffffff);

            const int title_x = kAppPadX + 16 + badge_w;
            const int sub_w = item.subtitle.empty() ? 0 : std::min(220, f_reg.measure_text(item.subtitle, 10) + 12);
            const int max_title_w = std::max(80, row_w - (title_x - kAppPadX) - sub_w - 14);
            f_bold.draw_text(popup_canvas_, title_x, ry + 21,
                             ellipsize(f_bold, item.title, 12, max_title_w), 12,
                             is_math_or_unit ? 0x6ee7b7 : 0xf8fafc);

            if (!item.subtitle.empty()) {
                const std::string sub_el = ellipsize(f_reg, item.subtitle, 10, 210);
                const int sw = f_reg.measure_text(sub_el, 10);
                f_reg.draw_text(popup_canvas_, kAppPadX + row_w - 10 - sw, ry + 20,
                                sub_el, 10, 0x94a3b8);
            }
        }
        fill_rect_alpha(popup_canvas_, kAppPadX, grid_top_y - 5,
                        popup_w_ - 2 * kAppPadX, 1, 0xffffff, 0.08f);
    }

    // 4xN App Grid
    int hovered_app_idx = -1;
    const int start_idx = app_scroll_row_ * kAppCols;
    for (int r = 0; r < vis_app_rows; ++r) {
        for (int c = 0; c < kAppCols; ++c) {
            const int idx = start_idx + r * kAppCols + c;
            if (idx < 0 || static_cast<size_t>(idx) >= filtered_app_indices_.size()) break;

            const int tx = kAppPadX + c * kCellW;
            const int ty = grid_top_y + r * kCellH;
            const bool hovered = (popup_hover_x_ >= tx && popup_hover_x_ < tx + kCellW &&
                                  popup_hover_y_ >= ty && popup_hover_y_ < ty + kCellH);
            const bool selected = (selected_palette_pos_ < 0 && idx == selected_app_pos_);
            if (hovered) hovered_app_idx = idx;

            const DesktopApp& app = app_registry_.apps()[filtered_app_indices_[idx]];
            const bool pinned_desktop = is_on_desktop(desktop_icons_, app.id);
            const bool pinned_bar = is_on_desktop(taskbar_pins_, app.id);

            if (hovered || selected) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tx + 4),
                                     static_cast<float>(ty + 4),
                                     static_cast<float>(kCellW - 8),
                                     static_cast<float>(kCellH - 8),
                                     10.0f, hovered ? 0x293448 : 0x202837, 1.0f);
                stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(tx + 4.5f),
                                       static_cast<float>(ty + 4.5f),
                                       static_cast<float>(kCellW - 9),
                                       static_cast<float>(kCellH - 9),
                                       10.0f, 1.0f, hovered ? acc : 0x475569, 0.88f);
            } else {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tx + 4),
                                     static_cast<float>(ty + 4),
                                     static_cast<float>(kCellW - 8),
                                     static_cast<float>(kCellH - 8),
                                     10.0f, 0xffffff, 0.025f);
            }

            if (pinned_bar) {
                fill_circle_aa(popup_canvas_, static_cast<float>(tx + 14),
                               static_cast<float>(ty + 14), 3.8f, 0x34d399, 0.95f);
            }
            if (pinned_desktop) {
                fill_circle_aa(popup_canvas_, static_cast<float>(tx + kCellW - 14),
                               static_cast<float>(ty + 14), 3.8f, acc, 0.95f);
            }

            const int icon_x = tx + (kCellW - kIconSize) / 2;
            const int icon_y = ty + 10;
            fill_circle_aa(popup_canvas_,
                           static_cast<float>(icon_x) + static_cast<float>(kIconSize) * 0.5f,
                           static_cast<float>(icon_y) + static_cast<float>(kIconSize) * 0.5f,
                           static_cast<float>(kIconSize) * 0.56f,
                           0xffffff, hovered ? 0.11f : 0.045f);
            app_registry_.draw_app_icon(popup_canvas_, app, icon_x, icon_y, kIconSize, f_bold);

            const auto lines = f_reg.wrap_text_lines(app.name, 11, kCellW - 14, 2);
            int line_y = (lines.size() > 1) ? (ty + 70) : (ty + 74);
            for (const auto& ln : lines) {
                const int lw = f_reg.measure_text(ln, 11);
                f_reg.draw_text(popup_canvas_, tx + (kCellW - lw) / 2, line_y, ln, 11, 0xf1f5f9);
                line_y += 13;
            }
        }
    }

    // Scroll indicator on right edge
    const int total_rows = static_cast<int>(
        (filtered_app_indices_.size() + kAppCols - 1) / kAppCols);
    if (total_rows > vis_app_rows) {
        const float track_h = static_cast<float>(vis_app_rows * kCellH - 12);
        const float thumb_h = std::max(28.0f, track_h * (static_cast<float>(vis_app_rows) / total_rows));
        const float max_scroll = static_cast<float>(total_rows - vis_app_rows);
        const float thumb_y = static_cast<float>(grid_top_y + 6) +
                              (track_h - thumb_h) * (static_cast<float>(app_scroll_row_) / max_scroll);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 10),
                             thumb_y, 4.0f, thumb_h, 2.0f, 0x64748b, 0.85f);
    }

    // Footer bar + Settings pill + All Apps Grid pill
    fill_rect_alpha(popup_canvas_, kAppPadX, popup_h_ - 34, popup_w_ - 2 * kAppPadX, 1, 0xffffff, 0.07f);

    const int set_btn_w = 84;
    const int set_btn_x = popup_w_ - kAppPadX - 194;
    const int set_btn_y = popup_h_ - 27;
    const bool set_btn_hov = (last_popup_hover_id_ == 402);
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(set_btn_x), static_cast<float>(set_btn_y),
                         static_cast<float>(set_btn_w), 21.0f, 10.5f,
                         set_btn_hov ? 0x334155 : 0x202736, 1.0f);
    stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(set_btn_x) + 0.5f,
                           static_cast<float>(set_btn_y) + 0.5f,
                           static_cast<float>(set_btn_w - 1), 20.0f, 10.0f, 1.0f,
                           set_btn_hov ? acc : 0x334155, 0.9f);
    const std::string sb_lbl = "Settings";
    const int sb_tw = f_bold.measure_text(sb_lbl, 10);
    f_bold.draw_text(popup_canvas_, set_btn_x + (set_btn_w - sb_tw) / 2, set_btn_y + 14,
                     sb_lbl, 10, set_btn_hov ? 0xffffff : 0xcbd5e1);

    const int grid_btn_w = 104;
    const int grid_btn_x = popup_w_ - kAppPadX - grid_btn_w;
    const int grid_btn_y = popup_h_ - 27;
    const bool grid_btn_hov = (last_popup_hover_id_ == 400);
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(grid_btn_x), static_cast<float>(grid_btn_y),
                         static_cast<float>(grid_btn_w), 21.0f, 10.5f,
                         grid_btn_hov ? acc_fill : 0x222938, 1.0f);
    stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(grid_btn_x) + 0.5f,
                           static_cast<float>(grid_btn_y) + 0.5f,
                           static_cast<float>(grid_btn_w - 1), 20.0f, 10.0f, 1.0f,
                           grid_btn_hov ? acc : 0x334155, 0.9f);
    const std::string gb_lbl = "All Apps Grid";
    const int gb_tw = f_bold.measure_text(gb_lbl, 10);
    f_bold.draw_text(popup_canvas_, grid_btn_x + (grid_btn_w - gb_tw) / 2, grid_btn_y + 14,
                     gb_lbl, 10, grid_btn_hov ? 0xffffff : 0x93c5fd);

    const int max_footer_w = std::max(80, set_btn_x - kAppPadX - 10);
    std::string footer = "Left: Launch  |  Right: Desktop  |  Middle: Pin";
    const int inspect_idx = (hovered_app_idx >= 0) ? hovered_app_idx : selected_app_pos_;
    if (inspect_idx >= 0 && static_cast<size_t>(inspect_idx) < filtered_app_indices_.size()) {
        const DesktopApp& happ = app_registry_.apps()[filtered_app_indices_[inspect_idx]];
        if (!happ.comment.empty()) {
            footer = ellipsize(f_reg, happ.name + " - " + happ.comment, 11, max_footer_w);
        }
    }
    footer = ellipsize(f_reg, footer, 11, max_footer_w);
    f_reg.draw_text(popup_canvas_, kAppPadX, popup_h_ - 12, footer, 11, 0x94a3b8);
}

void Panel::draw_gnome_app_grid_page(const GnomeLayout& gl, int page, int offset_x,
                                     int y_shift, int clip_x0, int clip_x1) {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);

    const int n_apps = static_cast<int>(filtered_app_indices_.size());
    const int start_idx = page * gl.per_page;
    for (int r = 0; r < gl.rows; ++r) {
        for (int c = 0; c < gl.cols; ++c) {
            const int idx = start_idx + r * gl.cols + c;
            if (idx < 0 || idx >= n_apps) return;

            const int tx = gl.grid_x + c * gl.cell_w + offset_x;
            const int ty = gl.grid_y + r * gl.cell_h + y_shift;
            if (tx + gl.cell_w <= clip_x0 || tx >= clip_x1) continue;

            const bool hovered = (offset_x == 0 &&
                                  popup_hover_x_ >= tx && popup_hover_x_ < tx + gl.cell_w &&
                                  popup_hover_y_ >= ty && popup_hover_y_ < ty + gl.cell_h);
            const bool selected = (idx == selected_app_pos_);
            const DesktopApp& app = app_registry_.apps()[filtered_app_indices_[idx]];
            const bool pinned_bar = is_on_desktop(taskbar_pins_, app.id);
            const bool pinned_desktop = is_on_desktop(desktop_icons_, app.id);

            const int card_pad = 6;
            const int card_w = gl.cell_w - 2 * card_pad;
            const int card_h = gl.cell_h - 2 * card_pad;
            fill_rounded_rect_aa(popup_canvas_,
                                 static_cast<float>(tx + card_pad),
                                 static_cast<float>(ty + card_pad),
                                 static_cast<float>(card_w),
                                 static_cast<float>(card_h),
                                 18.0f, 0xffffff, hovered ? 0.16f : (selected ? 0.10f : 0.04f));
            if (hovered || selected) {
                stroke_rounded_rect_aa(popup_canvas_,
                                       static_cast<float>(tx + card_pad) + 0.5f,
                                       static_cast<float>(ty + card_pad) + 0.5f,
                                       static_cast<float>(card_w - 1),
                                       static_cast<float>(card_h - 1),
                                       18.0f, 1.1f,
                                       hovered ? acc : 0x64748b,
                                       hovered ? 0.78f : 0.45f);
            } else {
                stroke_rounded_rect_aa(popup_canvas_,
                                       static_cast<float>(tx + card_pad) + 0.5f,
                                       static_cast<float>(ty + card_pad) + 0.5f,
                                       static_cast<float>(card_w - 1),
                                       static_cast<float>(card_h - 1),
                                       18.0f, 1.0f, 0xffffff, 0.06f);
            }

            if (pinned_bar) {
                fill_circle_aa(popup_canvas_, static_cast<float>(tx + card_pad + 12),
                               static_cast<float>(ty + card_pad + 12), 3.6f, 0x34d399, 0.95f);
            }
            if (pinned_desktop) {
                fill_circle_aa(popup_canvas_, static_cast<float>(tx + gl.cell_w - card_pad - 12),
                               static_cast<float>(ty + card_pad + 12), 3.6f, acc, 0.95f);
            }

            const int icon_x = tx + (gl.cell_w - gl.icon_sz) / 2;
            const int icon_y = ty + (gl.cell_h >= 148 ? 16 : 13) - (hovered ? 3 : 0);
            fill_circle_aa(popup_canvas_,
                           static_cast<float>(icon_x) + static_cast<float>(gl.icon_sz) * 0.5f,
                           static_cast<float>(icon_y) + static_cast<float>(gl.icon_sz) * 0.5f,
                           static_cast<float>(gl.icon_sz) * 0.55f,
                           0xffffff, hovered ? 0.12f : 0.045f);
            app_registry_.draw_app_icon(popup_canvas_, app, icon_x, icon_y, gl.icon_sz, f_bold);

            const auto lines = f_reg.wrap_text_lines(app.name, 13, card_w - 12, 2);
            int line_y = icon_y + gl.icon_sz + 18;
            for (const auto& ln : lines) {
                const int lw = f_reg.measure_text(ln, 13);
                const int lx = tx + (gl.cell_w - lw) / 2;
                f_reg.draw_text(popup_canvas_, lx + 1, line_y + 1, ln, 13, 0x050811);
                f_reg.draw_text(popup_canvas_, lx, line_y, ln, 13, 0xf8fafc);
                line_y += 17;
            }
        }
    }
}

void Panel::draw_gnome_app_grid() {
    ensure_gnome_backdrop();
    if (gnome_live_glass_active_) {
        std::fill(popup_canvas_.pixels.begin(), popup_canvas_.pixels.end(), 0x080c16u);
    } else if (!gnome_bg_cache_.pixels.empty() && gnome_bg_cache_.width > 0 && gnome_bg_cache_.height > 0) {
        upscale_image_bilinear(gnome_bg_cache_, popup_canvas_);
    } else {
        std::fill(popup_canvas_.pixels.begin(), popup_canvas_.pixels.end(), 0x0d121f);
    }

    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const GnomeLayout gl = compute_gnome_layout();
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);

    const float ease = (gnome_opening_anim_ && !compositor_active_)
        ? (1.0f - std::pow(1.0f - gnome_open_progress_, 3.0f))
        : 1.0f;
    const int grid_y_shift = static_cast<int>(std::lround((1.0f - ease) * 28.0f));
    const int dock_y_shift = static_cast<int>(std::lround((1.0f - ease) * 22.0f));

    // 1. Top GNOME Bar Strip (Workspaces left, Clock center, Lunar Settings + Close X right)
    fill_rect_alpha(popup_canvas_, 0, 0, popup_w_, gl.top_bar_h, 0x050811, 0.48f);
    fill_rect_alpha(popup_canvas_, 0, gl.top_bar_h - 1, popup_w_, 1, 0xffffff, 0.09f);
    {
        const uint32_t max_top_ws = 10u;
        const uint32_t ws_start = (num_desktops_ > max_top_ws && current_desktop_ >= max_top_ws)
            ? (current_desktop_ - max_top_ws + 1) : 0u;
        const uint32_t ws_end = std::min<uint32_t>(num_desktops_, ws_start + max_top_ws);
        for (uint32_t i = ws_start; i < ws_end; ++i) {
            const int px = 16 + static_cast<int>(i - ws_start) * 28;
            const int py = (gl.top_bar_h - 20) / 2;
            const bool active = (i == current_desktop_);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px), static_cast<float>(py),
                                 24.0f, 20.0f, 10.0f,
                                 active ? acc_fill : 0xffffff, active ? 0.94f : 0.12f);
            const std::string ws_lbl = std::to_string(i + 1);
            const int wsw = f_bold.measure_text(ws_lbl, 10);
            f_bold.draw_text(popup_canvas_, px + std::max(2, (24 - wsw) / 2), py + 14,
                             ws_lbl, 10, active ? 0xffffff : 0xdbeafe);
        }

        const std::string clock_str = last_clock_.empty() ? format_clock() : last_clock_;
        const int cw = f_bold.measure_text(clock_str, 13);
        f_bold.draw_text(popup_canvas_, (static_cast<int>(popup_w_) - cw) / 2,
                         gl.top_bar_h / 2 + 5, clock_str, 13, 0xf8fafc);

        // Lunar Settings pill button [popup_w_ - 154 .. popup_w_ - 46]
        const int sb_x = static_cast<int>(popup_w_) - 154;
        const int sb_w = 108;
        const int sb_y = (gl.top_bar_h - 22) / 2;
        const bool sb_hov = (last_popup_hover_id_ == 12);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(sb_x), static_cast<float>(sb_y),
                             static_cast<float>(sb_w), 22.0f, 11.0f,
                             sb_hov ? acc_fill : 0xffffff, sb_hov ? 0.92f : 0.12f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(sb_x) + 0.5f,
                               static_cast<float>(sb_y) + 0.5f,
                               static_cast<float>(sb_w - 1), 21.0f, 10.5f, 1.0f,
                               sb_hov ? acc : 0xffffff, sb_hov ? 0.9f : 0.18f);
        const std::string slbl = "Lunar Settings";
        const int stw = f_bold.measure_text(slbl, 10);
        f_bold.draw_text(popup_canvas_, sb_x + (sb_w - stw) / 2, sb_y + 15,
                         slbl, 10, sb_hov ? 0xffffff : 0xe2e8f0);

        const float cx = static_cast<float>(popup_w_ - 22);
        const float cy = static_cast<float>(gl.top_bar_h) * 0.5f;
        const bool close_hov = (last_popup_hover_id_ == 10);
        fill_circle_aa(popup_canvas_, cx, cy, 11.0f, close_hov ? 0xef4444 : 0x262d3b, 0.92f);
        draw_line_aa(popup_canvas_, cx - 4.0f, cy - 4.0f, cx + 4.0f, cy + 4.0f, 1.5f, 0xf1f5f9, 0.95f);
        draw_line_aa(popup_canvas_, cx + 4.0f, cy - 4.0f, cx - 4.0f, cy + 4.0f, 1.5f, 0xf1f5f9, 0.95f);
    }

    // 2. Centered GNOME Frosted Search Pill
    {
        const int sy = gl.search_y + grid_y_shift;
        const float r = static_cast<float>(gl.search_h) * 0.5f;
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(gl.search_x), static_cast<float>(sy),
                             static_cast<float>(gl.search_w), static_cast<float>(gl.search_h),
                             r, 0x1e2536, 0.92f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(gl.search_x) + 0.5f,
                               static_cast<float>(sy) + 0.5f,
                               static_cast<float>(gl.search_w - 1),
                               static_cast<float>(gl.search_h - 1),
                               r - 0.5f, 1.2f,
                               !search_query_.empty() ? acc : 0x64748b,
                               !search_query_.empty() ? 0.92f : 0.48f);

        const float mag_cy = static_cast<float>(sy) + r - 1.5f;
        stroke_circle_aa(popup_canvas_, static_cast<float>(gl.search_x) + 21.0f, mag_cy,
                         5.5f, 1.7f, !search_query_.empty() ? acc : 0x94a3b8, 0.95f);
        draw_line_aa(popup_canvas_, static_cast<float>(gl.search_x) + 25.0f, mag_cy + 4.0f,
                     static_cast<float>(gl.search_x) + 29.5f, mag_cy + 8.5f, 1.9f,
                     !search_query_.empty() ? acc : 0x94a3b8, 0.95f);

        if (search_query_.empty()) {
            f_reg.draw_text(popup_canvas_, gl.search_x + 42, sy + gl.search_h / 2 + 5,
                            "Type to search apps...", 14, 0x94a3b8);
            const std::string cnt = std::to_string(filtered_app_indices_.size()) + " apps";
            const int cw = f_reg.measure_text(cnt, 11);
            f_reg.draw_text(popup_canvas_, gl.search_x + gl.search_w - cw - 18,
                            sy + gl.search_h / 2 + 4, cnt, 11, 0x64748b);
        } else {
            const std::string q_disp = ellipsize(f_bold, search_query_ + "|", 14, gl.search_w - 86);
            f_bold.draw_text(popup_canvas_, gl.search_x + 42, sy + gl.search_h / 2 + 5,
                             q_disp, 14, 0xf8fafc);
            const float clr_x = static_cast<float>(gl.search_x + gl.search_w - 22);
            const float clr_y = static_cast<float>(sy) + r;
            fill_circle_aa(popup_canvas_, clr_x, clr_y, 10.0f, last_popup_hover_id_ == 11 ? 0x475569 : 0x334155, 0.95f);
            draw_line_aa(popup_canvas_, clr_x - 3.5f, clr_y - 3.5f, clr_x + 3.5f, clr_y + 3.5f, 1.4f, 0xe2e8f0, 0.95f);
            draw_line_aa(popup_canvas_, clr_x + 3.5f, clr_y - 3.5f, clr_x - 3.5f, clr_y + 3.5f, 1.4f, 0xe2e8f0, 0.95f);
        }
    }

    // 3. Centered Category Filter Pills
    {
        const int cy_row = gl.cat_y + grid_y_shift;
        int total_cw = 0;
        for (size_t i = 0; i < kCategories.size(); ++i) {
            total_cw += f_bold.measure_text(kCategories[i], 11) + 20 + (i + 1 < kCategories.size() ? 8 : 0);
        }
        int cx = (static_cast<int>(popup_w_) - total_cw) / 2;
        for (const char* cat : kCategories) {
            const int cw = f_bold.measure_text(cat, 11) + 20;
            const bool active = (active_category_ == cat);
            const bool hov = (popup_hover_y_ >= cy_row && popup_hover_y_ <= cy_row + gl.cat_h &&
                              popup_hover_x_ >= cx && popup_hover_x_ <= cx + cw);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(cx), static_cast<float>(cy_row),
                                 static_cast<float>(cw), static_cast<float>(gl.cat_h),
                                 14.0f, active ? acc_fill : (hov ? 0x334155 : 0xffffff),
                                 active ? 0.96f : (hov ? 0.85f : 0.09f));
            f_bold.draw_text(popup_canvas_, cx + 10, cy_row + 18, cat, 11,
                             active ? 0xffffff : 0xdbeafe);
            cx += cw + 8;
        }
    }

    // 4. Paginated App Grid (+ smooth horizontal slide transition)
    const int n_apps = static_cast<int>(filtered_app_indices_.size());
    const int total_pages = std::max(1, (n_apps + gl.per_page - 1) / gl.per_page);
    const int clip_x0 = std::max(0, gl.grid_x - 16);
    const int clip_x1 = std::min<int>(popup_w_, gl.grid_x + gl.grid_w + 16);

    if (n_apps == 0) {
        const std::string empty_msg = "No applications matching \"" + search_query_ + "\"";
        const int ew = f_reg.measure_text(empty_msg, 15);
        f_reg.draw_text(popup_canvas_, (static_cast<int>(popup_w_) - ew) / 2,
                        gl.grid_y + gl.grid_h / 2 + grid_y_shift, empty_msg, 15, 0x94a3b8);
    } else if (std::fabs(gnome_page_anim_offset_) > 0.5f) {
        const int dir = (gnome_page_ > gnome_prev_page_) ? 1 : -1;
        const int in_off = static_cast<int>(std::lround(gnome_page_anim_offset_));
        const int out_off = in_off - dir * (gl.grid_w + 80);
        // Save the left/right clip bands from the freshly rendered backdrop before sliding
        const int sy0 = std::max(gl.top_bar_h, gl.grid_y + grid_y_shift - 8);
        const int sy1 = std::min<int>(popup_h_, gl.grid_y + gl.grid_h + grid_y_shift + 8);
        const int band_h = std::max(0, sy1 - sy0);
        const int left_w = std::clamp<int>(clip_x0, 0, popup_w_);
        const int right_w = std::clamp<int>(popup_w_ - clip_x1, 0, popup_w_);
        std::vector<uint32_t> left_band(static_cast<size_t>(band_h) * left_w);
        std::vector<uint32_t> right_band(static_cast<size_t>(band_h) * right_w);
        for (int i = 0; i < band_h; ++i) {
            const uint32_t* src_row = popup_canvas_.pixels.data() + static_cast<size_t>(sy0 + i) * popup_w_;
            if (left_w > 0) std::copy_n(src_row, left_w, left_band.data() + static_cast<size_t>(i) * left_w);
            if (right_w > 0) std::copy_n(src_row + clip_x1, right_w, right_band.data() + static_cast<size_t>(i) * right_w);
        }

        draw_gnome_app_grid_page(gl, gnome_prev_page_, out_off, grid_y_shift, clip_x0, clip_x1);
        draw_gnome_app_grid_page(gl, gnome_page_, in_off, grid_y_shift, clip_x0, clip_x1);

        // Cleanly scissor left & right outside the grid clip band
        for (int i = 0; i < band_h; ++i) {
            uint32_t* dst_row = popup_canvas_.pixels.data() + static_cast<size_t>(sy0 + i) * popup_w_;
            if (left_w > 0) std::copy_n(left_band.data() + static_cast<size_t>(i) * left_w, left_w, dst_row);
            if (right_w > 0) std::copy_n(right_band.data() + static_cast<size_t>(i) * right_w, right_w, dst_row + clip_x1);
        }
    } else {
        draw_gnome_app_grid_page(gl, gnome_page_, 0, grid_y_shift, clip_x0, clip_x1);
    }

    // Left/Right page chevrons
    if (total_pages > 1) {
        const float ch_y = static_cast<float>(gl.grid_y + gl.grid_h / 2 + grid_y_shift);
        if (gnome_page_ > 0 && gl.grid_x >= 50) {
            const float lx = static_cast<float>(gl.grid_x - 38);
            const bool lhov = (last_popup_hover_id_ == 20);
            fill_circle_aa(popup_canvas_, lx, ch_y, 20.0f, lhov ? 0x334155 : 0x1e2536, lhov ? 0.90f : 0.65f);
            draw_line_aa(popup_canvas_, lx + 4.0f, ch_y - 7.0f, lx - 4.0f, ch_y, 2.2f, 0xf8fafc, 0.95f);
            draw_line_aa(popup_canvas_, lx - 4.0f, ch_y, lx + 4.0f, ch_y + 7.0f, 2.2f, 0xf8fafc, 0.95f);
        }
        if (gnome_page_ + 1 < total_pages && gl.grid_x + gl.grid_w + 50 <= popup_w_) {
            const float rx = static_cast<float>(gl.grid_x + gl.grid_w + 38);
            const bool rhov = (last_popup_hover_id_ == 21);
            fill_circle_aa(popup_canvas_, rx, ch_y, 20.0f, rhov ? 0x334155 : 0x1e2536, rhov ? 0.90f : 0.65f);
            draw_line_aa(popup_canvas_, rx - 4.0f, ch_y - 7.0f, rx + 4.0f, ch_y, 2.2f, 0xf8fafc, 0.95f);
            draw_line_aa(popup_canvas_, rx + 4.0f, ch_y, rx - 4.0f, ch_y + 7.0f, 2.2f, 0xf8fafc, 0.95f);
        }

        // Bottom Page Indicator Dots
        const int dy = gl.dots_y + grid_y_shift;
        const int total_dw = (total_pages - 1) * 16 + 24;
        int dx = (static_cast<int>(popup_w_) - total_dw) / 2;
        for (int p = 0; p < total_pages; ++p) {
            if (p == gnome_page_) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(dx), static_cast<float>(dy),
                                     24.0f, 8.0f, 4.0f, acc, 0.98f);
                dx += 32;
            } else {
                fill_circle_aa(popup_canvas_, static_cast<float>(dx) + 4.0f,
                               static_cast<float>(dy) + 4.0f, 4.0f, 0xffffff, 0.35f);
                dx += 16;
            }
        }
    }

    // 5. Bottom Floating GNOME Glass Dock + Hover Tooltip Pill
    std::string dock_tooltip;
    int dock_tooltip_cx = 0;
    {
        const int dy = gl.dock_y + dock_y_shift;
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(gl.dock_x), static_cast<float>(dy),
                             static_cast<float>(gl.dock_w), static_cast<float>(gl.dock_h),
                             22.0f, 0x0e131e, 0.88f);
        fill_rect_alpha(popup_canvas_, gl.dock_x + 20, dy + 1, gl.dock_w - 40, 1, 0xffffff, 0.14f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(gl.dock_x) + 0.5f,
                               static_cast<float>(dy) + 0.5f,
                               static_cast<float>(gl.dock_w - 1),
                               static_cast<float>(gl.dock_h - 1),
                               22.0f, 1.0f, 0xffffff, 0.18f);

        auto is_pin_running = [&](const DesktopApp& pin) -> bool {
            for (const auto& t : task_items_) {
                if (match_task_to_pin_score(t, pin) > 0) return true;
            }
            return false;
        };

        const auto open_tasks = collect_gnome_dock_open_tasks();
        const int n_pins = static_cast<int>(taskbar_pins_.size());
        const int n_open = static_cast<int>(open_tasks.size());
        const int max_total = std::max(0, (gl.dock_w - 36 - gl.dock_slot) / gl.dock_slot);
        const int vis_pins = std::min(n_pins, max_total);
        const int vis_open = std::min(n_open, std::max(0, max_total - vis_pins));
        const int extra_div = (vis_pins > 0 && vis_open > 0) ? 14 : 0;
        const int content_w = (vis_pins + vis_open) * gl.dock_slot + extra_div + 14 + gl.dock_slot;
        int ix = gl.dock_x + (gl.dock_w - content_w) / 2;

        for (int i = 0; i < vis_pins; ++i) {
            const DesktopApp& pin = taskbar_pins_[i];
            const bool hov = (popup_hover_y_ >= gl.dock_y && popup_hover_y_ <= gl.dock_y + gl.dock_h &&
                              popup_hover_x_ >= ix && popup_hover_x_ < ix + gl.dock_slot);
            if (hov) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(ix + 2),
                                     static_cast<float>(dy + 4),
                                     static_cast<float>(gl.dock_slot - 4),
                                     static_cast<float>(gl.dock_h - 10),
                                     14.0f, 0xffffff, 0.16f);
                dock_tooltip = pin.name;
                dock_tooltip_cx = ix + gl.dock_slot / 2;
            }
            const int icon_x = ix + (gl.dock_slot - gl.dock_icon) / 2;
            const int icon_y = dy + (gl.dock_h - gl.dock_icon) / 2 - (hov ? 3 : 2);
            app_registry_.draw_app_icon(popup_canvas_, pin, icon_x, icon_y, gl.dock_icon, f_bold);
            if (is_pin_running(pin)) {
                fill_circle_aa(popup_canvas_, static_cast<float>(ix + gl.dock_slot * 0.5f),
                               static_cast<float>(dy + gl.dock_h - 6), 2.5f, acc, 0.96f);
            }
            ix += gl.dock_slot;
        }

        if (vis_pins > 0 && vis_open > 0) {
            fill_rect_alpha(popup_canvas_, ix + 6, dy + 14, 1, gl.dock_h - 28, 0xffffff, 0.16f);
            ix += 14;
        }

        for (int i = 0; i < vis_open; ++i) {
            const TaskItem& item = task_items_[open_tasks[i]];
            const bool hov = (popup_hover_y_ >= gl.dock_y && popup_hover_y_ <= gl.dock_y + gl.dock_h &&
                              popup_hover_x_ >= ix && popup_hover_x_ < ix + gl.dock_slot);
            const bool is_act = (item.window == active_window_ && !item.minimized);
            if (hov || is_act) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(ix + 2),
                                     static_cast<float>(dy + 4),
                                     static_cast<float>(gl.dock_slot - 4),
                                     static_cast<float>(gl.dock_h - 10),
                                     14.0f, 0xffffff, hov ? 0.18f : 0.09f);
            }
            if (hov) {
                dock_tooltip = item.title.empty() ? item.wm_class : item.title;
                dock_tooltip_cx = ix + gl.dock_slot / 2;
            }
            const int icon_x = ix + (gl.dock_slot - gl.dock_icon) / 2;
            const int icon_y = dy + (gl.dock_h - gl.dock_icon) / 2 - (hov ? 3 : 2);
            if (const DesktopApp* matched = find_app_for_task(item)) {
                app_registry_.draw_app_icon(popup_canvas_, *matched, icon_x, icon_y, gl.dock_icon, f_bold);
            } else {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(icon_x), static_cast<float>(icon_y),
                                     static_cast<float>(gl.dock_icon), static_cast<float>(gl.dock_icon),
                                     10.0f, 0x334155, 0.92f);
                const std::string initial = !item.wm_class.empty()
                    ? std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(item.wm_class[0]))))
                    : (!item.title.empty()
                           ? std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(item.title[0]))))
                           : "W");
                const int iw = f_bold.measure_text(initial, 16);
                f_bold.draw_text(popup_canvas_, icon_x + (gl.dock_icon - iw) / 2,
                                 icon_y + gl.dock_icon / 2 + 6, initial, 16, 0xf8fafc);
            }
            fill_circle_aa(popup_canvas_, static_cast<float>(ix + gl.dock_slot * 0.5f),
                           static_cast<float>(dy + gl.dock_h - 6), is_act ? 3.0f : 2.3f,
                           item.minimized ? 0x94a3b8 : acc, 0.96f);
            ix += gl.dock_slot;
        }

        // Divider + Show Apps active close pill
        fill_rect_alpha(popup_canvas_, ix + 6, dy + 14, 1, gl.dock_h - 28, 0xffffff, 0.18f);
        ix += 14;
        const bool show_hov = (popup_hover_y_ >= gl.dock_y && popup_hover_y_ <= gl.dock_y + gl.dock_h &&
                               popup_hover_x_ >= ix && popup_hover_x_ <= ix + gl.dock_slot);
        if (show_hov) {
            dock_tooltip = "Close Overview";
            dock_tooltip_cx = ix + gl.dock_slot / 2;
        }
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(ix + 4),
                             static_cast<float>(dy + (gl.dock_h - gl.dock_icon - 8) / 2),
                             static_cast<float>(gl.dock_slot - 8),
                             static_cast<float>(gl.dock_icon + 8),
                             14.0f, show_hov ? acc : acc_fill, 0.95f);
        const float gx0 = static_cast<float>(ix) + gl.dock_slot * 0.5f - 7.0f;
        const float gy0 = static_cast<float>(dy) + gl.dock_h * 0.5f - 7.0f;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                fill_circle_aa(popup_canvas_, gx0 + c * 7.0f, gy0 + r * 7.0f,
                               1.8f, 0xffffff, 0.96f);
            }
        }
    }

    if (!dock_tooltip.empty()) {
        const std::string tip = ellipsize(f_bold, dock_tooltip, 11, 200);
        const int tip_w = f_bold.measure_text(tip, 11) + 20;
        const int tip_x = std::clamp(dock_tooltip_cx - tip_w / 2, 12, std::max(12, static_cast<int>(popup_w_) - tip_w - 12));
        const int tip_y = std::max(gl.top_bar_h + 6, gl.dock_y + dock_y_shift - 29);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tip_x), static_cast<float>(tip_y),
                             static_cast<float>(tip_w), 22.0f, 11.0f, 0x0b101b, 0.94f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(tip_x) + 0.5f,
                               static_cast<float>(tip_y) + 0.5f,
                               static_cast<float>(tip_w - 1), 21.0f, 10.5f, 1.0f, acc, 0.55f);
        f_bold.draw_text(popup_canvas_, tip_x + 10, tip_y + 15, tip, 11, 0xf8fafc);
    }

    if (popup_h_ >= 760) {
        std::string hint = "Left: Launch  |  Middle: Pin to Dock  |  Right: Desktop  |  Scroll/Arrows: Pages  |  Esc: Close";
        const int hov_app_pos = (last_popup_hover_id_ >= 1000)
            ? (gnome_page_ * gl.per_page + (last_popup_hover_id_ - 1000))
            : selected_app_pos_;
        if (hov_app_pos >= 0 && static_cast<size_t>(hov_app_pos) < filtered_app_indices_.size()) {
            const DesktopApp& ha = app_registry_.apps()[filtered_app_indices_[hov_app_pos]];
            if (!ha.comment.empty()) {
                hint = ha.name + "  -  " + ha.comment;
            }
        }
        hint = ellipsize(f_reg, hint, 11, static_cast<int>(popup_w_) - 48);
        const int hw = f_reg.measure_text(hint, 11);
        f_reg.draw_text(popup_canvas_, (static_cast<int>(popup_w_) - hw) / 2,
                        popup_h_ - 7, hint, 11, 0x94a3b8);
    }
}

void Panel::draw_quick_settings() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);

    // Header: user@host + power label + Lunar Settings button + exit button
    const char* user = std::getenv("USER");
    const std::string header = std::string(user ? user : "lunar") + "  |  " + quick_status_.power_label;
    f_bold.draw_text(popup_canvas_, kQsPad, 33, header, 13, 0xf1f5f9);

    // Top-right Lunar Settings circle button [popup_w_ - 82 .. popup_w_ - 48]
    {
        const float set_cx = static_cast<float>(popup_w_ - 65);
        const float set_cy = 28.0f;
        const bool set_hover = (last_popup_hover_id_ == 11);
        fill_circle_aa(popup_canvas_, set_cx, set_cy, 15.0f, set_hover ? acc_fill : 0x262d3b, 1.0f);
        stroke_circle_aa(popup_canvas_, set_cx, set_cy, 4.4f, 1.6f, 0xf8fafc, 0.95f);
        for (int a = 0; a < 6; ++a) {
            const float rad = static_cast<float>(a) * 1.0471975f;
            const float c = std::cos(rad);
            const float s = std::sin(rad);
            draw_line_aa(popup_canvas_, set_cx + c * 5.3f, set_cy + s * 5.3f,
                         set_cx + c * 7.6f, set_cy + s * 7.6f, 1.8f, 0xf8fafc, 0.95f);
        }
    }

    // Top-right Power / Exit circle button
    const float pwr_cx = static_cast<float>(popup_w_ - 30);
    const float pwr_cy = 28.0f;
    const bool pwr_hover = (last_popup_hover_id_ == 10);
    fill_circle_aa(popup_canvas_, pwr_cx, pwr_cy, 15.0f, pwr_hover ? 0xdc2626 : 0x262d3b, 1.0f);
    draw_arc_aa(popup_canvas_, pwr_cx, pwr_cy + 0.5f, 5.2f, -55.0f, 180.0f, 1.6f, 0xf8fafc, 0.95f);
    draw_arc_aa(popup_canvas_, pwr_cx, pwr_cy + 0.5f, 5.2f, -180.0f, -125.0f, 1.6f, 0xf8fafc, 0.95f);
    draw_line_aa(popup_canvas_, pwr_cx, pwr_cy - 6.0f, pwr_cx, pwr_cy + 0.3f, 1.6f, 0xf8fafc, 0.95f);

    // Volume slider card
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kQsPad), static_cast<float>(kVolRowY - 4),
                         static_cast<float>(popup_w_ - 2 * kQsPad), 38.0f, 10.0f, 0x212734, 1.0f);
    // Speaker icon on left of slider
    const float scy = static_cast<float>(kSliderY + kSliderH / 2);
    const uint32_t spk_col = quick_status_.muted ? 0xef4444 : 0xf1f5f9;
    fill_rounded_rect_aa(popup_canvas_, kVolMuteX + 4.0f, scy - 3.0f, 4.0f, 6.0f, 1.0f, spk_col, 0.95f);
    draw_line_aa(popup_canvas_, kVolMuteX + 7.0f, scy - 2.5f, kVolMuteX + 12.0f, scy - 6.0f, 1.6f, spk_col, 0.95f);
    draw_line_aa(popup_canvas_, kVolMuteX + 12.0f, scy - 6.0f, kVolMuteX + 12.0f, scy + 6.0f, 1.6f, spk_col, 0.95f);
    draw_line_aa(popup_canvas_, kVolMuteX + 7.0f, scy + 2.5f, kVolMuteX + 12.0f, scy + 6.0f, 1.6f, spk_col, 0.95f);
    if (!quick_status_.muted) {
        draw_arc_aa(popup_canvas_, kVolMuteX + 13.0f, scy, 4.2f, -45.0f, 45.0f, 1.4f, spk_col, 0.9f);
    }

    // Slider track + fill + knob
    const float track_y = scy - 2.5f;
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kSliderX), track_y,
                         static_cast<float>(kSliderW), 5.0f, 2.5f, 0x374151, 1.0f);
    const float fill_w = (static_cast<float>(quick_status_.volume_pct) / 100.0f) * kSliderW;
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kSliderX), track_y,
                         std::max(5.0f, fill_w), 5.0f, 2.5f,
                         quick_status_.muted ? 0x64748b : acc, 1.0f);
    fill_circle_aa(popup_canvas_, static_cast<float>(kSliderX) + fill_w, scy, 7.0f, 0xf8fafc, 1.0f);

    const std::string pct_str = quick_status_.muted ? "Mute" : (std::to_string(quick_status_.volume_pct) + "%");
    f_reg.draw_text(popup_canvas_, kSliderX + kSliderW + 10, static_cast<int>(scy) + 4, pct_str, 11, 0xcbd5e1);

    // Helper lambda for Quick Settings tiles
    auto draw_tile = [&](int tx, int ty, int tw, int th, bool active,
                         const std::string& title, const std::string& sub) {
        const bool hov = (popup_hover_x_ >= tx && popup_hover_x_ <= tx + tw &&
                          popup_hover_y_ >= ty && popup_hover_y_ <= ty + th);
        uint32_t bg = active ? (hov ? acc : acc_fill) : (hov ? 0x2b3344 : 0x212734);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tx), static_cast<float>(ty),
                             static_cast<float>(tw), static_cast<float>(th), 12.0f, bg, 1.0f);
        if (hov) {
            stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(tx) + 0.5f,
                                   static_cast<float>(ty) + 0.5f,
                                   static_cast<float>(tw - 1), static_cast<float>(th - 1),
                                   11.5f, 1.0f, acc, 0.65f);
        }
        f_bold.draw_text(popup_canvas_, tx + 14, ty + 23, title, 12, 0xf8fafc);
        const std::string sub_el = ellipsize(f_reg, sub, 11, tw - 24);
        f_reg.draw_text(popup_canvas_, tx + 14, ty + 40, sub_el, 11,
                        active ? 0xe2e8f0 : 0x94a3b8);
    };

    draw_tile(kTileX1, kTileY1, kTileW, kTileH, quick_status_.wifi_enabled,
              "Wi-Fi", quick_status_.wifi_name);
    draw_tile(kTileX2, kTileY1, kTileW, kTileH, false,
              "Wallpaper", "48 PNG & cycle");
    draw_tile(kTileX1, kTileY2, kTileW, kTileH, false,
              "Applications", "Browse all apps");
    draw_tile(kTileX2, kTileY2, kTileW, kTileH, false,
              "Terminal", "Open shell");
    draw_tile(kTileX1, kTileY3, kTileW, kTileH, false,
              "Appearance", layout_display_name(bar_layout_));
    draw_tile(kTileX2, kTileY3, kTileW, kTileH, false,
              "Power Menu", "Lock, Sleep, Reboot");

    // MPRIS Now Playing card
    {
        const int mx = kQsPad;
        const int my = kMediaCardY;
        const int mw = popup_w_ - 2 * kQsPad;
        const int mh = kMediaCardH;
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(mx), static_cast<float>(my),
                             static_cast<float>(mw), static_cast<float>(mh), 12.0f, 0x1e2432, 1.0f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(mx) + 0.5f, static_cast<float>(my) + 0.5f,
                               static_cast<float>(mw - 1), static_cast<float>(mh - 1), 11.5f, 1.0f,
                               quick_status_.media_playing ? acc : 0x334155,
                               quick_status_.media_playing ? 0.55f : 0.45f);

        const int text_max_w = mw - 122;
        if (quick_status_.media_active) {
            const std::string player_lbl = quick_status_.media_player.empty()
                ? (quick_status_.media_playing ? "PLAYING" : "PAUSED")
                : (quick_status_.media_player + (quick_status_.media_playing ? " · Playing" : " · Paused"));
            f_bold.draw_text(popup_canvas_, mx + 12, my + 20,
                             ellipsize(f_bold, player_lbl, 10, text_max_w), 10,
                             quick_status_.media_playing ? acc : 0x94a3b8);
            const std::string title = quick_status_.media_title.empty() ? "Unknown Track" : quick_status_.media_title;
            f_bold.draw_text(popup_canvas_, mx + 12, my + 40,
                             ellipsize(f_bold, title, 12, text_max_w), 12, 0xf8fafc);
            const std::string artist = quick_status_.media_artist.empty() ? "Media Player" : quick_status_.media_artist;
            f_reg.draw_text(popup_canvas_, mx + 12, my + 58,
                            ellipsize(f_reg, artist, 11, text_max_w), 11, 0x94a3b8);
        } else {
            f_bold.draw_text(popup_canvas_, mx + 12, my + 31, "No Media Playing", 12, 0xcbd5e1);
            f_reg.draw_text(popup_canvas_, mx + 12, my + 50,
                            ellipsize(f_reg, "Spotify, browser, or player", 11, text_max_w), 11, 0x64748b);
        }

        // Prev / Play-Pause / Next circular buttons
        const float bcy = static_cast<float>(my + mh / 2);
        const float prev_cx = static_cast<float>(popup_w_ - 98);
        const float play_cx = static_cast<float>(popup_w_ - 65);
        const float next_cx = static_cast<float>(popup_w_ - 32);

        fill_circle_aa(popup_canvas_, prev_cx, bcy, 13.0f,
                       last_popup_hover_id_ == 30 ? 0x334155 : 0x262d3b, 1.0f);
        f_bold.draw_text(popup_canvas_, static_cast<int>(prev_cx) - 6, static_cast<int>(bcy) + 4, "<<", 10, 0xf1f5f9);

        fill_circle_aa(popup_canvas_, play_cx, bcy, 15.0f,
                       last_popup_hover_id_ == 31 ? acc : (quick_status_.media_playing ? acc_fill : 0x334155), 1.0f);
        const char* play_lbl = quick_status_.media_playing ? "||" : ">";
        f_bold.draw_text(popup_canvas_, static_cast<int>(play_cx) - (quick_status_.media_playing ? 4 : 3),
                         static_cast<int>(bcy) + 4, play_lbl, 11, 0xffffff);

        fill_circle_aa(popup_canvas_, next_cx, bcy, 13.0f,
                       last_popup_hover_id_ == 32 ? 0x334155 : 0x262d3b, 1.0f);
        f_bold.draw_text(popup_canvas_, static_cast<int>(next_cx) - 6, static_cast<int>(bcy) + 4, ">>", 10, 0xf1f5f9);
    }

    // Per-App Audio Mixer section (dynamically expanded when audio streams are active)
    const int vis_streams = std::min<int>(static_cast<int>(app_audio_streams_.size()), kMaxMixerStreams);
    if (vis_streams > 0) {
        fill_rect_alpha(popup_canvas_, kQsPad, kMixerHeaderY,
                        popup_w_ - 2 * kQsPad, 1, 0xffffff, 0.08f);
        f_bold.draw_text(popup_canvas_, kQsPad, kMixerHeaderY + 15, "App Mixer", 11, 0x94a3b8);

        for (int i = 0; i < vis_streams; ++i) {
            const auto& st = app_audio_streams_[i];
            const int ry = kMixerRowStartY + i * kMixerRowH;
            if (ry + 38 > static_cast<int>(popup_h_)) break;

            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kQsPad), static_cast<float>(ry),
                                 static_cast<float>(popup_w_ - 2 * kQsPad), 36.0f, 9.0f, 0x1e2432, 1.0f);

            // Top line: App name on left, % / Mute readout on right
            const std::string pct_lbl = st.muted ? "Mute" : (std::to_string(st.volume) + "%");
            const int pct_w = f_reg.measure_text(pct_lbl, 10);
            const int max_name_w = std::max(60, popup_w_ - 2 * kQsPad - pct_w - 24);
            f_bold.draw_text(popup_canvas_, kQsPad + 10, ry + 13,
                             ellipsize(f_bold, st.name, 11, max_name_w), 11,
                             st.muted ? 0x94a3b8 : 0xf1f5f9);
            f_reg.draw_text(popup_canvas_, popup_w_ - kQsPad - 10 - pct_w, ry + 13,
                            pct_lbl, 10, st.muted ? 0xef4444 : 0xcbd5e1);

            // Bottom line: Mute toggle icon button + interactive volume slider
            const float cy = static_cast<float>(ry + 26);
            const bool mute_hov = (last_popup_hover_id_ == 100 + i * 2);
            const uint32_t ico_col = st.muted ? 0xef4444 : (mute_hov ? acc : 0xcbd5e1);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kMixerMuteX + 2), cy - 2.5f,
                                 3.5f, 5.0f, 1.0f, ico_col, 0.95f);
            draw_line_aa(popup_canvas_, static_cast<float>(kMixerMuteX + 5), cy - 2.0f,
                         static_cast<float>(kMixerMuteX + 9.5f), cy - 5.0f, 1.4f, ico_col, 0.95f);
            draw_line_aa(popup_canvas_, static_cast<float>(kMixerMuteX + 9.5f), cy - 5.0f,
                         static_cast<float>(kMixerMuteX + 9.5f), cy + 5.0f, 1.4f, ico_col, 0.95f);
            draw_line_aa(popup_canvas_, static_cast<float>(kMixerMuteX + 5), cy + 2.0f,
                         static_cast<float>(kMixerMuteX + 9.5f), cy + 5.0f, 1.4f, ico_col, 0.95f);
            if (st.muted) {
                draw_line_aa(popup_canvas_, static_cast<float>(kMixerMuteX + 12.0f), cy - 3.0f,
                             static_cast<float>(kMixerMuteX + 16.5f), cy + 3.0f, 1.4f, 0xef4444, 0.95f);
                draw_line_aa(popup_canvas_, static_cast<float>(kMixerMuteX + 16.5f), cy - 3.0f,
                             static_cast<float>(kMixerMuteX + 12.0f), cy + 3.0f, 1.4f, 0xef4444, 0.95f);
            } else {
                draw_arc_aa(popup_canvas_, static_cast<float>(kMixerMuteX + 10.5f), cy, 3.6f,
                            -45.0f, 45.0f, 1.3f, ico_col, 0.9f);
            }

            const float track_y = cy - 2.0f;
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kMixerSliderX), track_y,
                                 static_cast<float>(kMixerSliderW), 4.0f, 2.0f, 0x374151, 1.0f);
            const float fw = (static_cast<float>(st.volume) / 100.0f) * kMixerSliderW;
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(kMixerSliderX), track_y,
                                 std::max(4.0f, fw), 4.0f, 2.0f,
                                 st.muted ? 0x64748b : acc, 1.0f);
            const bool slider_hov = (last_popup_hover_id_ == 101 + i * 2) ||
                                    (dragging_app_stream_idx_ == i);
            fill_circle_aa(popup_canvas_, static_cast<float>(kMixerSliderX) + fw, cy,
                           slider_hov ? 6.0f : 5.0f, 0xf8fafc, 1.0f);
        }
    }
}

void Panel::draw_power_menu() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);

    f_bold.draw_text(popup_canvas_, 18, 33, "Power & Session", 14, 0xf8fafc);
    const bool close_hov = (last_popup_hover_id_ == 10);
    fill_circle_aa(popup_canvas_, static_cast<float>(popup_w_ - 24), 26.0f, 12.0f,
                   close_hov ? 0x334155 : 0x242a38, 1.0f);
    f_bold.draw_text(popup_canvas_, popup_w_ - 28, 30, "x", 11, 0xe2e8f0);

    struct PowerAction {
        const char* title;
        const char* subtitle;
        bool danger;
    };
    static constexpr std::array<PowerAction, 5> kActions = {{
        {"Lock Screen", "Super+L · PAM glass lock", false},
        {"Sleep", "Suspend PC to RAM", false},
        {"Log Out", "End Lunar DE session", false},
        {"Restart", "Reboot computer", false},
        {"Shut Down", "Power off system", true},
    }};

    for (size_t i = 0; i < kActions.size(); ++i) {
        const int ry = kPowerRowY + static_cast<int>(i) * kPowerRowH;
        const bool hov = (last_popup_hover_id_ == 20 + static_cast<int>(i));
        const uint32_t bg = hov ? (kActions[i].danger ? 0x991b1b : acc_fill) : 0x202634;
        fill_rounded_rect_aa(popup_canvas_, 14.0f, static_cast<float>(ry + 2),
                             static_cast<float>(popup_w_ - 28), static_cast<float>(kPowerRowH - 6),
                             10.0f, bg, 1.0f);
        const uint32_t title_col = (kActions[i].danger && !hov) ? 0xfca5a5 : 0xf8fafc;
        f_bold.draw_text(popup_canvas_, 26, ry + 18, kActions[i].title, 12, title_col);
        f_reg.draw_text(popup_canvas_, 26, ry + 32, kActions[i].subtitle, 10,
                        hov ? 0xe2e8f0 : 0x94a3b8);
    }
}

void Panel::handle_power_menu_click(int16_t x, int16_t y, uint8_t button) {
    if (button != XCB_BUTTON_INDEX_1) return;
    if (x >= popup_w_ - 36 && y <= 36) {
        close_popup();
        return;
    }
    if (y < kPowerRowY) return;
    const int idx = (y - kPowerRowY) / kPowerRowH;
    if (idx < 0 || idx >= 5) return;
    close_popup();
    if (idx == 0) {
        const std::string tool = resolve_lunar_tool("lunar-lock");
        if (has_lunar_tool(tool)) spawn_command(shell_single_quote(tool).c_str());
    } else if (idx == 1) {
        spawn_command("systemctl suspend");
    } else if (idx == 2) {
        send_wm_exit();
    } else if (idx == 3) {
        spawn_command("systemctl reboot");
    } else if (idx == 4) {
        power_off_system();
    }
}

bool Panel::refresh_tray_items() {
    const std::string path = lunar_notify_runtime_dir() + "/lunar-tray.json";
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        if (!tray_items_.empty()) {
            tray_items_.clear();
            last_tray_mtime_sec_ = 0;
            last_tray_mtime_nsec_ = 0;
            last_tray_ino_ = 0;
            last_tray_size_ = -1;
            return true;
        }
        return false;
    }
    if (st.st_mtim.tv_sec == last_tray_mtime_sec_ &&
        st.st_mtim.tv_nsec == last_tray_mtime_nsec_ &&
        st.st_ino == last_tray_ino_ &&
        st.st_size == last_tray_size_) {
        return false;
    }
    last_tray_mtime_sec_ = st.st_mtim.tv_sec;
    last_tray_mtime_nsec_ = st.st_mtim.tv_nsec;
    last_tray_ino_ = st.st_ino;
    last_tray_size_ = st.st_size;

    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto parse_tray_array = [](notify_json::Reader& r, std::vector<TrayItem>& out) -> bool {
        if (!r.consume('[')) return false;
        if (r.consume(']')) return true;
        auto read_opt_str = [&](std::string& dst) -> bool {
            if (r.peek() == '"') return r.parse_string(dst);
            return r.skip_value();
        };
        while (true) {
            if (!r.consume('{')) return false;
            TrayItem ti;
            if (!r.consume('}')) {
                while (true) {
                    std::string k;
                    if (!r.parse_string(k)) return false;
                    if (!r.consume(':')) return false;
                    if (k == "service") {
                        if (!read_opt_str(ti.service)) return false;
                    } else if (k == "path") {
                        if (!read_opt_str(ti.path)) return false;
                    } else if (k == "id") {
                        if (!read_opt_str(ti.id)) return false;
                    } else if (k == "title") {
                        if (!read_opt_str(ti.title)) return false;
                    } else if (k == "icon") {
                        if (!read_opt_str(ti.icon)) return false;
                    } else if (k == "icon_path") {
                        if (!read_opt_str(ti.icon_path)) return false;
                    } else {
                        if (!r.skip_value()) return false;
                    }
                    if (r.consume('}')) break;
                    if (!r.consume(',')) return false;
                }
            }
            if (!ti.service.empty()) {
                out.push_back(std::move(ti));
            }
            if (r.consume(']')) break;
            if (!r.consume(',')) return false;
        }
        return true;
    };

    notify_json::Reader reader(raw);
    std::vector<TrayItem> next;
    bool parsed = false;
    if (reader.peek() == '[') {
        parsed = parse_tray_array(reader, next);
    } else if (reader.consume('{')) {
        parsed = true;
        if (!reader.consume('}')) {
            while (true) {
                std::string k;
                if (!reader.parse_string(k) || !reader.consume(':')) {
                    parsed = false;
                    break;
                }
                if (k == "items") {
                    if (!parse_tray_array(reader, next)) {
                        parsed = false;
                        break;
                    }
                } else {
                    if (!reader.skip_value()) {
                        parsed = false;
                        break;
                    }
                }
                if (reader.consume('}')) break;
                if (!reader.consume(',')) {
                    parsed = false;
                    break;
                }
            }
        }
    }
    if (!parsed) return false;

    tray_items_ = std::move(next);
    return true;
}

void Panel::draw_system_tray() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);

    const std::string hdr = tray_items_.empty()
        ? "System Tray"
        : ("System Tray (" + std::to_string(tray_items_.size()) + ")");
    f_bold.draw_text(popup_canvas_, 14, 28, hdr, 12, 0xf8fafc);
    fill_rect_alpha(popup_canvas_, 12, 36, popup_w_ - 24, 1, 0xffffff, 0.08f);

    if (tray_items_.empty()) {
        f_reg.draw_text(popup_canvas_, 14, 62, "No background tray icons", 11, 0x94a3b8);
        return;
    }

    const int cols = std::clamp(static_cast<int>(tray_items_.size()), 1, 4);
    const int max_rows = std::max(1, (static_cast<int>(popup_h_) - 44) / 64);
    const size_t max_vis = static_cast<size_t>(max_rows * cols);
    for (size_t i = 0; i < tray_items_.size() && i < max_vis; ++i) {
        const auto& ti = tray_items_[i];
        const int col = static_cast<int>(i) % cols;
        const int row = static_cast<int>(i) / cols;
        const int tx = 12 + col * 68;
        const int ty = 44 + row * 64;
        const int tw = 62;
        const int th = 58;
        const bool hov = (last_popup_hover_id_ == 20 + static_cast<int>(i));

        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tx), static_cast<float>(ty),
                             static_cast<float>(tw), static_cast<float>(th),
                             10.0f, hov ? 0x2a3346 : 0x1e2432, 1.0f);
        if (hov) {
            stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(tx) + 0.5f,
                                   static_cast<float>(ty) + 0.5f,
                                   static_cast<float>(tw - 1), static_cast<float>(th - 1),
                                   9.5f, 1.0f, acc, 0.78f);
        }

        DesktopApp tmp;
        tmp.id = "sni:" + ti.id + ":" + ti.icon_path;
        tmp.name = !ti.title.empty() ? ti.title : (!ti.id.empty() ? ti.id : ti.service);
        tmp.icon_name = !ti.icon_path.empty() ? ti.icon_path : (!ti.icon.empty() ? ti.icon : ti.id);
        app_registry_.draw_app_icon(popup_canvas_, tmp, tx + (tw - 28) / 2, ty + 7, 28, f_bold);

        const std::string lbl = ellipsize(f_reg, tmp.name, 10, tw - 8);
        const int lw = f_reg.measure_text(lbl, 10);
        f_reg.draw_text(popup_canvas_, tx + std::max(4, (tw - lw) / 2), ty + 50, lbl, 10,
                        hov ? 0xffffff : 0xcbd5e1);
    }
}

void Panel::handle_system_tray_click(int16_t x, int16_t y, uint8_t button, int16_t root_x, int16_t root_y) {
    if (button != XCB_BUTTON_INDEX_1 && button != XCB_BUTTON_INDEX_3) return;
    if (tray_items_.empty() || x < 12 || y < 44) return;
    const int cols = std::clamp(static_cast<int>(tray_items_.size()), 1, 4);
    const int max_rows = std::max(1, (static_cast<int>(popup_h_) - 44) / 64);
    const int col = (x - 12) / 68;
    const int row = (y - 44) / 64;
    const int local_x = (x - 12) % 68;
    const int local_y = (y - 44) % 64;
    if (col < 0 || col >= cols || row < 0 || row >= max_rows || local_x >= 62 || local_y >= 58) return;
    const int idx = row * cols + col;
    if (idx < 0 || static_cast<size_t>(idx) >= tray_items_.size()) return;

    const TrayItem ti = tray_items_[static_cast<size_t>(idx)];
    close_popup();
    const std::string tool = resolve_lunar_tool("lunar-tray-watcher");
    if (has_lunar_tool(tool)) {
        const std::string sub = (button == XCB_BUTTON_INDEX_3) ? " context " : " activate ";
        const std::string cmd = shell_single_quote(tool) + sub +
            shell_single_quote(ti.service) + " " +
            shell_single_quote(ti.path) + " " +
            std::to_string(root_x) + " " + std::to_string(root_y);
        spawn_command(cmd.c_str());
    }
}

void Panel::draw_context_menu() {
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);
    for (size_t i = 0; i < ctx_items_.size(); ++i) {
        const auto& item = ctx_items_[i];
        const int ry = 6 + static_cast<int>(i) * kCtxRowH;
        const bool hov = (popup_hover_x_ >= 0 && popup_hover_x_ < popup_w_ &&
                          popup_hover_y_ >= ry && popup_hover_y_ < ry + kCtxRowH);
        if (hov) {
            fill_rounded_rect_aa(popup_canvas_, 6.0f, static_cast<float>(ry + 2),
                                 static_cast<float>(popup_w_ - 12),
                                 static_cast<float>(kCtxRowH - 4),
                                 6.0f, item.danger ? 0x991b1b : acc_fill, 0.95f);
        }
        if (item.separator_before && i > 0) {
            fill_rect_alpha(popup_canvas_, 10, ry, popup_w_ - 20, 1, 0xffffff, 0.08f);
        }
        const uint32_t text_col = (item.danger && !hov) ? 0xfca5a5 : 0xf1f5f9;
        f_reg.draw_text(popup_canvas_, 16, ry + 22, item.label, 13, text_col);
    }
}

void Panel::update_filtered_wallpapers() {
    filtered_wp_indices_.clear();
    for (size_t i = 0; i < wallpapers_.size(); ++i) {
        if (wp_group_ != "All" && wallpapers_[i].group != wp_group_) continue;
        filtered_wp_indices_.push_back(i);
    }
    wp_scroll_row_ = 0;
}

const ImageBuffer& Panel::get_wallpaper_thumb(const std::string& path) {
    auto it = wp_thumbs_.find(path);
    if (it != wp_thumbs_.end()) return it->second;

    constexpr uint32_t kThumbMagic = 0x3154574Cu; // "LWT1"
    std::string cache_path;
    struct stat st{};
    if (stat(path.c_str(), &st) == 0) {
        char key_buf[64]{};
        const std::string sig = path + "|" + std::to_string(st.st_mtim.tv_sec) + "|" +
                                std::to_string(st.st_mtim.tv_nsec) + "|" + std::to_string(st.st_size);
        std::snprintf(key_buf, sizeof(key_buf), "/%016llx_%dx%d.raw",
                      static_cast<unsigned long long>(fnv1a_64_str(sig)), kWpThumbW, kWpThumbH);
        cache_path = wp_thumbs_cache_dir() + key_buf;

        if (FILE* rf = std::fopen(cache_path.c_str(), "rb")) {
            uint32_t magic = 0;
            uint16_t w = 0, h = 0;
            if (std::fread(&magic, sizeof(magic), 1, rf) == 1 &&
                std::fread(&w, sizeof(w), 1, rf) == 1 &&
                std::fread(&h, sizeof(h), 1, rf) == 1 &&
                magic == kThumbMagic && w == kWpThumbW && h == kWpThumbH) {
                ImageBuffer cached;
                cached.width = w;
                cached.height = h;
                const size_t n_px = static_cast<size_t>(w) * h;
                cached.pixels.resize(n_px);
                if (std::fread(cached.pixels.data(), sizeof(uint32_t), n_px, rf) == n_px) {
                    std::fclose(rf);
                    auto [ins_it, ok] = wp_thumbs_.emplace(path, std::move(cached));
                    (void)ok;
                    return ins_it->second;
                }
            }
            std::fclose(rf);
        }
    }

    ImageBuffer thumb = load_image_cover_scaled(path, kWpThumbW, kWpThumbH);
    if (!cache_path.empty() && thumb.width == kWpThumbW && thumb.height == kWpThumbH &&
        thumb.pixels.size() == static_cast<size_t>(kWpThumbW) * kWpThumbH) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(cache_path).parent_path(), ec);
        const std::string tmp_path = cache_path + ".tmp." + std::to_string(getpid());
        if (FILE* wf = std::fopen(tmp_path.c_str(), "wb")) {
            const uint32_t magic = kThumbMagic;
            const uint16_t w = thumb.width;
            const uint16_t h = thumb.height;
            const size_t n_px = thumb.pixels.size();
            const bool ok =
                std::fwrite(&magic, sizeof(magic), 1, wf) == 1 &&
                std::fwrite(&w, sizeof(w), 1, wf) == 1 &&
                std::fwrite(&h, sizeof(h), 1, wf) == 1 &&
                std::fwrite(thumb.pixels.data(), sizeof(uint32_t), n_px, wf) == n_px;
            std::fclose(wf);
            if (ok) {
                std::rename(tmp_path.c_str(), cache_path.c_str());
            } else {
                std::filesystem::remove(tmp_path, ec);
            }
        }
    }

    auto [ins_it, ok] = wp_thumbs_.emplace(path, std::move(thumb));
    (void)ok;
    return ins_it->second;
}

void Panel::advance_cycle_wallpaper(bool refresh_live_wp) {
    if (wallpapers_.empty()) return;
    for (size_t step = 0; step < wallpapers_.size(); ++step) {
        cycle_index_ = (cycle_index_ + 1) % wallpapers_.size();
        const WallpaperEntry& entry = wallpapers_[cycle_index_];
        if (!entry.is_live && !entry.path.empty() && entry.path != kWallpaperCycleToken) {
            write_cycle_active_wallpaper(entry.path);
            send_wm_reload_wallpaper();
            rebuild_background_strip(true, refresh_live_wp);
            current_wp_path_ = kWallpaperCycleToken;
            panel_dirty_ = true;
            redraw();
            return;
        }
    }
}

void Panel::apply_selected_wallpaper(const std::string& path, bool refresh_live_wp) {
    if (path == kWallpaperCycleToken) {
        const std::string prev_active = resolve_wallpaper_path();
        if (!prev_active.empty()) {
            for (size_t i = 0; i < wallpapers_.size(); ++i) {
                if (wallpapers_[i].path == prev_active) {
                    cycle_index_ = i;
                    break;
                }
            }
        }
        save_wallpaper_path(kWallpaperCycleToken);
        wallpaper_cycle_ = true;
        last_cycle_time_ = std::chrono::steady_clock::now();
        advance_cycle_wallpaper(refresh_live_wp);
        return;
    }

    wallpaper_cycle_ = false;
    save_wallpaper_path(path);
    send_wm_reload_wallpaper();
    current_wp_path_ = path;
    rebuild_background_strip(true, refresh_live_wp);
    panel_dirty_ = true;
    redraw();
}

void Panel::handle_wallpaper_picker_click(int16_t x, int16_t y, uint8_t button) {
    const int total_rows = static_cast<int>(
        (filtered_wp_indices_.size() + kWpCols - 1) / kWpCols);
    const int max_scroll = std::max(0, total_rows - kWpVisibleRows);

    if (button == XCB_BUTTON_INDEX_4) {
        wp_scroll_row_ = std::max(0, wp_scroll_row_ - 1);
        return;
    }
    if (button == XCB_BUTTON_INDEX_5) {
        wp_scroll_row_ = std::min(max_scroll, wp_scroll_row_ + 1);
        return;
    }
    if (button != XCB_BUTTON_INDEX_1 && button != XCB_BUTTON_INDEX_2 &&
        button != XCB_BUTTON_INDEX_3) {
        return;
    }

    // Top-right Close (X) button in Wallpaper Picker header
    if (y >= 14 && y <= 44 && x >= popup_w_ - kAppPadX - 28 && x <= popup_w_ - kAppPadX + 4) {
        close_popup();
        return;
    }

    // Group tabs hit check
    if (y >= kWpTabY && y <= kWpTabY + kWpTabH) {
        const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
        int cx = kAppPadX;
        for (const char* grp : kWpGroups) {
            const int cw = f_bold.measure_text(grp, 11) + 20;
            if (x >= cx && x <= cx + cw) {
                wp_group_ = grp;
                update_filtered_wallpapers();
                return;
            }
            cx += cw + 8;
        }
        return;
    }

    // Thumbnail grid hit check
    if (y >= kWpGridY && x >= kAppPadX && x < kAppPadX + kWpCols * kWpCellW) {
        const int col = (x - kAppPadX) / kWpCellW;
        const int vis_row = (y - kWpGridY) / kWpCellH;
        if (col >= 0 && col < kWpCols && vis_row >= 0 && vis_row < kWpVisibleRows) {
            const int idx = (wp_scroll_row_ + vis_row) * kWpCols + col;
            if (idx >= 0 && static_cast<size_t>(idx) < filtered_wp_indices_.size()) {
                const WallpaperEntry& chosen = wallpapers_[filtered_wp_indices_[idx]];
                if (chosen.is_live) {
                    const std::string lw_tool = resolve_lunar_tool("lunar-live-wallpaper");
                    if (chosen.live_id == "__STOP_LIVE__") {
                        spawn_argv_detached({lw_tool.c_str(), "stop", nullptr});
                        active_live_wp_ = ActiveLiveWallpaper{};
                    } else {
                        spawn_argv_detached({lw_tool.c_str(), "start", chosen.live_id.c_str(), nullptr});
                        active_live_wp_.active = true;
                        active_live_wp_.id = chosen.live_id;
                        active_live_wp_.title = chosen.name;
                        active_live_wp_.thumbnail = chosen.path;
                    }
                    gnome_bg_key_.clear();
                    rebuild_background_strip(true, false);
                    panel_dirty_ = true;
                    redraw();
                    popup_dirty_ = true;
                    redraw_popup();
                } else {
                    bool stopped_live = false;
                    if (active_live_wp_.active) {
                        const std::string lw_tool = resolve_lunar_tool("lunar-live-wallpaper");
                        spawn_argv_detached({lw_tool.c_str(), "stop", nullptr});
                        active_live_wp_ = ActiveLiveWallpaper{};
                        gnome_bg_key_.clear();
                        stopped_live = true;
                    }
                    apply_selected_wallpaper(chosen.path, !stopped_live);
                    popup_dirty_ = true;
                    redraw_popup();
                }
            }
        }
    }
}

void Panel::draw_wallpaper_picker() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;

    f_bold.draw_text(popup_canvas_, kAppPadX, 34, "Wallpapers & Custom Backgrounds", 15, 0xf8fafc);
    const std::string count_str = std::to_string(filtered_wp_indices_.size()) + " wallpapers";
    const int cw_count = f_reg.measure_text(count_str, 11);
    f_reg.draw_text(popup_canvas_, popup_w_ - kAppPadX - cw_count - 36, 33, count_str, 11, 0x94a3b8);

    // Top-right Close (X) button
    {
        const float cx = static_cast<float>(popup_w_ - kAppPadX - 13);
        const float cy = 28.0f;
        const bool hov = (popup_hover_x_ >= popup_w_ - kAppPadX - 28 &&
                          popup_hover_y_ >= 14 && popup_hover_y_ <= 44);
        fill_circle_aa(popup_canvas_, cx, cy, 13.0f, hov ? 0xef4444 : 0x262d3b, 1.0f);
        const uint32_t xcol = hov ? 0xffffff : 0xcbd5e1;
        draw_line_aa(popup_canvas_, cx - 4.0f, cy - 4.0f, cx + 4.0f, cy + 4.0f, 1.6f, xcol, 0.95f);
        draw_line_aa(popup_canvas_, cx + 4.0f, cy - 4.0f, cx - 4.0f, cy + 4.0f, 1.6f, xcol, 0.95f);
    }

    // Group tabs ("Live (24+)", "48 Free", "Zorin OS", "Custom", "All")
    int cx = kAppPadX;
    for (const char* grp : kWpGroups) {
        const bool active = (wp_group_ == grp);
        const int cw = f_bold.measure_text(grp, 11) + 20;
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(cx), static_cast<float>(kWpTabY),
                             static_cast<float>(cw), static_cast<float>(kWpTabH),
                             13.0f, active ? 0x2563eb : 0x232936, 1.0f);
        f_bold.draw_text(popup_canvas_, cx + 10, kWpTabY + 17, grp, 11,
                         active ? 0xffffff : 0xcbd5e1);
        cx += cw + 8;
    }

    if (filtered_wp_indices_.empty()) {
        f_reg.draw_text(popup_canvas_, kAppPadX, kWpGridY + 48,
                        "No custom wallpapers found yet. Add .jpg or .png images to ~/Pictures",
                        13, 0x94a3b8);
        return;
    }

    const int start_idx = wp_scroll_row_ * kWpCols;
    for (int r = 0; r < kWpVisibleRows; ++r) {
        for (int c = 0; c < kWpCols; ++c) {
            const int idx = start_idx + r * kWpCols + c;
            if (idx < 0 || static_cast<size_t>(idx) >= filtered_wp_indices_.size()) break;

            const WallpaperEntry& wp = wallpapers_[filtered_wp_indices_[idx]];
            const int cell_x = kAppPadX + c * kWpCellW;
            const int cell_y = kWpGridY + r * kWpCellH;
            const int tx = cell_x + (kWpCellW - kWpThumbW) / 2;
            const int ty = cell_y + 4;
            const bool is_live_stop = (wp.is_live && wp.live_id == "__STOP_LIVE__");
            const bool is_current = wp.is_live
                ? (!is_live_stop && active_live_wp_.active && wp.live_id == active_live_wp_.id)
                : (!active_live_wp_.active &&
                   ((wp.path == current_wp_path_) ||
                    (wallpaper_cycle_ && wp.path == kWallpaperCycleToken)));
            const bool hov = (popup_hover_x_ >= cell_x && popup_hover_x_ < cell_x + kWpCellW &&
                              popup_hover_y_ >= cell_y && popup_hover_y_ < cell_y + kWpCellH);

            if (hov) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(cell_x + 2),
                                     static_cast<float>(cell_y),
                                     static_cast<float>(kWpCellW - 4),
                                     static_cast<float>(kWpCellH - 4),
                                     10.0f, 0x232a38, 1.0f);
            }

            if (is_live_stop) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tx), static_cast<float>(ty),
                                     static_cast<float>(kWpThumbW), static_cast<float>(kWpThumbH),
                                     7.0f, active_live_wp_.active ? 0x2c1622 : 0x1b2230, 1.0f);
                const float rcx = tx + kWpThumbW * 0.5f;
                const float rcy = ty + kWpThumbH * 0.5f - 4.0f;
                fill_rounded_rect_aa(popup_canvas_, rcx - 9.0f, rcy - 9.0f, 18.0f, 18.0f,
                                     3.0f, active_live_wp_.active ? 0xf87171 : 0x64748b, 0.95f);
                f_reg.draw_text(popup_canvas_, tx + 19, ty + kWpThumbH - 10, "Use Static Wallpaper", 10,
                                active_live_wp_.active ? 0xfca5a5 : 0x94a3b8);
            } else if (wp.path == kWallpaperCycleToken) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tx), static_cast<float>(ty),
                                     static_cast<float>(kWpThumbW), static_cast<float>(kWpThumbH),
                                     7.0f, 0x16243b, 1.0f);
                const float rcx = tx + kWpThumbW * 0.5f;
                const float rcy = ty + kWpThumbH * 0.5f - 4.0f;
                draw_arc_aa(popup_canvas_, rcx, rcy, 15.0f, -45.0f, 225.0f, 2.4f, 0x38bdf8, 0.95f);
                draw_line_aa(popup_canvas_, rcx + 8.0f, rcy - 13.0f, rcx + 12.0f, rcy - 6.0f, 2.2f, 0x38bdf8, 0.95f);
                draw_line_aa(popup_canvas_, rcx + 15.0f, rcy - 11.0f, rcx + 12.0f, rcy - 6.0f, 2.2f, 0x38bdf8, 0.95f);
                f_reg.draw_text(popup_canvas_, tx + 24, ty + kWpThumbH - 10, "Auto-Rotate All", 11, 0x93c5fd);
            } else if (wp.path.empty()) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tx), static_cast<float>(ty),
                                     static_cast<float>(kWpThumbW), static_cast<float>(kWpThumbH),
                                     7.0f, 0x152238, 1.0f);
                f_bold.draw_text(popup_canvas_, tx + 42, ty + 46, "LIVE MEDIA", 11, 0x38bdf8);
            } else {
                const ImageBuffer& thumb = get_wallpaper_thumb(wp.path);
                blit_rounded_image(popup_canvas_, thumb, tx, ty, 7.0f);
            }

            if (wp.is_live && !is_live_stop) {
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(tx + kWpThumbW - 40),
                                     static_cast<float>(ty + 6), 34.0f, 16.0f, 8.0f,
                                     is_current ? 0x10b981 : 0x0f172a, 0.90f);
                f_bold.draw_text(popup_canvas_, tx + kWpThumbW - 34, ty + 18, "LIVE", 9,
                                 is_current ? 0xffffff : 0x38bdf8);
            }

            if (is_current) {
                stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(tx - 1),
                                       static_cast<float>(ty - 1),
                                       static_cast<float>(kWpThumbW + 2),
                                       static_cast<float>(kWpThumbH + 2),
                                       8.0f, 2.2f, 0x38bdf8, 1.0f);
            } else {
                stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(tx),
                                       static_cast<float>(ty),
                                       static_cast<float>(kWpThumbW),
                                       static_cast<float>(kWpThumbH),
                                       7.0f, 1.0f, 0xffffff, 0.12f);
            }

            const std::string label = ellipsize(f_reg, wp.name, 11, kWpThumbW);
            const int lw = f_reg.measure_text(label, 11);
            f_reg.draw_text(popup_canvas_, cell_x + (kWpCellW - lw) / 2,
                            ty + kWpThumbH + 17, label, 11,
                            is_current ? 0x38bdf8 : 0xe2e8f0);
        }
    }

    const int total_rows = static_cast<int>(
        (filtered_wp_indices_.size() + kWpCols - 1) / kWpCols);
    if (total_rows > kWpVisibleRows) {
        const float track_h = static_cast<float>(kWpVisibleRows * kWpCellH - 12);
        const float thumb_h = std::max(28.0f, track_h * (static_cast<float>(kWpVisibleRows) / total_rows));
        const float max_scroll = static_cast<float>(total_rows - kWpVisibleRows);
        const float thumb_y = static_cast<float>(kWpGridY + 6) +
                              (track_h - thumb_h) * (static_cast<float>(wp_scroll_row_) / max_scroll);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 10),
                             thumb_y, 4.0f, thumb_h, 2.0f, 0x64748b, 0.85f);
    }

    f_reg.draw_text(popup_canvas_, kAppPadX, popup_h_ - 12,
                    "Click any wallpaper to apply  |  Put custom .jpg/.png in ~/Pictures  |  Esc to close",
                    11, 0x64748b);
}

void Panel::refresh_current_desktop() {
    if (!ewmh_initialized_) return;
    uint32_t num = 4;
    if (xcb_ewmh_get_number_of_desktops_reply(
            &ewmh_, xcb_ewmh_get_number_of_desktops(&ewmh_, screen_idx_), &num, nullptr)) {
        num_desktops_ = std::max<uint32_t>(1u, num);
    }
    uint32_t cur = 0;
    if (xcb_ewmh_get_current_desktop_reply(
            &ewmh_, xcb_ewmh_get_current_desktop(&ewmh_, screen_idx_), &cur, nullptr)) {
        current_desktop_ = cur % num_desktops_;
    } else if (current_desktop_ >= num_desktops_) {
        current_desktop_ = num_desktops_ - 1;
    }
}

void Panel::send_switch_desktop(uint32_t target) {
    if (!ewmh_initialized_) return;
    xcb_ewmh_request_change_current_desktop(&ewmh_, screen_idx_, target, XCB_CURRENT_TIME);
    xcb_flush(conn_);
}

void Panel::send_set_num_desktops(uint32_t count) {
    if (!ewmh_initialized_) return;
    count = std::max<uint32_t>(1u, count);
    xcb_client_message_event_t msg{};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = screen_->root;
    msg.type = ewmh_._NET_NUMBER_OF_DESKTOPS;
    msg.data.data32[0] = count;
    xcb_send_event(conn_, 0, screen_->root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&msg));
    xcb_flush(conn_);
}

void Panel::send_wm_exit() {
    if (lunar_wm_action_atom_ != XCB_ATOM_NONE) {
        xcb_client_message_event_t msg{};
        msg.response_type = XCB_CLIENT_MESSAGE;
        msg.format = 32;
        msg.window = screen_->root;
        msg.type = lunar_wm_action_atom_;
        msg.data.data32[0] = ipc::kWmExit;
        xcb_send_event(conn_, 0, screen_->root,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       reinterpret_cast<const char*>(&msg));
        xcb_flush(conn_);
    }
    running_ = false;
}

void Panel::send_wm_reload_desktop_icons() {
    if (lunar_wm_action_atom_ == XCB_ATOM_NONE) return;
    xcb_client_message_event_t msg{};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = screen_->root;
    msg.type = lunar_wm_action_atom_;
    msg.data.data32[0] = ipc::kWmReloadDesktopIcons;
    xcb_send_event(conn_, 0, screen_->root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&msg));
    xcb_flush(conn_);
}

void Panel::send_toggle_minimize(xcb_window_t win) {
    if (lunar_wm_action_atom_ == XCB_ATOM_NONE) return;
    xcb_client_message_event_t msg{};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = screen_->root;
    msg.type = lunar_wm_action_atom_;
    msg.data.data32[0] = ipc::kWmToggleMinimize;
    msg.data.data32[1] = win;
    xcb_send_event(conn_, 0, screen_->root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&msg));
    xcb_flush(conn_);
}

void Panel::send_activate_window(xcb_window_t win) {
    if (!ewmh_initialized_) return;
    xcb_client_message_event_t msg{};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = win;
    msg.type = ewmh_._NET_ACTIVE_WINDOW;
    msg.data.data32[0] = 2; // pager / panel source
    msg.data.data32[1] = XCB_CURRENT_TIME;
    xcb_send_event(conn_, 0, screen_->root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&msg));
    xcb_flush(conn_);
}

void Panel::send_close_window(xcb_window_t win) {
    if (!ewmh_initialized_) return;
    xcb_client_message_event_t msg{};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = win;
    msg.type = ewmh_._NET_CLOSE_WINDOW;
    msg.data.data32[0] = XCB_CURRENT_TIME;
    msg.data.data32[1] = 2;
    xcb_send_event(conn_, 0, screen_->root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&msg));
    xcb_flush(conn_);
}

void Panel::refresh_client_list() {
    task_items_.clear();
    ws_window_counts_.assign(num_desktops_, 0);
    ws_urgent_.assign(num_desktops_, false);
    if (!ewmh_initialized_) return;

    xcb_ewmh_get_windows_reply_t list{};
    auto cookie = xcb_ewmh_get_client_list(&ewmh_, screen_idx_);
    if (!xcb_ewmh_get_client_list_reply(&ewmh_, cookie, &list, nullptr)) {
        return;
    }

    for (uint32_t i = 0; i < list.windows_len; ++i) {
        const xcb_window_t w = list.windows[i];
        if (w == win_ || w == popup_win_) continue;

        const uint32_t prop_mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_change_window_attributes(conn_, w, XCB_CW_EVENT_MASK, &prop_mask);

        TaskItem item;
        item.window = w;
        item.title = read_window_title(w);
        read_window_wm_class(w, item.wm_instance, item.wm_class);

        uint32_t win_desk = current_desktop_;
        if (xcb_ewmh_get_wm_desktop_reply(
                &ewmh_, xcb_ewmh_get_wm_desktop(&ewmh_, w), &win_desk, nullptr)) {
            // ok
        } else {
            win_desk = current_desktop_;
        }

        bool is_urgent = false;
        xcb_icccm_wm_hints_t wm_hints{};
        if (xcb_icccm_get_wm_hints_reply(conn_, xcb_icccm_get_wm_hints(conn_, w), &wm_hints, nullptr)) {
            if (wm_hints.flags & XCB_ICCCM_WM_HINT_X_URGENCY) {
                is_urgent = true;
            }
        }

        xcb_ewmh_get_atoms_reply_t states{};
        auto st_cookie = xcb_ewmh_get_wm_state(&ewmh_, w);
        if (xcb_ewmh_get_wm_state_reply(&ewmh_, st_cookie, &states, nullptr)) {
            for (uint32_t j = 0; j < states.atoms_len; ++j) {
                if (states.atoms[j] == ewmh_._NET_WM_STATE_HIDDEN) {
                    item.minimized = true;
                } else if (states.atoms[j] == ewmh_._NET_WM_STATE_DEMANDS_ATTENTION) {
                    is_urgent = true;
                }
            }
            xcb_ewmh_get_atoms_reply_wipe(&states);
        }

        if (win_desk == 0xFFFFFFFFu) {
            for (uint32_t d = 0; d < num_desktops_ && d < ws_window_counts_.size(); ++d) {
                ws_window_counts_[d] += 1;
                if (is_urgent) ws_urgent_[d] = true;
            }
        } else if (win_desk < ws_window_counts_.size()) {
            ws_window_counts_[win_desk] += 1;
            if (is_urgent) ws_urgent_[win_desk] = true;
        }

        task_items_.push_back(std::move(item));
    }
    xcb_ewmh_get_windows_reply_wipe(&list);

    // Sync user drag-and-drop task order: remove closed windows, append new ones
    std::erase_if(custom_task_order_, [&](xcb_window_t w) {
        return std::none_of(task_items_.begin(), task_items_.end(),
                            [w](const TaskItem& t) { return t.window == w; });
    });
    for (const auto& t : task_items_) {
        if (std::find(custom_task_order_.begin(), custom_task_order_.end(), t.window) ==
            custom_task_order_.end()) {
            custom_task_order_.push_back(t.window);
        }
    }
    std::unordered_map<xcb_window_t, size_t> rank;
    rank.reserve(custom_task_order_.size());
    for (size_t idx = 0; idx < custom_task_order_.size(); ++idx) {
        rank[custom_task_order_[idx]] = idx;
    }
    std::stable_sort(task_items_.begin(), task_items_.end(),
                     [&](const TaskItem& a, const TaskItem& b) {
                         return rank[a.window] < rank[b.window];
                     });
}

void Panel::read_window_wm_class(xcb_window_t win, std::string& out_instance,
                                 std::string& out_class) const {
    out_instance.clear();
    out_class.clear();
    if (win == XCB_WINDOW_NONE) return;

    auto cookie = xcb_get_property(conn_, 0, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 128);
    UniqueMalloc<xcb_get_property_reply_t> reply(xcb_get_property_reply(conn_, cookie, nullptr));
    if (!reply) return;

    const int len = xcb_get_property_value_length(reply.get());
    if (len <= 0) return;
    const char* raw = static_cast<const char*>(xcb_get_property_value(reply.get()));
    std::string buf(raw, static_cast<size_t>(len));
    const size_t nul1 = buf.find('\0');
    if (nul1 == std::string::npos) {
        out_instance = buf;
        return;
    }
    out_instance = buf.substr(0, nul1);
    const size_t rest = nul1 + 1;
    if (rest < buf.size()) {
        const size_t nul2 = buf.find('\0', rest);
        out_class = (nul2 == std::string::npos) ? buf.substr(rest) : buf.substr(rest, nul2 - rest);
    }
}

namespace {

std::string normalize_id_token(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::vector<std::string> split_quoted_exec_tokens(const std::string& cmd) {
    std::vector<std::string> out;
    std::string cur;
    bool in_tok = false;
    bool in_sq = false;
    bool in_dq = false;
    for (size_t i = 0; i < cmd.size(); ++i) {
        char c = cmd[i];
        if (in_sq) {
            if (c == '\'') in_sq = false;
            else cur.push_back(c);
            in_tok = true;
            continue;
        }
        if (in_dq) {
            if (c == '"') in_dq = false;
            else if (c == '\\' && i + 1 < cmd.size()) cur.push_back(cmd[++i]);
            else cur.push_back(c);
            in_tok = true;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (in_tok) {
                out.push_back(std::move(cur));
                cur.clear();
                in_tok = false;
            }
            continue;
        }
        if (c == '\'') {
            in_sq = true;
            in_tok = true;
        } else if (c == '"') {
            in_dq = true;
            in_tok = true;
        } else if (c == '\\' && i + 1 < cmd.size()) {
            cur.push_back(cmd[++i]);
            in_tok = true;
        } else {
            cur.push_back(c);
            in_tok = true;
        }
    }
    if (in_tok) out.push_back(std::move(cur));
    return out;
}

std::string strip_exec_suffixes_lower(std::string low) {
    static constexpr std::array<const char*, 16> kExts = {
        ".appimage", ".x86_64", ".x86", ".amd64", ".arm64", ".aarch64",
        ".desktop", ".bin", ".run", ".sh", ".py", ".pl", ".rb", ".lua",
        ".out", ".elf"
    };
    bool changed = true;
    while (changed && low.size() > 1) {
        changed = false;
        for (const char* ext : kExts) {
            const size_t elen = std::char_traits<char>::length(ext);
            if (low.size() > elen && low.compare(low.size() - elen, elen, ext) == 0) {
                low.resize(low.size() - elen);
                changed = true;
                break;
            }
        }
    }
    return low;
}

std::string extract_exec_binary(const std::string& exec_cmd) {
    const auto tokens = split_quoted_exec_tokens(exec_cmd);
    bool flatpak_mode = false;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const std::string& tok = tokens[i];
        if (tok == "env" || tok == "/usr/bin/env") continue;
        if (tok.find('=') != std::string::npos && !tok.empty() && tok.front() != '/' && !flatpak_mode) continue;
        if (tok.empty() || tok.front() == '%' || tok.front() == '-') continue;

        const size_t sl = tok.rfind('/');
        std::string base = (sl == std::string::npos) ? tok : tok.substr(sl + 1);
        std::string low = to_lower_copy(base);
        if (low == "flatpak") {
            flatpak_mode = true;
            continue;
        }
        if (flatpak_mode) {
            if (low == "run") continue;
            const size_t dot = low.rfind('.');
            return (dot == std::string::npos) ? low : low.substr(dot + 1);
        }
        if (low == "python3" || low == "python" || low == "sh" || low == "bash") {
            continue;
        }
        return strip_exec_suffixes_lower(low);
    }
    return {};
}

} // namespace

int Panel::match_task_to_pin_score(const TaskItem& task, const DesktopApp& pin) {
    const std::string inst_l = to_lower_copy(task.wm_instance);
    const std::string cls_l = to_lower_copy(task.wm_class);
    const std::string pin_wm_l = to_lower_copy(pin.wm_class);

    if (!pin_wm_l.empty() && (pin_wm_l == cls_l || pin_wm_l == inst_l)) {
        return 100;
    }

    std::string id_stem = to_lower_copy(pin.id);
    if (id_stem.size() > 8 && id_stem.ends_with(".desktop")) {
        id_stem.resize(id_stem.size() - 8);
    }
    const size_t id_dot = id_stem.rfind('.');
    const std::string id_last = (id_dot == std::string::npos) ? id_stem : id_stem.substr(id_dot + 1);

    if (!id_stem.empty() && (id_stem == cls_l || id_stem == inst_l)) return 92;
    if (!id_last.empty() && (id_last == cls_l || id_last == inst_l)) return 90;

    const std::string exec_bin = extract_exec_binary(pin.exec_cmd);
    if (!exec_bin.empty() && (exec_bin == inst_l || exec_bin == cls_l)) {
        return 85;
    }

    // Common desktop class <-> desktop entry aliases
    auto alias_match = [&](const char* a, const char* b) {
        const bool win_is_a = (cls_l == a || inst_l == a);
        const bool pin_is_b = (id_stem == b || id_last == b || exec_bin == b || to_lower_copy(pin.name) == b);
        return win_is_a && pin_is_b;
    };
    if (alias_match("gnome-terminal-server", "org.gnome.terminal") ||
        alias_match("gnome-terminal-server", "gnome-terminal") ||
        alias_match("org.gnome.nautilus", "nautilus") ||
        alias_match("nautilus", "files") ||
        alias_match("brave-browser", "brave") ||
        alias_match("google-chrome", "chrome") ||
        alias_match("code", "visual studio code")) {
        return 82;
    }

    const std::string cls_n = normalize_id_token(cls_l);
    const std::string inst_n = normalize_id_token(inst_l);
    const std::string name_n = normalize_id_token(pin.name);
    if (name_n.size() >= 3 && (name_n == cls_n || name_n == inst_n)) {
        return 72;
    }
    const std::string bin_n = normalize_id_token(exec_bin);
    if (bin_n.size() >= 3 && (bin_n == cls_n || bin_n == inst_n)) {
        return 70;
    }
    if (!pin.id.empty() && pin.id.front() == '/') {
        if (cls_n.size() >= 4 && bin_n.rfind(cls_n, 0) == 0) {
            return 64;
        }
        if (inst_n.size() >= 4 && bin_n.rfind(inst_n, 0) == 0) {
            return 62;
        }
    }

    if (inst_l.empty() && cls_l.empty()) {
        const std::string title_l = to_lower_copy(task.title);
        const std::string pname_l = to_lower_copy(pin.name);
        if (pname_l.size() >= 4 && title_l.find(pname_l) != std::string::npos) {
            return 40;
        }
    }
    return 0;
}

const DesktopApp* Panel::find_app_for_task(const TaskItem& task) const {
    const DesktopApp* best = nullptr;
    int best_score = 0;
    for (const auto& app : app_registry_.apps()) {
        const int sc = match_task_to_pin_score(task, app);
        if (sc > best_score) {
            best_score = sc;
            best = &app;
        }
    }
    return best;
}

std::vector<size_t> Panel::collect_gnome_dock_open_tasks() const {
    std::vector<size_t> out;
    for (size_t i = 0; i < task_items_.size(); ++i) {
        if (settings_.separate_open_windows || task_items_[i].pinned_idx < 0) {
            out.push_back(i);
        }
    }
    return out;
}

std::vector<xcb_window_t> Panel::collect_matching_windows_for_ctx(const TaskbarCtxTarget& target) const {
    std::vector<xcb_window_t> out;
    if (!target.valid) return out;
    const std::string cls_l = to_lower_copy(target.wm_class);
    const std::string inst_l = to_lower_copy(target.wm_instance);
    for (const auto& t : task_items_) {
        bool match = false;
        if (target.has_app && match_task_to_pin_score(t, target.app) > 0) {
            match = true;
        } else if (!cls_l.empty() && to_lower_copy(t.wm_class) == cls_l) {
            match = true;
        } else if (!inst_l.empty() && to_lower_copy(t.wm_instance) == inst_l) {
            match = true;
        } else if (target.window != XCB_WINDOW_NONE && t.window == target.window) {
            match = true;
        }
        if (match) out.push_back(t.window);
    }
    if (out.empty() && target.window != XCB_WINDOW_NONE) {
        out.push_back(target.window);
    }
    return out;
}

void Panel::bind_tasks_to_pins() {
    if (settings_.separate_open_windows) {
        for (auto& t : task_items_) {
            t.pinned_idx = -1;
        }
        return;
    }
    for (auto& t : task_items_) {
        int best_pin = -1;
        int best_score = 0;
        for (size_t i = 0; i < taskbar_pins_.size(); ++i) {
            const int sc = match_task_to_pin_score(t, taskbar_pins_[i]);
            if (sc > best_score) {
                best_score = sc;
                best_pin = static_cast<int>(i);
            }
        }
        t.pinned_idx = best_pin;
    }
}

bool Panel::refresh_recording_status() {
    bool next_active = false;
    std::string next_elapsed;

    const std::string path = lunar_cache_dir() + "/recording.json";
    if (!recording_active_ && ::access(path.c_str(), F_OK) != 0) {
        return false;
    }
    std::ifstream in(path);
    if (in.is_open()) {
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string body = ss.str();

        auto read_int_field = [&](const char* key) -> long long {
            const size_t pos = body.find(key);
            if (pos == std::string::npos) return -1;
            const size_t colon = body.find(':', pos + std::char_traits<char>::length(key));
            if (colon == std::string::npos) return -1;
            size_t p = colon + 1;
            while (p < body.size() && !std::isdigit(static_cast<unsigned char>(body[p])) && body[p] != '-') ++p;
            if (p >= body.size()) return -1;
            return std::strtoll(body.c_str() + p, nullptr, 10);
        };

        const long long pid = read_int_field("\"pid\"");
        const long long started = read_int_field("\"started_at\"");
        if (pid > 1 && kill(static_cast<pid_t>(pid), 0) == 0) {
            bool zombie = false;
            std::ifstream st_in("/proc/" + std::to_string(pid) + "/stat");
            std::string stat_line;
            if (std::getline(st_in, stat_line)) {
                const size_t rparen = stat_line.rfind(')');
                if (rparen != std::string::npos && rparen + 2 < stat_line.size() &&
                    stat_line[rparen + 2] == 'Z') {
                    zombie = true;
                }
            }
            if (!zombie) {
                next_active = true;
                const long long now_s = static_cast<long long>(std::time(nullptr));
                const long long diff = std::max(0LL, started > 0 ? (now_s - started) : 0LL);
                char buf[24]{};
                std::snprintf(buf, sizeof(buf), "%lld:%02lld", diff / 60LL, diff % 60LL);
                next_elapsed = buf;
            }
        }
    }

    const bool changed = (next_active != recording_active_) || (next_elapsed != recording_elapsed_);
    recording_active_ = next_active;
    recording_elapsed_ = std::move(next_elapsed);
    return changed;
}

void Panel::refresh_active_window() {
    xcb_window_t next_active = XCB_WINDOW_NONE;
    if (ewmh_initialized_) {
        auto cookie = xcb_ewmh_get_active_window(&ewmh_, screen_idx_);
        if (!xcb_ewmh_get_active_window_reply(&ewmh_, cookie, &next_active, nullptr)) {
            next_active = XCB_WINDOW_NONE;
        }
    }

    if (next_active == win_ || next_active == popup_win_) {
        next_active = XCB_WINDOW_NONE;
    }

    active_window_ = next_active;
    if (active_window_ != XCB_WINDOW_NONE) {
        const uint32_t prop_mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_change_window_attributes(conn_, active_window_, XCB_CW_EVENT_MASK, &prop_mask);
        active_title_ = read_window_title(active_window_);
    } else {
        active_title_.clear();
    }
}

std::string Panel::read_window_title(xcb_window_t win) const {
    if (win == XCB_WINDOW_NONE) return {};

    if (ewmh_initialized_) {
        xcb_ewmh_get_utf8_strings_reply_t name_reply{};
        auto cookie = xcb_ewmh_get_wm_name(&ewmh_, win);
        if (xcb_ewmh_get_wm_name_reply(&ewmh_, cookie, &name_reply, nullptr)) {
            std::string title(name_reply.strings, name_reply.strings_len);
            xcb_ewmh_get_utf8_strings_reply_wipe(&name_reply);
            if (!title.empty()) return title;
        }
    }

    xcb_icccm_get_text_property_reply_t icccm_name{};
    auto icccm_cookie = xcb_icccm_get_wm_name(conn_, win);
    if (xcb_icccm_get_wm_name_reply(conn_, icccm_cookie, &icccm_name, nullptr)) {
        std::string title(icccm_name.name, icccm_name.name_len);
        xcb_icccm_get_text_property_reply_wipe(&icccm_name);
        if (!title.empty()) return title;
    }

    const xcb_atom_t prop =
        ewmh_initialized_ ? ewmh_._NET_WM_NAME : static_cast<xcb_atom_t>(XCB_ATOM_WM_NAME);
    auto raw_cookie = xcb_get_property(conn_, 0, win, prop, XCB_GET_PROPERTY_TYPE_ANY, 0, 256);
    UniqueMalloc<xcb_get_property_reply_t> raw_reply(
        xcb_get_property_reply(conn_, raw_cookie, nullptr));
    if (raw_reply && xcb_get_property_value_length(raw_reply.get()) > 0) {
        return std::string(static_cast<const char*>(xcb_get_property_value(raw_reply.get())),
                           static_cast<size_t>(xcb_get_property_value_length(raw_reply.get())));
    }

    return "Window";
}

std::string Panel::format_clock() const {
    const std::time_t now = std::time(nullptr);
    std::tm tm_now{};
    localtime_r(&now, &tm_now);

    std::string fmt;
    if (settings_.clock_show_date) {
        fmt += "%b %e  ";
    }
    if (settings_.clock_24h) {
        fmt += settings_.clock_show_seconds ? "%H:%M:%S" : "%H:%M";
    } else {
        fmt += settings_.clock_show_seconds ? "%I:%M:%S %p" : "%I:%M %p";
    }

    char buf[64]{};
    std::strftime(buf, sizeof(buf), fmt.c_str(), &tm_now);
    std::string out(buf);
    if (settings_.clock_show_date) {
        for (size_t i = 0; i < out.size() && i < 3; ++i) {
            out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
        }
    }
    return out;
}

void Panel::draw_status_icons(int right_edge_x) {
    const float cy = static_cast<float>(height_) * 0.5f;
    const uint32_t fg = 0xebedf0;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);

    // Quick Settings cluster on right
    const float cluster_w = 82.0f;
    const float cluster_x = static_cast<float>(right_edge_x) - cluster_w;
    tray_hit_min_x_ = static_cast<int16_t>(cluster_x);
    if (popup_kind_ == PopupKind::QuickSettings) {
        fill_rounded_rect_aa(canvas_, cluster_x, 3.0f, cluster_w,
                             static_cast<float>(height_ - 6), 6.0f, acc_fill, 0.35f);
        stroke_rounded_rect_aa(canvas_, cluster_x + 0.5f, 3.5f, cluster_w - 1.0f,
                               static_cast<float>(height_ - 7), 6.0f, 1.0f, acc, 0.72f);
    }

    // 1. Power icon (rightmost)
    const float pwr_cx = static_cast<float>(right_edge_x - 16);
    draw_arc_aa(canvas_, pwr_cx, cy + 0.5f, 5.0f, -55.0f, 180.0f, 1.5f, fg, 0.92f);
    draw_arc_aa(canvas_, pwr_cx, cy + 0.5f, 5.0f, -180.0f, -125.0f, 1.5f, fg, 0.92f);
    draw_line_aa(canvas_, pwr_cx, cy - 6.0f, pwr_cx, cy + 0.2f, 1.6f, fg, 0.95f);

    // 2. Speaker / volume icon
    const float spk_x = pwr_cx - 26.0f;
    fill_rounded_rect_aa(canvas_, spk_x - 5.0f, cy - 2.5f, 4.0f, 5.0f, 1.0f, fg, 0.92f);
    draw_line_aa(canvas_, spk_x - 2.0f, cy - 2.0f, spk_x + 2.0f, cy - 5.0f, 1.6f, fg, 0.92f);
    draw_line_aa(canvas_, spk_x + 2.0f, cy - 5.0f, spk_x + 2.0f, cy + 5.0f, 1.6f, fg, 0.92f);
    draw_line_aa(canvas_, spk_x - 2.0f, cy + 2.0f, spk_x + 2.0f, cy + 5.0f, 1.6f, fg, 0.92f);
    draw_arc_aa(canvas_, spk_x + 2.5f, cy, 4.0f, -45.0f, 45.0f, 1.3f, fg, 0.85f);
    draw_arc_aa(canvas_, spk_x + 2.5f, cy, 6.8f, -42.0f, 42.0f, 1.3f, fg, 0.70f);

    // 3. Wi-Fi signal icon
    const float wifi_cx = spk_x - 24.0f;
    const float wifi_cy = cy + 4.0f;
    fill_circle_aa(canvas_, wifi_cx, wifi_cy, 1.3f, fg, 0.95f);
    draw_arc_aa(canvas_, wifi_cx, wifi_cy, 4.2f, -135.0f, -45.0f, 1.4f, fg, 0.90f);
    draw_arc_aa(canvas_, wifi_cx, wifi_cy, 7.6f, -135.0f, -45.0f, 1.4f, fg, 0.85f);

    // 4. Notification Bell icon + unread badge just left of Quick Settings cluster
    {
        const int notif_right = static_cast<int>(cluster_x) - 6;
        const bool notif_open = (popup_kind_ == PopupKind::NotificationCenter);
        const FontRenderer& nf = has_bold_font_ ? font_bold_ : font_regular_;
        const std::string badge_str =
            notify_state_.unread_count > 99
                ? "99+"
                : (notify_state_.unread_count > 0 ? std::to_string(notify_state_.unread_count) : std::string{});
        const int badge_w = badge_str.empty() ? 0 : nf.measure_text(badge_str, 9);
        const int notif_w = badge_str.empty() ? 24 : std::clamp(badge_w + 26, 38, 54);
        const int notif_left = std::max(8, notif_right - notif_w);
        notif_hit_min_x_ = static_cast<int16_t>(notif_left);
        notif_hit_max_x_ = static_cast<int16_t>(notif_right);

        const float pill_h = std::min<float>(20.0f, static_cast<float>(height_) - 6.0f);
        const float pill_y = (static_cast<float>(height_) - pill_h) * 0.5f;
        const float rad = badge_str.empty() ? 5.0f : pill_h * 0.5f;
        const uint32_t pill_col = notif_open
                                      ? acc_fill
                                      : (notify_state_.dnd
                                             ? 0x6366f1
                                             : (notify_state_.unread_count > 0 ? acc : 0xffffff));
        const float pill_a = notif_open
                                 ? 0.55f
                                 : (notify_state_.dnd
                                        ? 0.24f
                                        : (notify_state_.unread_count > 0 ? 0.22f : 0.10f));
        fill_rounded_rect_aa(canvas_, static_cast<float>(notif_left), pill_y,
                             static_cast<float>(notif_right - notif_left), pill_h,
                             rad, pill_col, pill_a);
        if (notif_open || notify_state_.unread_count > 0 || notify_state_.dnd) {
            stroke_rounded_rect_aa(canvas_, static_cast<float>(notif_left) + 0.5f, pill_y + 0.5f,
                                   static_cast<float>(notif_right - notif_left - 1), pill_h - 1.0f,
                                   std::max(1.0f, rad - 0.5f), 1.0f,
                                   notify_state_.dnd ? 0x818cf8 : acc, notif_open ? 0.88f : 0.65f);
        }

        // Vector bell icon
        const float bx = static_cast<float>(notif_left) + (badge_str.empty() ? 12.0f : 11.5f);
        const uint32_t bell_col = notif_open ? 0xffffff : (notify_state_.dnd ? 0xa5b4fc : fg);
        const float bell_a = notify_state_.dnd ? 0.72f : 0.94f;
        draw_arc_aa(canvas_, bx, cy - 0.5f, 4.3f, -180.0f, 0.0f, 1.4f, bell_col, bell_a);
        draw_line_aa(canvas_, bx - 4.3f, cy - 0.5f, bx - 5.2f, cy + 3.2f, 1.4f, bell_col, bell_a);
        draw_line_aa(canvas_, bx + 4.3f, cy - 0.5f, bx + 5.2f, cy + 3.2f, 1.4f, bell_col, bell_a);
        draw_line_aa(canvas_, bx - 5.5f, cy + 3.3f, bx + 5.5f, cy + 3.3f, 1.4f, bell_col, bell_a);
        fill_circle_aa(canvas_, bx, cy + 5.2f, 1.4f, bell_col, bell_a);
        fill_circle_aa(canvas_, bx, cy - 5.4f, 1.1f, bell_col, bell_a);

        if (notify_state_.dnd) {
            // Diagonal DND slash
            draw_line_aa(canvas_, bx - 5.5f, cy - 5.0f, bx + 5.5f, cy + 5.5f, 1.6f, 0xf87171, 0.96f);
        }
        if (!badge_str.empty()) {
            const int b_x = notif_left + 19;
            fill_rounded_rect_aa(canvas_, static_cast<float>(b_x - 2), cy - 6.5f,
                                 static_cast<float>(badge_w + 8), 13.0f, 6.5f,
                                 notify_state_.dnd ? 0x6366f1 : 0xef4444, 0.94f);
            nf.draw_text(canvas_, b_x + 2, static_cast<int>(cy) + 3, badge_str, 9, 0xffffff);
        }
    }

    // 5. Terminal launcher icon (">_") just left of the Notification Bell
    const float term_cx = static_cast<float>(notif_hit_min_x_) - 16.0f;
    term_hit_min_x_ = static_cast<int16_t>(term_cx - 12);
    term_hit_max_x_ = static_cast<int16_t>(term_cx + 11);
    fill_rounded_rect_aa(canvas_, term_cx - 8.5f, cy - 6.0f, 17.0f, 12.0f, 2.5f, 0xffffff, 0.14f);
    stroke_rounded_rect_aa(canvas_, term_cx - 8.0f, cy - 5.5f, 16.0f, 11.0f, 2.5f, 0.8f, acc, 0.30f);
    draw_line_aa(canvas_, term_cx - 5.0f, cy - 2.5f, term_cx - 2.0f, cy, 1.4f, fg, 0.92f);
    draw_line_aa(canvas_, term_cx - 5.0f, cy + 2.5f, term_cx - 2.0f, cy, 1.4f, fg, 0.92f);
    draw_line_aa(canvas_, term_cx + 0.5f, cy + 2.5f, term_cx + 4.5f, cy + 2.5f, 1.4f, fg, 0.92f);

    // 5. Gemini Live orb icon just left of the Terminal icon
    const float live_cx = term_cx - 26.0f;
    live_hit_min_x_ = static_cast<int16_t>(live_cx - 12);
    live_hit_max_x_ = static_cast<int16_t>(live_cx + 11);
    uint32_t orb_col = acc;
    float orb_alpha = 0.78f;
    if (live_status_.status == "live" || live_status_.status == "connecting" ||
        live_status_.status == "speaking") {
        orb_col = 0x34d399;
        orb_alpha = 0.96f;
    } else if (live_status_.status == "error" || live_status_.status == "no_key" || live_status_.status == "needs_key") {
        orb_col = 0xf59e0b;
        orb_alpha = 0.92f;
    }
    fill_circle_aa(canvas_, live_cx, cy, 7.5f, orb_col, 0.22f);
    stroke_circle_aa(canvas_, live_cx, cy, 6.2f, 1.4f, orb_col, orb_alpha);
    fill_circle_aa(canvas_, live_cx, cy, 2.6f, orb_col, orb_alpha);

    // 6. Background & Running Apps status icon / badge pill just left of Gemini Live orb
    {
        const int bg_right = live_hit_min_x_ - 6;
        const bool bg_open = (popup_kind_ == PopupKind::BackgroundApps);
        const FontRenderer& bg_font = has_bold_font_ ? font_bold_ : font_regular_;
        const std::string cnt_str = bg_only_count_ > 0 ? std::to_string(bg_only_count_) : std::string{};
        const int cnt_w = cnt_str.empty() ? 0 : bg_font.measure_text(cnt_str, 10);
        const int bg_w = cnt_str.empty() ? 22 : std::clamp(cnt_w + 24, 36, 48);
        const int bg_left = std::max(8, bg_right - bg_w);
        bg_hit_min_x_ = static_cast<int16_t>(bg_left);
        bg_hit_max_x_ = static_cast<int16_t>(bg_right);

        const float pill_h = std::min<float>(20.0f, static_cast<float>(height_) - 6.0f);
        const float pill_y = (static_cast<float>(height_) - pill_h) * 0.5f;
        const float rad = bg_only_count_ > 0 ? pill_h * 0.5f : 5.0f;
        const uint32_t bg_fill_col = bg_open ? acc_fill : (bg_only_count_ > 0 ? 0xf59e0b : 0xffffff);
        const float bg_fill_a = bg_open ? 0.55f : (bg_only_count_ > 0 ? 0.22f : 0.10f);
        fill_rounded_rect_aa(canvas_, static_cast<float>(bg_left), pill_y,
                             static_cast<float>(bg_right - bg_left), pill_h,
                             rad, bg_fill_col, bg_fill_a);
        if (bg_open || bg_only_count_ > 0) {
            stroke_rounded_rect_aa(canvas_, static_cast<float>(bg_left) + 0.5f, pill_y + 0.5f,
                                   static_cast<float>(bg_right - bg_left - 1), pill_h - 1.0f,
                                   std::max(1.0f, rad - 0.5f), 1.0f,
                                   bg_open ? acc : 0xfbbf24, bg_open ? 0.85f : 0.65f);
        }

        // Stacked-layers glyph
        const float gx = static_cast<float>(bg_left) + (cnt_str.empty() ? 11.0f : 11.5f);
        const uint32_t ico_col = bg_open ? 0xffffff : (bg_only_count_ > 0 ? 0xfcd34d : fg);
        draw_line_aa(canvas_, gx - 5.0f, cy - 3.0f, gx, cy - 5.5f, 1.4f, ico_col, 0.95f);
        draw_line_aa(canvas_, gx, cy - 5.5f, gx + 5.0f, cy - 3.0f, 1.4f, ico_col, 0.95f);
        draw_line_aa(canvas_, gx - 5.0f, cy - 3.0f, gx, cy - 0.5f, 1.4f, ico_col, 0.95f);
        draw_line_aa(canvas_, gx + 5.0f, cy - 3.0f, gx, cy - 0.5f, 1.4f, ico_col, 0.95f);
        draw_line_aa(canvas_, gx - 5.0f, cy + 1.0f, gx, cy + 3.5f, 1.3f, ico_col, 0.85f);
        draw_line_aa(canvas_, gx + 5.0f, cy + 1.0f, gx, cy + 3.5f, 1.3f, ico_col, 0.85f);
        draw_line_aa(canvas_, gx - 5.0f, cy + 4.2f, gx, cy + 6.5f, 1.2f, ico_col, 0.72f);
        draw_line_aa(canvas_, gx + 5.0f, cy + 4.2f, gx, cy + 6.5f, 1.2f, ico_col, 0.72f);

        if (!cnt_str.empty()) {
            bg_font.draw_text(canvas_, bg_left + 19, static_cast<int>(cy) + 4, cnt_str, 10,
                              bg_open ? 0xffffff : 0xfef3c7);
        }
    }

    // 7. Active Screen Recording pill ("● REC M:SS") just left of Background Apps pill
    rec_hit_min_x_ = 0;
    rec_hit_max_x_ = -1;
    if (recording_active_) {
        const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
        const std::string rec_lbl = "REC " + (recording_elapsed_.empty() ? "0:00" : recording_elapsed_);
        const int lbl_w = f_bold.measure_text(rec_lbl, 10);
        const int rec_w = lbl_w + 22;
        const int rec_h = std::min<int>(22, static_cast<int>(height_) - 6);
        const int rec_y = (static_cast<int>(height_) - rec_h) / 2;
        const int rec_right = bg_hit_min_x_ - 6;
        const int rec_x = std::max(8, rec_right - rec_w);
        rec_hit_min_x_ = static_cast<int16_t>(rec_x);
        rec_hit_max_x_ = static_cast<int16_t>(rec_right);

        const float rad = static_cast<float>(rec_h) * 0.5f;
        fill_rounded_rect_aa(canvas_, static_cast<float>(rec_x), static_cast<float>(rec_y),
                             static_cast<float>(rec_right - rec_x), static_cast<float>(rec_h),
                             rad, 0x991b1b, 0.96f);
        stroke_rounded_rect_aa(canvas_, static_cast<float>(rec_x) + 0.5f, static_cast<float>(rec_y) + 0.5f,
                               static_cast<float>(rec_right - rec_x - 1), static_cast<float>(rec_h - 1),
                               rad - 0.5f, 1.0f, 0xef4444, 0.95f);
        fill_circle_aa(canvas_, static_cast<float>(rec_x) + 10.0f, cy, 3.2f, 0xfca5a5, 0.98f);
        f_bold.draw_text(canvas_, rec_x + 17, rec_y + rec_h / 2 + 4, rec_lbl, 10, 0xffffff);
    }

    // 8. Collapsible System Tray chevron button (^ / v) just left of REC / Background Apps
    sni_arrow_min_x_ = 0;
    sni_arrow_max_x_ = -1;
    {
        const int right_x = (recording_active_ && rec_hit_min_x_ > 8) ? (rec_hit_min_x_ - 6) : (bg_hit_min_x_ - 6);
        const int btn_w = 22;
        const int btn_h = std::min<int>(20, static_cast<int>(height_) - 6);
        if (right_x - btn_w > 120) {
            const int x1 = right_x - btn_w;
            const int x2 = right_x;
            const float by = (static_cast<float>(height_) - static_cast<float>(btn_h)) * 0.5f;
            const bool tray_open = (popup_kind_ == PopupKind::SystemTray);
            const bool has_items = !tray_items_.empty();

            sni_arrow_min_x_ = static_cast<int16_t>(x1);
            sni_arrow_max_x_ = static_cast<int16_t>(x2);

            fill_rounded_rect_aa(canvas_, static_cast<float>(x1), by,
                                 static_cast<float>(btn_w), static_cast<float>(btn_h),
                                 6.0f, tray_open ? acc_fill : 0xffffff,
                                 tray_open ? 0.62f : (has_items ? 0.12f : 0.06f));
            if (tray_open || has_items) {
                stroke_rounded_rect_aa(canvas_, static_cast<float>(x1) + 0.5f, by + 0.5f,
                                       static_cast<float>(btn_w - 1), static_cast<float>(btn_h - 1),
                                       5.5f, 1.0f, tray_open ? acc : 0x64748b,
                                       tray_open ? 0.85f : 0.42f);
            }

            // Crisp chevron arrow (^ when bottom bar & closed, flips when open or top bar)
            const float cx = static_cast<float>(x1) + static_cast<float>(btn_w) * 0.5f;
            const bool point_up = is_bottom_bar() ? !tray_open : tray_open;
            const float tip_y = point_up ? (cy - 2.6f) : (cy + 2.6f);
            const float leg_y = point_up ? (cy + 2.2f) : (cy - 2.2f);
            const uint32_t chev_col = tray_open ? 0xffffff : (has_items ? 0xf1f5f9 : 0x94a3b8);
            draw_line_aa(canvas_, cx - 4.2f, leg_y, cx, tip_y, 1.6f, chev_col, 0.95f);
            draw_line_aa(canvas_, cx, tip_y, cx + 4.2f, leg_y, 1.6f, chev_col, 0.95f);

            // Subtle accent dot in top-right corner when tray items are present
            if (has_items && !tray_open) {
                fill_circle_aa(canvas_, static_cast<float>(x2) - 4.0f, by + 4.0f, 2.0f, acc, 0.95f);
            }
        }
    }
}

void Panel::redraw() {
    if (!panel_mapped_ || is_taskbar_hidden()) return;
    if (backbuf_ == XCB_PIXMAP_NONE || gc_ == XCB_NONE) return;

    std::copy_n(bg_strip_.pixels.begin(),
                std::min(bg_strip_.pixels.size(), canvas_.pixels.size()),
                canvas_.pixels.begin());

    bind_tasks_to_pins();

    int unpinned_count = 0;
    for (const auto& t : task_items_) {
        if (t.pinned_idx < 0) ++unpinned_count;
    }

    const float cy = static_cast<float>(height_) * 0.5f;
    const int baseline_y = static_cast<int>(height_ / 2 + 4);
    const FontRenderer& clock_font = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& title_font = has_regular_font_ ? font_regular_ : font_bold_;
    const FontRenderer& icon_font = has_bold_font_ ? font_bold_ : font_regular_;
    const std::string clock_str = last_clock_.empty() ? format_clock() : last_clock_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);
    pinned_hit_items_.clear();
    ws_pill_hits_.clear();

    auto draw_workspace_dots = [&](float start_x) -> float {
        float wx = start_x;
        const float pill_h = std::min<float>(20.0f, static_cast<float>(height_) - 6.0f);
        const float pill_y = (static_cast<float>(height_) - pill_h) * 0.5f;
        const float gap = 4.0f;
        const FontRenderer& wf = has_bold_font_ ? font_bold_ : font_regular_;

        // Show up to 8 pills in a sliding window centered on current_desktop_ so unlimited
        // workspaces (10, 50, 100+) stay compact and never overflow the taskbar.
        const uint32_t max_vis = 8;
        uint32_t win_start = 0;
        uint32_t win_end = num_desktops_;
        if (num_desktops_ > max_vis) {
            const uint32_t half = max_vis / 2;
            if (current_desktop_ <= half) {
                win_start = 0;
            } else if (current_desktop_ + (max_vis - half) >= num_desktops_) {
                win_start = num_desktops_ - max_vis;
            } else {
                win_start = current_desktop_ - half;
            }
            win_end = win_start + max_vis;
        }

        for (uint32_t i = win_start; i < win_end; ++i) {
            const bool active = (i == current_desktop_);
            const bool occupied = (i < ws_window_counts_.size() && ws_window_counts_[i] > 0);
            const bool urgent = (i < ws_urgent_.size() && ws_urgent_[i] && !active);
            const std::string num_s = std::to_string(i + 1);
            const int tw = wf.measure_text(num_s, 10);
            const float pill_w = static_cast<float>(std::max(22, tw + 10));

            const uint32_t fill_col = active
                                          ? acc_fill
                                          : (urgent ? 0xef4444 : 0xffffff);
            const float fill_a = active
                                     ? 0.68f
                                     : (urgent ? 0.38f : (occupied ? 0.13f : 0.055f));
            fill_rounded_rect_aa(canvas_, wx, pill_y, pill_w, pill_h, 6.0f, fill_col, fill_a);

            if (active || urgent || occupied) {
                const uint32_t border_col = active ? acc : (urgent ? 0xf87171 : 0x64748b);
                const float border_a = active ? 0.94f : (urgent ? 0.90f : 0.45f);
                stroke_rounded_rect_aa(canvas_, wx + 0.5f, pill_y + 0.5f,
                                       pill_w - 1.0f, pill_h - 1.0f, 5.5f, 1.0f,
                                       border_col, border_a);
            }

            const uint32_t txt_col = active ? 0xffffff : (urgent ? 0xfecaca : (occupied ? 0xe2e8f0 : 0x94a3b8));
            wf.draw_text(canvas_, static_cast<int>(wx) + std::max(3, (static_cast<int>(pill_w) - tw) / 2),
                         static_cast<int>(cy) + 3, num_s, 10, txt_col);

            if (urgent) {
                fill_circle_aa(canvas_, wx + pill_w * 0.5f, pill_y + pill_h - 2.3f, 1.7f, 0xfca5a5, 0.98f);
            } else if (occupied && !active) {
                fill_circle_aa(canvas_, wx + pill_w * 0.5f, pill_y + pill_h - 2.2f, 1.5f, acc, 0.92f);
            }

            ws_pill_hits_.push_back(WsPillHit{
                i,
                static_cast<int16_t>(wx),
                static_cast<int16_t>(wx + pill_w)
            });
            wx += pill_w + gap;
        }

        // "+" button pill to dynamically add unlimited workspaces (RMB removes trailing workspace)
        const float add_w = 20.0f;
        fill_rounded_rect_aa(canvas_, wx, pill_y, add_w, pill_h, 6.0f, 0xffffff, 0.08f);
        stroke_rounded_rect_aa(canvas_, wx + 0.5f, pill_y + 0.5f,
                               add_w - 1.0f, pill_h - 1.0f, 5.5f, 1.0f, 0x64748b, 0.42f);
        const float pcx = wx + add_w * 0.5f;
        draw_line_aa(canvas_, pcx - 3.6f, cy, pcx + 3.6f, cy, 1.4f, 0xe2e8f0, 0.92f);
        draw_line_aa(canvas_, pcx, cy - 3.6f, pcx, cy + 3.6f, 1.4f, 0xe2e8f0, 0.92f);
        ws_add_min_x_ = static_cast<int16_t>(wx);
        ws_add_max_x_ = static_cast<int16_t>(wx + add_w);
        wx += add_w + gap;

        return wx;
    };

    auto draw_apps_3x3 = [&](float x0, float step, float dot_r, uint32_t col) {
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                fill_circle_aa(canvas_, x0 + c * step, cy - step + r * step, dot_r, col, 0.95f);
            }
        }
    };

    auto draw_pinned_strip = [&](int& tx, int max_x, int btn_w, int gap, int icon_sz,
                                 float pad_y, float radius, float idle_bg_alpha) -> int {
        int drawn_pins = 0;
        for (size_t pin_idx = 0; pin_idx < taskbar_pins_.size(); ++pin_idx) {
            if (tx + btn_w > max_x) break;
            const DesktopApp& pin_app = taskbar_pins_[pin_idx];

            PinnedItem pitem;
            pitem.app = pin_app;
            pitem.x1 = static_cast<int16_t>(tx);
            pitem.x2 = static_cast<int16_t>(tx + btn_w);
            bool any_visible = false;
            for (const auto& t : task_items_) {
                const bool belongs = settings_.separate_open_windows
                    ? (match_task_to_pin_score(t, pin_app) > 0)
                    : (t.pinned_idx == static_cast<int>(pin_idx));
                if (belongs) {
                    pitem.running_windows.push_back(t.window);
                    if (!t.minimized) any_visible = true;
                    if (t.window == active_window_ && !t.minimized) {
                        pitem.has_active = true;
                    }
                }
            }
            pitem.all_minimized = (!pitem.running_windows.empty() && !any_visible);

            const float bg_alpha = pitem.has_active
                ? 0.22f
                : (!pitem.running_windows.empty() ? (pitem.all_minimized ? 0.09f : 0.14f) : idle_bg_alpha);
            fill_rounded_rect_aa(canvas_, static_cast<float>(tx), pad_y,
                                 static_cast<float>(btn_w), static_cast<float>(height_) - 2.0f * pad_y,
                                 radius, 0xffffff, bg_alpha);
            if (task_drag_active_ && task_drag_kind_ == TaskDragKind::Pinned &&
                pin_app.id == task_drag_pin_id_) {
                stroke_rounded_rect_aa(canvas_, static_cast<float>(tx) + 0.5f, pad_y + 0.5f,
                                       static_cast<float>(btn_w) - 1.0f,
                                       static_cast<float>(height_) - 2.0f * pad_y - 1.0f,
                                       radius, 1.8f, acc, 0.96f);
            }
            app_registry_.draw_app_icon(canvas_, pin_app,
                                        tx + (btn_w - icon_sz) / 2,
                                        (static_cast<int>(height_) - icon_sz) / 2,
                                        icon_sz, icon_font);

            if (!pitem.running_windows.empty()) {
                const bool compact_bar = (height_ < 40);
                const float line_w = pitem.has_active
                    ? (compact_bar ? 14.0f : std::clamp(static_cast<float>(btn_w) - 12.0f, 14.0f, 22.0f))
                    : (compact_bar ? 8.0f : 10.0f);
                const float line_h = compact_bar ? 2.0f : (pitem.has_active ? 2.8f : 2.2f);
                const float line_y = static_cast<float>(height_) - (compact_bar ? 3.0f : 4.0f);
                const float line_x = static_cast<float>(tx) + (static_cast<float>(btn_w) - line_w) * 0.5f;
                const uint32_t line_col = pitem.all_minimized ? 0x94a3b8 : acc;
                fill_rounded_rect_aa(canvas_, line_x, line_y, line_w, line_h, line_h * 0.5f,
                                     line_col, pitem.has_active ? 0.98f : 0.85f);
                if (!compact_bar && pitem.running_windows.size() > 1) {
                    fill_circle_aa(canvas_, line_x + line_w + 3.0f, line_y + line_h * 0.5f,
                                   1.4f, line_col, 0.90f);
                }
            }

            pinned_hit_items_.push_back(std::move(pitem));
            ++drawn_pins;
            tx += btn_w + gap;
        }
        if (drawn_pins < static_cast<int>(taskbar_pins_.size())) {
            unpinned_count = 0;
            for (auto& t : task_items_) {
                if (t.pinned_idx >= drawn_pins) t.pinned_idx = -1;
                if (t.pinned_idx < 0) ++unpinned_count;
            }
        }
        return drawn_pins;
    };

    auto draw_task_pills = [&](int& tx, int max_x, int pill_w, int gap, float pad_y,
                               float radius, int font_px, bool centered_indicator) {
        for (auto& item : task_items_) {
            if (item.pinned_idx >= 0) {
                item.x1 = 0;
                item.x2 = -1;
                continue;
            }
            if (tx + pill_w > max_x) {
                item.x1 = 0;
                item.x2 = -1;
                continue;
            }
            item.x1 = static_cast<int16_t>(tx);
            item.x2 = static_cast<int16_t>(tx + pill_w);

            const bool is_active = (item.window == active_window_ && !item.minimized);
            const float bg_alpha = is_active ? 0.22f : (item.minimized ? 0.04f : 0.10f);
            fill_rounded_rect_aa(canvas_, static_cast<float>(tx), pad_y,
                                 static_cast<float>(pill_w), static_cast<float>(height_) - 2.0f * pad_y,
                                 radius, 0xffffff, bg_alpha);
            if (task_drag_active_ && task_drag_kind_ == TaskDragKind::Task &&
                item.window == task_drag_win_) {
                stroke_rounded_rect_aa(canvas_, static_cast<float>(tx) + 0.5f, pad_y + 0.5f,
                                       static_cast<float>(pill_w) - 1.0f,
                                       static_cast<float>(height_) - 2.0f * pad_y - 1.0f,
                                       radius, 1.8f, acc, 0.96f);
            }
            if (is_active) {
                if (centered_indicator) {
                    fill_rounded_rect_aa(canvas_, static_cast<float>(tx + pill_w / 2 - 12),
                                         static_cast<float>(height_ - 4),
                                         24.0f, 2.5f, 1.2f, acc, 0.98f);
                } else {
                    fill_rounded_rect_aa(canvas_, static_cast<float>(tx + 8),
                                         static_cast<float>(height_ - 3),
                                         static_cast<float>(pill_w - 16), 2.0f, 1.0f, acc, 0.96f);
                }
            } else if (centered_indicator) {
                fill_circle_aa(canvas_, static_cast<float>(tx + pill_w / 2),
                               static_cast<float>(height_ - 3), 1.8f, 0x94a3b8, 0.85f);
            }
            const std::string label = ellipsize(title_font, item.title, font_px, pill_w - 16);
            title_font.draw_text(canvas_, tx + 8, baseline_y, label, font_px,
                                 item.minimized ? 0x94a3b8 : 0xf1f5f9);
            tx += pill_w + gap;
        }
    };

    if (is_taskbar_style()) {
        const bool is_dock = is_floating_dock();
        if (is_dock) {
            fill_rect_alpha(canvas_, 18, 1, std::max(0, static_cast<int>(width_) - 36), 1, 0xffffff, 0.20f);
            stroke_rounded_rect_aa(canvas_, 0.5f, 0.5f,
                                   static_cast<float>(width_) - 1.0f,
                                   static_cast<float>(height_) - 1.0f,
                                   15.5f, 1.0f, 0xffffff, 0.22f);
        } else {
            fill_rect_alpha(canvas_, 0, is_bottom_bar() ? 0 : static_cast<int>(height_) - 1,
                            width_, 1, 0xffffff, 0.14f);
        }

        // 1. Left Workspace indicator pill
        ws_hit_min_x_ = is_dock ? 12 : 8;
        const float ws_end_x = draw_workspace_dots(is_dock ? 18.0f : 14.0f);
        ws_hit_max_x_ = static_cast<int16_t>(ws_end_x + 4.0f);

        // 2. Right Clock + System Tray
        const int clock_w = clock_font.measure_text(clock_str, 12);
        const int right_pad = is_dock ? 18 : 14;
        const int clock_x = static_cast<int>(width_) - clock_w - right_pad;
        clock_font.draw_text(canvas_, clock_x, baseline_y, clock_str, 12, 0xf3f4f6);
        draw_status_icons(clock_x - 10);

        // 3. Centered cluster: Start Grid + Pinned Apps + unpinned Running window pills
        const int right_bound = status_left_edge();
        const int start_w = is_dock ? 40 : 36;
        const int pin_btn_w = is_dock ? 40 : 34;
        const int pin_icon_sz = is_dock ? 30 : 24;
        const int pin_gap = is_dock ? 8 : 6;
        const int n_pins = static_cast<int>(taskbar_pins_.size());
        const int pins_w = n_pins > 0 ? (n_pins * pin_btn_w + (n_pins - 1) * pin_gap + 10) : 0;
        const int n_items = unpinned_count;
        const int gap = 6;
        const int avail_for_tasks = std::max(0, right_bound - ws_hit_max_x_ - start_w - pins_w - 60);
        const int pill_w = n_items > 0
            ? std::clamp((avail_for_tasks - gap * (n_items - 1)) / n_items, 64, 136)
            : 0;
        const int tasks_w = n_items > 0 ? (n_items * pill_w + (n_items - 1) * gap + 12) : 0;
        const int total_center_w = start_w + pins_w + tasks_w;
        int cx = std::max(ws_hit_max_x_ + 16, (static_cast<int>(width_) - total_center_w) / 2);
        if (cx + total_center_w > right_bound - 12) {
            cx = std::max(ws_hit_max_x_ + 12, right_bound - 12 - total_center_w);
        }

        // Start / App Menu button
        apps_hit_min_x_ = static_cast<int16_t>(cx);
        apps_hit_max_x_ = static_cast<int16_t>(cx + start_w);
        const float start_r = is_dock ? 10.0f : 8.0f;
        fill_rounded_rect_aa(canvas_, static_cast<float>(cx), 6.0f,
                             static_cast<float>(start_w), static_cast<float>(height_ - 12),
                             start_r, popup_kind_ == PopupKind::AppMenu ? acc_fill : 0xffffff,
                             popup_kind_ == PopupKind::AppMenu ? 0.90f : 0.11f);
        draw_apps_3x3(static_cast<float>(cx) + (start_w - 12.0f) * 0.5f, 6.0f, 1.6f,
                       popup_kind_ == PopupKind::AppMenu ? 0xffffff : acc);

        // Pinned Apps + Unpinned Running Window Pills
        int tx = cx + start_w + 10;
        const int drawn_pins = draw_pinned_strip(
            tx, right_bound - 10, pin_btn_w, pin_gap, pin_icon_sz,
            is_dock ? 6.0f : 5.0f, is_dock ? 10.0f : 8.0f, is_dock ? 0.10f : 0.08f);

        if (drawn_pins > 0 && unpinned_count > 0 && tx + 10 < right_bound) {
            fill_rect_alpha(canvas_, tx + 1, 10, 1, height_ - 20, 0xffffff, 0.16f);
            tx += 8;
        }
        const int final_pill_w = (unpinned_count > 0)
            ? std::clamp((right_bound - 10 - tx - gap * (unpinned_count - 1)) / unpinned_count, 64, 136)
            : pill_w;
        draw_task_pills(tx, right_bound - 10, final_pill_w, gap, 6.0f, is_dock ? 10.0f : 8.0f, 12, true);
    } else if (bar_layout_ == BarLayout::ClassicBottom) {
        fill_rect_alpha(canvas_, 0, 0, width_, 1, 0xffffff, 0.14f);

        // 1. Left Start + "Apps" button
        const int start_w = 82;
        apps_hit_min_x_ = 0;
        apps_hit_max_x_ = static_cast<int16_t>(8 + start_w + 2);
        fill_rounded_rect_aa(canvas_, 8.0f, 6.0f, static_cast<float>(start_w),
                             static_cast<float>(height_ - 12), 8.0f,
                             popup_kind_ == PopupKind::AppMenu ? acc_fill : 0xffffff,
                             popup_kind_ == PopupKind::AppMenu ? 0.92f : 0.12f);
        draw_apps_3x3(18.0f, 5.5f, 1.5f, popup_kind_ == PopupKind::AppMenu ? 0xffffff : acc);
        icon_font.draw_text(canvas_, 40, baseline_y, "Apps", 12, 0xf8fafc);

        // 2. Right Clock + Status Icons + Workspace pills on right side
        const int clock_w = clock_font.measure_text(clock_str, 12);
        const int clock_x = static_cast<int>(width_) - clock_w - 14;
        clock_font.draw_text(canvas_, clock_x, baseline_y, clock_str, 12, 0xf3f4f6);
        draw_status_icons(clock_x - 10);

        const int right_bound = status_left_edge();
        const int ws_span = static_cast<int>(std::min<uint32_t>(num_desktops_, 8u)) * 28 + 26;
        const int ws_x0 = std::max<int>(apps_hit_max_x_ + 20, right_bound - ws_span - 18);
        ws_hit_min_x_ = static_cast<int16_t>(ws_x0 - 6);
        const float ws_end = draw_workspace_dots(static_cast<float>(ws_x0));
        ws_hit_max_x_ = static_cast<int16_t>(std::min<int>(right_bound - 6, static_cast<int>(ws_end) + 4));

        // 3. Left-aligned Pinned Icons + Unpinned Wide Labeled Task Buttons
        int tx = apps_hit_max_x_ + 8;
        draw_pinned_strip(tx, ws_hit_min_x_ - 16, 30, 4, 22, 5.0f, 7.0f, 0.08f);

        const int avail_task_w = ws_hit_min_x_ - tx - 14;
        if (unpinned_count > 0 && avail_task_w > 60) {
            fill_rect_alpha(canvas_, tx + 2, 8, 1, height_ - 16, 0xffffff, 0.16f);
            tx += 9;
            const int gap = 6;
            const int pill_w = std::clamp((avail_task_w - 8 - gap * (unpinned_count - 1)) / unpinned_count, 72, 180);
            draw_task_pills(tx, ws_hit_min_x_ - 8, pill_w, gap, 6.0f, 7.0f, 12, false);
        } else {
            for (auto& item : task_items_) {
                item.x1 = 0;
                item.x2 = -1;
            }
        }
    } else {
        // TopBar or CompactBottom
        fill_rect_alpha(canvas_, 0, is_bottom_bar() ? 0 : static_cast<int>(height_) - 1,
                        width_, 1, 0xffffff, 0.12f);

        // 1. Left App Menu 3x3 grid icon
        const float grid_x = 12.0f;
        apps_hit_min_x_ = 0;
        if (popup_kind_ == PopupKind::AppMenu) {
            fill_rounded_rect_aa(canvas_, grid_x - 4.0f, 3.0f, 22.0f,
                                 static_cast<float>(height_ - 6), 5.0f, acc_fill, 0.45f);
        }
        draw_apps_3x3(grid_x + 2.0f, 5.0f, 1.3f, 0xf1f5f9);
        apps_hit_max_x_ = 36;

        // 2. Workspace indicator pill
        ws_hit_min_x_ = 37;
        const float ws_end_x = draw_workspace_dots(44.0f);
        ws_hit_max_x_ = static_cast<int16_t>(ws_end_x + 4.0f);

        // 3. Right module: Recording Pill + Gemini Live + Terminal + Quick Settings system tray
        draw_status_icons(static_cast<int>(width_) - 6);
        const int right_bound = status_left_edge();

        // 4. Center module: Clock
        const int clock_w = clock_font.measure_text(clock_str, 13);
        int clock_x = std::max(ws_hit_max_x_ + 12, (static_cast<int>(width_) - clock_w) / 2);
        clock_x = std::min(clock_x, std::max<int>(ws_hit_max_x_ + 8, right_bound - clock_w - 14));
        clock_font.draw_text(canvas_, clock_x, baseline_y, clock_str, 13, 0xf3f4f6);

        // 5. Pinned apps + Unpinned Taskbar window pills between workspace pill and centered clock
        int tx = ws_hit_max_x_ + 6;
        if (!taskbar_pins_.empty() && tx + 28 < clock_x) {
            fill_rect_alpha(canvas_, ws_hit_max_x_, 7, 1, height_ - 14, 0xffffff, 0.16f);
            draw_pinned_strip(tx, clock_x - 10, 22, 4, 18, 4.0f, 5.0f, 0.08f);
        }

        const int avail_task_w = clock_x - tx - 14;
        if (unpinned_count > 0 && avail_task_w > 48) {
            fill_rect_alpha(canvas_, tx + 2, 7, 1, height_ - 14, 0xffffff, 0.16f);
            const int gap = 6;
            const int pill_w = std::clamp((avail_task_w - gap * (unpinned_count - 1)) / unpinned_count, 48, 150);
            tx += 8;
            draw_task_pills(tx, clock_x - 10, pill_w, gap, 4.0f, 6.0f, 11, false);
        } else {
            for (auto& item : task_items_) {
                item.x1 = 0;
                item.x2 = -1;
            }
        }
    }

    if (panel_depth_ == 32) {
        fill_argb32_premul_buffer(canvas_.pixels, panel_argb_buf_, panel_live_glass_active_,
                                  0x0b101bu, 178);
        panel_shm_.upload_subrect(conn_, screen_, backbuf_, gc_,
                                  width_, height_, 0, 0, 0, 0, width_, height_,
                                  panel_argb_buf_, panel_depth_);
    } else {
        panel_shm_.upload(conn_, screen_, backbuf_, gc_, width_, height_, canvas_.pixels);
    }
    xcb_copy_area(conn_, backbuf_, win_, gc_, 0, 0, 0, 0, width_, height_);
}

void Panel::spawn_command(const char* cmd) {
    if (!cmd || !*cmd) return;
    std::string cmd_str(cmd);
    const bool force_gnome = (cmd_str.find("gnome-control-center") != std::string::npos);
    std::vector<std::string> env_storage;
    std::vector<char*> envp;
    build_x11_app_env(force_gnome, env_storage, envp);

    char sh_path[] = "/bin/sh";
    char sh_flag[] = "-c";
    char* const argv[] = {sh_path, sh_flag, cmd_str.data(), nullptr};

    const long open_max = ::sysconf(_SC_OPEN_MAX);
    const int fd_limit = (open_max > 3 && open_max <= 65536) ? static_cast<int>(open_max) : 4096;

    const pid_t pid = ::fork();
    if (pid == 0) {
        ::signal(SIGPIPE, SIG_DFL);
        ::setsid();
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        close_inherited_fds_async_safe(fd_limit);
        ::execve("/bin/sh", argv, envp.data());
        ::_exit(127);
    }
}

void Panel::spawn_terminal() {
    const std::string term = resolve_lunar_tool("lunar-terminal");
    std::vector<std::string> candidates;
    for (const std::string& name : {term, std::string("lunar-terminal"),
                                    std::string("x-terminal-emulator"),
                                    std::string("gnome-terminal")}) {
        std::string resolved = resolve_executable_in_path(name);
        if (!resolved.empty() &&
            std::find(candidates.begin(), candidates.end(), resolved) == candidates.end()) {
            candidates.push_back(std::move(resolved));
        }
    }
    if (candidates.empty()) return;

    std::vector<std::string> env_storage;
    std::vector<char*> envp;
    build_x11_app_env(false, env_storage, envp);

    std::vector<char*> cand_ptrs;
    cand_ptrs.reserve(candidates.size());
    for (std::string& c : candidates) {
        cand_ptrs.push_back(c.data());
    }
    const size_t n_cands = cand_ptrs.size();

    const long open_max = ::sysconf(_SC_OPEN_MAX);
    const int fd_limit = (open_max > 3 && open_max <= 65536) ? static_cast<int>(open_max) : 4096;

    const pid_t pid = ::fork();
    if (pid == 0) {
        ::signal(SIGPIPE, SIG_DFL);
        ::setsid();
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        close_inherited_fds_async_safe(fd_limit);
        for (size_t i = 0; i < n_cands; ++i) {
            char* const argv[] = {cand_ptrs[i], nullptr};
            ::execve(cand_ptrs[i], argv, envp.data());
        }
        ::_exit(127);
    }
}

namespace {

std::string extract_json_string(const std::string& json, const char* key) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t search_pos = 0;
    while (true) {
        const size_t kpos = json.find(needle, search_pos);
        if (kpos == std::string::npos) return "";
        search_pos = kpos + needle.size();
        // Skip escaped matches inside string values (e.g. \"error\")
        if (kpos > 0 && json[kpos - 1] == '\\') continue;
        const size_t after_key = json.find_first_not_of(" \t\r\n", search_pos);
        if (after_key == std::string::npos || json[after_key] != ':') continue;
        const size_t val_pos = json.find_first_not_of(" \t\r\n", after_key + 1);
        if (val_pos == std::string::npos || json[val_pos] != '"') return "";
        std::string out;
        for (size_t i = val_pos + 1; i < json.size(); ++i) {
            if (json[i] == '\\' && i + 1 < json.size()) {
                const char nxt = json[i + 1];
                if (nxt == 'n') out.push_back(' ');
                else out.push_back(nxt);
                ++i;
            } else if (json[i] == '"') {
                break;
            } else {
                out.push_back(json[i]);
            }
        }
        return out;
    }
}

bool extract_json_bool(const std::string& json, const char* key, bool fallback) {
    const std::string needle = std::string("\"") + key + "\"";
    const size_t kpos = json.find(needle);
    if (kpos == std::string::npos) return fallback;
    const size_t colon = json.find(':', kpos + needle.size());
    if (colon == std::string::npos) return fallback;
    const size_t val = json.find_first_not_of(" \t\r\n", colon + 1);
    if (val == std::string::npos) return fallback;
    if (json.compare(val, 4, "true") == 0) return true;
    if (json.compare(val, 5, "false") == 0) return false;
    return fallback;
}

std::string clip_text(const std::string& s, size_t max_len) {
    if (s.size() <= max_len) return s;
    if (max_len <= 3) return s.substr(0, max_len);
    return s.substr(0, max_len - 3) + "...";
}

std::string live_tmp_path(const char* fname) {
    const char* env_dir = std::getenv("LUNAR_LIVE_TMP_DIR");
    if (env_dir && *env_dir) {
        return (std::filesystem::path(env_dir) / fname).string();
    }
    const char* xdg_rt = std::getenv("XDG_RUNTIME_DIR");
    if (xdg_rt && *xdg_rt) {
        std::error_code ec;
        const std::filesystem::path rt_dir(xdg_rt);
        if (std::filesystem::is_directory(rt_dir, ec)) {
            if (std::filesystem::exists(rt_dir / "lunar-live-state.json", ec) ||
                !std::filesystem::exists("/tmp/lunar-live-state.json", ec)) {
                return (rt_dir / fname).string();
            }
        }
    }
    return (std::filesystem::path("/tmp") / fname).string();
}

} // namespace

bool Panel::refresh_live_status(bool force) {
    const auto now = std::chrono::steady_clock::now();
    if (!force &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_live_stat_check_).count() < 250) {
        return false;
    }
    last_live_stat_check_ = now;

    const std::string state_path = live_tmp_path("lunar-live-state.json");
    struct stat st{};
    if (stat(state_path.c_str(), &st) != 0) {
        return false;
    }
    if (!force &&
        st.st_mtim.tv_sec == last_live_mtime_sec_ &&
        st.st_mtim.tv_nsec == last_live_mtime_nsec_ &&
        st.st_size == last_live_size_) {
        return false;
    }
    last_live_mtime_sec_ = st.st_mtim.tv_sec;
    last_live_mtime_nsec_ = st.st_mtim.tv_nsec;
    last_live_size_ = st.st_size;

    std::ifstream in(state_path);
    if (!in.is_open()) return false;
    std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (json.empty()) return false;

    LiveStatus next;
    next.status = extract_json_string(json, "status");
    if (next.status.empty()) next.status = "idle";
    next.wake_enabled = extract_json_bool(json, "wake_enabled", true);
    next.vision_enabled = extract_json_bool(json, "vision_enabled", false);
    next.user_text = extract_json_string(json, "user_text");
    next.model_text = extract_json_string(json, "model_text");
    next.agy_status = extract_json_string(json, "agy_status");
    next.active_tool = extract_json_string(json, "active_tool");
    next.error = extract_json_string(json, "error");

    const bool changed = (next.status != live_status_.status ||
                          next.wake_enabled != live_status_.wake_enabled ||
                          next.vision_enabled != live_status_.vision_enabled ||
                          next.user_text != live_status_.user_text ||
                          next.model_text != live_status_.model_text ||
                          next.agy_status != live_status_.agy_status ||
                          next.active_tool != live_status_.active_tool ||
                          next.error != live_status_.error);
    live_status_ = std::move(next);
    return changed;
}

void Panel::init_inotify() {
    if (inotify_fd_ >= 0) return;
    inotify_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_fd_ < 0) return;

    constexpr uint32_t kMask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE | IN_ATTRIB;
    std::error_code ec;
    const std::string rt_dir = lunar_notify_runtime_dir();
    const std::string cache_dir = lunar_cache_dir();
    const std::string live_dir = std::filesystem::path(live_tmp_path("lunar-live-state.json")).parent_path().string();

    auto add_dir = [&](const std::string& d) {
        if (d.empty()) return;
        std::filesystem::create_directories(d, ec);
        inotify_add_watch(inotify_fd_, d.c_str(), kMask);
    };
    add_dir(rt_dir);
    if (cache_dir != rt_dir) add_dir(cache_dir);
    if (live_dir != rt_dir && live_dir != cache_dir) add_dir(live_dir);
}

void Panel::poll_inotify() {
    if (inotify_fd_ < 0) return;
    alignas(struct inotify_event) char buf[4096];
    bool check_tray = false;
    bool check_rec = false;
    bool check_live = false;
    while (true) {
        const ssize_t n = read(inotify_fd_, buf, sizeof(buf));
        if (n <= 0) break;
        ssize_t i = 0;
        while (i < n) {
            const auto* ev = reinterpret_cast<const struct inotify_event*>(buf + i);
            if (ev->len > 0) {
                const std::string_view name(ev->name);
                if (name == "lunar-tray.json") check_tray = true;
                else if (name == "recording.json") check_rec = true;
                else if (name == "lunar-live-state.json") check_live = true;
            }
            i += static_cast<ssize_t>(sizeof(struct inotify_event) + ev->len);
        }
    }
    if (check_tray && refresh_tray_items()) {
        panel_dirty_ = true;
    }
    if (check_rec && refresh_recording_status()) {
        panel_dirty_ = true;
    }
    if (check_live && refresh_live_status(true)) {
        panel_dirty_ = true;
        if (popup_kind_ == PopupKind::GeminiLive) {
            popup_dirty_ = true;
        }
    }
}

void Panel::ensure_gemini_live_daemon_running() {
    if (const char* ns = std::getenv("LUNAR_LIVE_NO_SPAWN"); ns && *ns == '1') {
        return;
    }
    const uid_t my_uid = getuid();
    std::error_code ec;
    for (const auto& ent : std::filesystem::directory_iterator("/proc", ec)) {
        const std::string fname = ent.path().filename().string();
        if (fname.empty() || !std::isdigit(static_cast<unsigned char>(fname[0]))) continue;
        struct stat st{};
        if (stat(ent.path().c_str(), &st) != 0 || st.st_uid != my_uid) continue;
        std::ifstream cin(ent.path() / "cmdline", std::ios::binary);
        if (!cin.is_open()) continue;
        std::string cmdline((std::istreambuf_iterator<char>(cin)), std::istreambuf_iterator<char>());
        if (cmdline.find("lunar_live.py") != std::string::npos) {
            return;
        }
    }

    const std::filesystem::path self_exe(resolve_self_exe_path("/usr/bin/lunar-panel"));
    const std::filesystem::path exe_dir = self_exe.parent_path();
    const std::array<std::filesystem::path, 5> candidates = {
        exe_dir / ".." / "share" / "lunar-de" / "scripts" / "lunar_live.py",
        exe_dir / ".." / "scripts" / "lunar_live.py",
        std::filesystem::path("/usr/share/lunar-de/scripts/lunar_live.py"),
        std::filesystem::path("/usr/local/share/lunar-de/scripts/lunar_live.py"),
        exe_dir / "lunar_live.py",
    };
    for (const auto& cand : candidates) {
        const std::string p = cand.lexically_normal().string();
        if (access(p.c_str(), R_OK) == 0) {
            const std::string log_p = live_tmp_path("lunar-live.log");
            const std::string cmd = "python3 " + shell_single_quote(p) +
                                    " </dev/null >" + shell_single_quote(log_p) + " 2>&1";
            spawn_command(cmd.c_str());
            return;
        }
    }
}

void Panel::send_live_command(const char* cmd) {
    const std::string path = live_tmp_path("lunar-live-cmd");
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::app);
    if (out.is_open()) {
        out << cmd << '\n';
        out.flush();
    }
}

void Panel::save_gemini_api_key(const std::string& key) {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    std::filesystem::path dir;
    if (xdg && *xdg) {
        dir = std::filesystem::path(xdg) / "lunar-de";
    } else if (home && *home) {
        dir = std::filesystem::path(home) / ".config" / "lunar-de";
    } else {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path file = dir / "gemini_api_key";
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        (void)::fchmod(fd, 0600);
        const std::string data = key + "\n";
        size_t off = 0;
        bool ok = true;
        while (off < data.size()) {
            const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
            if (n > 0) {
                off += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                ok = false;
                break;
            }
        }
        ::close(fd);
        if (ok) {
            send_live_command("reload_key");
        }
    }
}

void Panel::handle_gemini_live_click(int16_t x, int16_t y, uint8_t button) {
    if (button != XCB_BUTTON_INDEX_1) return;

    // Close button (top-right X)
    if (x >= popup_w_ - 34 && x <= popup_w_ - 10 && y >= 10 && y <= 34) {
        close_popup();
        return;
    }

    // Start/Stop Live button: x=[16, 238], y=[64, 98]
    if (x >= 16 && x <= 238 && y >= 64 && y <= 98) {
        send_live_command("toggle_live");
        return;
    }

    // Screen Vision toggle button: x=[246, 364], y=[64, 98]
    if (x >= 246 && x <= 364 && y >= 64 && y <= 98) {
        send_live_command("toggle_vision");
        return;
    }

    // API key input box: x=[16, 284], y=[274, 306]
    if (x >= 16 && x <= 284 && y >= 274 && y <= 306) {
        editing_api_key_ = true;
        return;
    }

    // Save button: x=[292, 364], y=[274, 306]
    if (x >= 292 && x <= 364 && y >= 274 && y <= 306) {
        if (!api_key_input_.empty()) {
            save_gemini_api_key(api_key_input_);
        } else {
            send_live_command("reload_key");
        }
        editing_api_key_ = false;
        return;
    }

    editing_api_key_ = false;
}

void Panel::draw_gemini_live() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;

    // Header + status orb
    uint32_t status_col = 0x64748b;
    std::string status_label = "Idle";
    if (live_status_.status == "connecting") {
        status_col = 0x34d399;
        status_label = "Connecting to Gemini Live...";
    } else if (live_status_.status == "live") {
        status_col = 0x34d399;
        status_label = "Live - Speak now";
    } else if (live_status_.status == "speaking") {
        status_col = 0x34d399;
        status_label = "Live - Speaking...";
    } else if (live_status_.status == "no_key" || live_status_.status == "needs_key") {
        status_col = 0xf59e0b;
        status_label = "API Key Needed";
    } else if (live_status_.status == "error") {
        status_col = 0xef4444;
        status_label = "Error";
    }

    fill_circle_aa(popup_canvas_, 26.0f, 26.0f, 7.0f, status_col, 0.95f);
    f_bold.draw_text(popup_canvas_, 42, 30, "Lunar Gemini Live", 14, 0xf8fafc);
    f_reg.draw_text(popup_canvas_, 42, 48, status_label, 11, status_col);

    // Close X button
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 32), 12.0f, 20.0f, 20.0f,
                         5.0f, 0xffffff, 0.08f);
    draw_line_aa(popup_canvas_, static_cast<float>(popup_w_ - 26), 18.0f,
                 static_cast<float>(popup_w_ - 18), 26.0f, 1.5f, 0xcbd5e1, 0.9f);
    draw_line_aa(popup_canvas_, static_cast<float>(popup_w_ - 18), 18.0f,
                 static_cast<float>(popup_w_ - 26), 26.0f, 1.5f, 0xcbd5e1, 0.9f);

    // Action row: Start/Stop Live (left) + Screen Vision toggle (right)
    const bool is_live = (live_status_.status == "live" ||
                          live_status_.status == "connecting" ||
                          live_status_.status == "speaking");
    fill_rounded_rect_aa(popup_canvas_, 16.0f, 64.0f, 222.0f, 34.0f, 8.0f,
                         is_live ? 0xef4444 : 0x2563eb, 0.92f);
    const std::string live_btn_label = is_live ? "Stop Live" : "Start Live";
    const int live_tw = f_bold.measure_text(live_btn_label, 12);
    f_bold.draw_text(popup_canvas_, 16 + std::max(8, (222 - live_tw) / 2), 86,
                     live_btn_label, 12, 0xffffff);

    const bool vis_on = live_status_.vision_enabled;
    fill_rounded_rect_aa(popup_canvas_, 246.0f, 64.0f, 118.0f, 34.0f, 8.0f,
                         vis_on ? 0x059669 : 0x232936, 0.95f);
    stroke_rounded_rect_aa(popup_canvas_, 246.5f, 64.5f, 117.0f, 33.0f, 8.0f, 1.0f,
                           vis_on ? 0x34d399 : 0x334155, 0.9f);
    const std::string vis_label = vis_on ? "Screen: ON" : "Screen: OFF";
    const int vis_tw = f_bold.measure_text(vis_label, 11);
    f_bold.draw_text(popup_canvas_, 246 + std::max(6, (118 - vis_tw) / 2), 85,
                     vis_label, 11, vis_on ? 0xffffff : 0xcbd5e1);

    // Transcript + Activity box
    fill_rounded_rect_aa(popup_canvas_, 16.0f, 108.0f, 348.0f, 136.0f, 8.0f, 0x10141c, 1.0f);
    stroke_rounded_rect_aa(popup_canvas_, 16.5f, 108.5f, 347.0f, 135.0f, 8.0f, 1.0f, 0x283244, 0.9f);

    const std::string you_line = live_status_.user_text.empty()
        ? "Click Start Live to talk with Gemini."
        : "You: " + clip_text(live_status_.user_text, 46);
    const std::string lunar_line = live_status_.model_text.empty()
        ? ("Shortcut: " + settings_.shortcut_gemini_live)
        : "Lunar: " + clip_text(live_status_.model_text, 44);

    f_reg.draw_text(popup_canvas_, 26, 130, you_line, 11, 0xcbd5e1);
    f_reg.draw_text(popup_canvas_, 26, 154, lunar_line, 11, 0x93c5fd);

    std::string activity_line = "Tools + Screen Vision + AGY ready";
    uint32_t activity_col = 0x64748b;
    if (!live_status_.active_tool.empty()) {
        activity_line = "Tool: " + clip_text(live_status_.active_tool, 40);
        activity_col = 0x34d399;
    } else if (!live_status_.agy_status.empty()) {
        activity_line = clip_text(live_status_.agy_status, 44);
        activity_col = 0x38bdf8;
    }
    f_reg.draw_text(popup_canvas_, 26, 184, activity_line, 11, activity_col);

    if (!live_status_.error.empty()) {
        f_reg.draw_text(popup_canvas_, 26, 214, clip_text(live_status_.error, 46), 10, 0xfbbf24);
    }

    // API Key entry row
    f_reg.draw_text(popup_canvas_, 16, 266, "Gemini API Key (saved locally):", 11, 0x94a3b8);
    fill_rounded_rect_aa(popup_canvas_, 16.0f, 274.0f, 268.0f, 32.0f, 7.0f, 0x222834, 1.0f);
    stroke_rounded_rect_aa(popup_canvas_, 16.5f, 274.5f, 267.0f, 31.0f, 7.0f, 1.0f,
                           editing_api_key_ ? 0x38bdf8 : 0x334155, 0.95f);

    std::string key_display;
    if (api_key_input_.empty()) {
        key_display = editing_api_key_ ? "Type API key & press Enter..." : "Click here to set API key";
    } else {
        const size_t n = api_key_input_.size();
        const std::string tail = n > 4 ? api_key_input_.substr(n - 4) : api_key_input_;
        key_display = std::string(std::min<size_t>(14, n > 4 ? n - 4 : 0), '*') + tail;
        if (editing_api_key_) key_display.push_back('|');
    }
    f_reg.draw_text(popup_canvas_, 26, 295, key_display, 11,
                    api_key_input_.empty() ? 0x64748b : 0xf1f5f9);

    fill_rounded_rect_aa(popup_canvas_, 292.0f, 274.0f, 72.0f, 32.0f, 7.0f, 0x334155, 1.0f);
    const int save_tw = f_bold.measure_text("Save", 11);
    f_bold.draw_text(popup_canvas_, 292 + std::max(6, (72 - save_tw) / 2), 295, "Save", 11, 0xf8fafc);
}

void Panel::refresh_background_apps() {
    std::vector<WindowPidInfo> winfo;
    winfo.reserve(task_items_.size());
    for (const auto& t : task_items_) {
        WindowPidInfo wp;
        wp.window = t.window;
        wp.minimized = t.minimized;
        wp.title = t.title;
        wp.desktop = current_desktop_;
        if (ewmh_initialized_) {
            uint32_t pid_val = 0;
            if (xcb_ewmh_get_wm_pid_reply(
                    &ewmh_, xcb_ewmh_get_wm_pid(&ewmh_, t.window), &pid_val, nullptr)) {
                wp.pid = static_cast<pid_t>(pid_val);
            }
            uint32_t desk_val = current_desktop_;
            if (xcb_ewmh_get_wm_desktop_reply(
                    &ewmh_, xcb_ewmh_get_wm_desktop(&ewmh_, t.window), &desk_val, nullptr)) {
                wp.desktop = desk_val;
            }
        }
        winfo.push_back(std::move(wp));
    }
    const char* disp_env = std::getenv("DISPLAY");
    bg_apps_ = scan_background_apps(
        app_registry_, winfo, current_desktop_, (disp_env && *disp_env) ? disp_env : ":0");
    int bg_cnt = 0;
    for (const auto& e : bg_apps_) {
        if (e.state == BgAppState::Background) ++bg_cnt;
    }
    bg_only_count_ = bg_cnt;
    last_bg_scan_time_ = std::chrono::steady_clock::now();
}

void Panel::handle_background_apps_click(int16_t x, int16_t y, uint8_t button, uint16_t state) {
    const int max_vis = std::max(1, (static_cast<int>(popup_h_) - 68) / 48);
    const int max_scroll = std::max(0, static_cast<int>(bg_apps_.size()) - max_vis);
    if (button == 4) {
        bg_scroll_offset_ = std::max(0, bg_scroll_offset_ - 1);
        return;
    }
    if (button == 5) {
        bg_scroll_offset_ = std::min(max_scroll, bg_scroll_offset_ + 1);
        return;
    }

    if (button == XCB_BUTTON_INDEX_1 && y >= 10 && y <= 34 &&
        x >= popup_w_ - 34 && x <= popup_w_ - 10) {
        close_popup();
        return;
    }

    const bool force_kill = (button == XCB_BUTTON_INDEX_3) || ((state & XCB_MOD_MASK_SHIFT) != 0);
    if (bg_only_count_ > 0 && y >= 11 && y <= 33 &&
        x >= popup_w_ - 126 && x <= popup_w_ - 42) {
        for (const auto& entry : bg_apps_) {
            if (entry.state == BgAppState::Background) {
                terminate_background_app(entry, force_kill);
            }
        }
        bg_pending_refresh_ = true;
        bg_pending_refresh_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(220);
        return;
    }

    if (y >= 52) {
        const int vis = (y - 52) / 48;
        const int local_y = (y - 52) % 48;
        if (vis >= 0 && vis < max_vis && local_y <= 42) {
            const int idx = bg_scroll_offset_ + vis;
            if (idx >= 0 && static_cast<size_t>(idx) < bg_apps_.size()) {
                const auto& entry = bg_apps_[idx];
                if (x >= popup_w_ - 72 && x <= popup_w_ - 18 && local_y >= 9 && local_y <= 33) {
                    if (!force_kill && entry.state != BgAppState::Background &&
                        entry.window != XCB_WINDOW_NONE) {
                        send_close_window(entry.window);
                    } else if (force_kill && entry.pids.empty() && entry.leader_pid <= 0 &&
                               entry.window != XCB_WINDOW_NONE) {
                        xcb_kill_client(conn_, entry.window);
                        xcb_flush(conn_);
                    } else {
                        terminate_background_app(entry, force_kill);
                    }
                    bg_pending_refresh_ = true;
                    bg_pending_refresh_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(220);
                    return;
                }
                if (button == XCB_BUTTON_INDEX_1 && entry.window != XCB_WINDOW_NONE) {
                    send_activate_window(entry.window);
                    close_popup();
                }
            }
        }
    }
}

void Panel::draw_background_apps() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);

    fill_rect_alpha(popup_canvas_, 0, 0, popup_w_, 46, 0xffffff, 0.03f);
    fill_rect_alpha(popup_canvas_, 12, 46, static_cast<int>(popup_w_) - 24, 1, 0xffffff, 0.09f);

    const int open_cnt = std::max(0, static_cast<int>(bg_apps_.size()) - bg_only_count_);
    f_bold.draw_text(popup_canvas_, 16, 22, "Background & Running Apps", 13, 0xf8fafc);
    f_reg.draw_text(popup_canvas_, 16, 38,
                    std::to_string(bg_only_count_) + " background  ·  " +
                        std::to_string(open_cnt) + " open",
                    10, 0x94a3b8);

    if (bg_only_count_ > 0) {
        const bool hov_all = (last_popup_hover_id_ == 11);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 126), 11.0f,
                             84.0f, 22.0f, 6.0f, hov_all ? 0xdc2626 : 0x991b1b, 0.92f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 125.5f), 11.5f,
                               83.0f, 21.0f, 6.0f, 1.0f, 0xef4444, 0.85f);
        const int bw = f_bold.measure_text("Close All Bg", 10);
        f_bold.draw_text(popup_canvas_, popup_w_ - 126 + std::max(4, (84 - bw) / 2), 26,
                         "Close All Bg", 10, 0xffffff);
    }

    const bool hov_x = (last_popup_hover_id_ == 10);
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 34), 10.0f, 24.0f, 24.0f,
                         6.0f, 0xffffff, hov_x ? 0.16f : 0.08f);
    draw_line_aa(popup_canvas_, static_cast<float>(popup_w_ - 26), 18.0f,
                 static_cast<float>(popup_w_ - 18), 26.0f, 1.5f, 0xe2e8f0, 0.92f);
    draw_line_aa(popup_canvas_, static_cast<float>(popup_w_ - 18), 18.0f,
                 static_cast<float>(popup_w_ - 26), 26.0f, 1.5f, 0xe2e8f0, 0.92f);

    if (bg_apps_.empty()) {
        f_reg.draw_text(popup_canvas_, 46, 110, "No background or running user apps detected", 11, 0x94a3b8);
        return;
    }

    const int max_vis = std::max(1, (static_cast<int>(popup_h_) - 68) / 48);
    const int max_scroll = std::max(0, static_cast<int>(bg_apps_.size()) - max_vis);
    bg_scroll_offset_ = std::clamp(bg_scroll_offset_, 0, max_scroll);

    for (int vis = 0; vis < max_vis; ++vis) {
        const size_t idx = static_cast<size_t>(bg_scroll_offset_ + vis);
        if (idx >= bg_apps_.size()) break;
        const auto& entry = bg_apps_[idx];
        const int ry = 52 + vis * 48;
        const bool hov_row = (last_popup_hover_id_ == 100 + vis || last_popup_hover_id_ == 200 + vis);
        const bool hov_close = (last_popup_hover_id_ == 200 + vis);

        fill_rounded_rect_aa(popup_canvas_, 12.0f, static_cast<float>(ry),
                             static_cast<float>(popup_w_ - 24), 42.0f, 8.0f,
                             0xffffff, hov_row ? 0.10f : 0.055f);
        if (hov_row) {
            stroke_rounded_rect_aa(popup_canvas_, 12.5f, static_cast<float>(ry) + 0.5f,
                                   static_cast<float>(popup_w_ - 25), 41.0f, 8.0f,
                                   1.0f, acc, 0.45f);
        }

        if (entry.app_index >= 0 && static_cast<size_t>(entry.app_index) < app_registry_.apps().size()) {
            app_registry_.draw_app_icon(popup_canvas_, app_registry_.apps()[entry.app_index],
                                        20, ry + 8, 26, f_bold);
        } else {
            const uint32_t badge_col = (entry.state == BgAppState::Background) ? 0x92400e : 0x1e3a8a;
            fill_rounded_rect_aa(popup_canvas_, 20.0f, static_cast<float>(ry + 8),
                                 26.0f, 26.0f, 6.0f, badge_col, 0.92f);
            std::string init = entry.name.empty() ? "?" : entry.name.substr(0, 1);
            init[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(init[0])));
            const int iw = f_bold.measure_text(init, 12);
            f_bold.draw_text(popup_canvas_, 20 + std::max(4, (26 - iw) / 2), ry + 25, init, 12, 0xf8fafc);
        }

        const std::string title = ellipsize(f_bold, entry.name, 12, static_cast<int>(popup_w_) - 140);
        f_bold.draw_text(popup_canvas_, 56, ry + 18, title, 12, 0xf1f5f9);

        std::string st_txt = "Active";
        uint32_t st_col = 0x34d399;
        if (entry.state == BgAppState::Background) {
            st_txt = "Background";
            st_col = 0xfbbf24;
        } else if (entry.state == BgAppState::Minimized) {
            st_txt = "Minimized";
            st_col = 0x38bdf8;
        } else if (entry.state == BgAppState::OtherWorkspace) {
            st_txt = "Desk " + std::to_string(entry.desktop + 1);
            st_col = 0xa5b4fc;
        }
        f_bold.draw_text(popup_canvas_, 56, ry + 34, st_txt, 10, st_col);
        const int st_w = f_bold.measure_text(st_txt, 10);
        std::string meta = " · " + std::to_string(entry.rss_mb) + " MB";
        if (entry.proc_count > 1) {
            meta += " · " + std::to_string(entry.proc_count) + " procs";
        }
        f_reg.draw_text(popup_canvas_, 58 + st_w, ry + 34, meta, 10, 0x94a3b8);

        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 72),
                             static_cast<float>(ry + 9), 54.0f, 24.0f, 6.0f,
                             hov_close ? 0xef4444 : 0x991b1b, hov_close ? 0.96f : 0.78f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 71.5f),
                               static_cast<float>(ry + 9.5f), 53.0f, 23.0f, 6.0f,
                               1.0f, 0xf87171, hov_close ? 0.95f : 0.55f);
        const int cw = f_bold.measure_text("Close", 10);
        f_bold.draw_text(popup_canvas_, popup_w_ - 72 + std::max(4, (54 - cw) / 2), ry + 25,
                         "Close", 10, 0xffffff);
    }

    if (static_cast<int>(bg_apps_.size()) > max_vis) {
        f_reg.draw_text(popup_canvas_, 16, static_cast<int>(popup_h_) - 8,
                        "Scroll for more · Shift+Click / Right-click Close to force kill",
                        9, 0x64748b);
    }
}

void Panel::connect_notify_daemon() {
    if (notify_fd_ >= 0) {
        close(notify_fd_);
        notify_fd_ = -1;
    }
    notify_rx_buf_.clear();
    notify_tx_buf_.clear();

    const std::string sock_path = lunar_notify_socket_path();
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sock_path.size() >= sizeof(addr.sun_path)) {
        close(fd);
        return;
    }
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    const int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return;
    }
    notify_fd_ = fd;
    notify_tx_buf_ = "{\"cmd\":\"subscribe\"}\n";
    if (rc == 0) {
        flush_notify_tx();
    }
}

bool Panel::flush_notify_tx() {
    if (notify_fd_ < 0) {
        notify_tx_buf_.clear();
        return false;
    }
    while (!notify_tx_buf_.empty()) {
        const ssize_t n = send(notify_fd_, notify_tx_buf_.data(), notify_tx_buf_.size(), MSG_NOSIGNAL);
        if (n > 0) {
            notify_tx_buf_.erase(0, static_cast<size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return false;
        } else {
            close(notify_fd_);
            notify_fd_ = -1;
            notify_rx_buf_.clear();
            notify_tx_buf_.clear();
            return false;
        }
    }
    return true;
}

void Panel::send_notify_command(const std::string& json_line) {
    if (notify_fd_ < 0) {
        connect_notify_daemon();
    }
    if (notify_fd_ < 0) return;
    if (notify_tx_buf_.size() > 65536) {
        close(notify_fd_);
        notify_fd_ = -1;
        notify_rx_buf_.clear();
        notify_tx_buf_.clear();
        return;
    }
    notify_tx_buf_ += json_line;
    if (notify_tx_buf_.empty() || notify_tx_buf_.back() != '\n') {
        notify_tx_buf_.push_back('\n');
    }
    flush_notify_tx();
}

bool Panel::poll_notify_ipc() {
    if (notify_fd_ < 0) return false;
    bool updated = false;
    char buf[4096];
    while (true) {
        const ssize_t n = recv(notify_fd_, buf, sizeof(buf), 0);
        if (n > 0) {
            notify_rx_buf_.append(buf, static_cast<size_t>(n));
            if (notify_rx_buf_.size() > 262144) {
                notify_rx_buf_.clear();
                break;
            }
            size_t nl = 0;
            while ((nl = notify_rx_buf_.find('\n')) != std::string::npos) {
                std::string line = notify_rx_buf_.substr(0, nl);
                notify_rx_buf_.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                NotifyState parsed;
                if (parse_notify_state_json(line, parsed)) {
                    notify_state_ = std::move(parsed);
                    updated = true;
                }
            }
        } else if (n == 0) {
            close(notify_fd_);
            notify_fd_ = -1;
            notify_rx_buf_.clear();
            notify_tx_buf_.clear();
            break;
        } else {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                close(notify_fd_);
                notify_fd_ = -1;
                notify_rx_buf_.clear();
                notify_tx_buf_.clear();
            }
            break;
        }
    }
    return updated;
}

namespace {
std::string format_notify_timestamp(int64_t ts_sec) {
    if (ts_sec <= 0) return "";
    const std::time_t now_t = std::time(nullptr);
    const int64_t diff = static_cast<int64_t>(now_t) - ts_sec;
    if (diff < 45) return "Just now";
    if (diff < 3600) return std::to_string(diff / 60) + "m ago";
    if (diff < 86400) return std::to_string(diff / 3600) + "h ago";
    std::time_t t = static_cast<std::time_t>(ts_sec);
    std::tm lt{};
    localtime_r(&t, &lt);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    return std::string(buf);
}
} // namespace

int Panel::compute_notif_card_height(const NotifyItem& n) const {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const int card_w = static_cast<int>(popup_w_) - 24;
    const int text_max_w = card_w - 46;
    const auto sum_lines = f_bold.wrap_text_lines(n.summary, 12, text_max_w, 1);
    const auto body_lines = n.body.empty()
                                ? std::vector<std::string>{}
                                : f_reg.wrap_text_lines(n.body, 11, text_max_w, 2);
    bool has_vis_act = false;
    for (const auto& a : n.actions) {
        if (a.key != "default") {
            has_vis_act = true;
            break;
        }
    }
    int card_h = 30 + static_cast<int>(sum_lines.size()) * 16 +
                 static_cast<int>(body_lines.size()) * 14 + 12;
    if (has_vis_act) card_h += 28;
    return std::max(card_h, 62);
}

int Panel::compute_notif_max_scroll() const {
    const int total = static_cast<int>(notify_state_.notifications.size());
    if (total <= 1) return 0;
    const int avail_h = std::max(62, static_cast<int>(popup_h_) - 22 - 94);
    int used_h = 0;
    int visible_cards = 0;
    for (int i = total - 1; i >= 0; --i) {
        const int ch = compute_notif_card_height(notify_state_.notifications[static_cast<size_t>(i)]);
        const int needed = (visible_cards == 0) ? ch : (used_h + 8 + ch);
        if (visible_cards > 0 && needed > avail_h) {
            break;
        }
        used_h = needed;
        ++visible_cards;
    }
    return std::max(0, total - std::max(1, visible_cards));
}

void Panel::draw_notification_center() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);

    // Header backdrop + divider
    fill_rect_alpha(popup_canvas_, 0, 0, popup_w_, 84, 0xffffff, 0.032f);
    fill_rect_alpha(popup_canvas_, 12, 84, static_cast<int>(popup_w_) - 24, 1, 0xffffff, 0.09f);

    f_bold.draw_text(popup_canvas_, 16, 26, "Notification Center", 14, 0xf8fafc);
    const std::string sub = notify_state_.dnd
                                ? "Do Not Disturb active · toasts muted"
                                : (notify_state_.notifications.empty()
                                       ? "No recent notifications"
                                       : std::to_string(notify_state_.notifications.size()) + " recent");
    f_reg.draw_text(popup_canvas_, 16, 41, sub, 10,
                    notify_state_.dnd ? 0xa5b4fc : 0x94a3b8);

    // Close X
    const bool hov_x = (last_popup_hover_id_ == 10);
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 36), 12.0f, 24.0f, 24.0f,
                         6.0f, 0xffffff, hov_x ? 0.16f : 0.08f);
    draw_line_aa(popup_canvas_, static_cast<float>(popup_w_ - 28), 20.0f,
                 static_cast<float>(popup_w_ - 20), 28.0f, 1.5f, 0xe2e8f0, 0.92f);
    draw_line_aa(popup_canvas_, static_cast<float>(popup_w_ - 20), 20.0f,
                 static_cast<float>(popup_w_ - 28), 28.0f, 1.5f, 0xe2e8f0, 0.92f);

    // Do Not Disturb toggle pill (left)
    const bool hov_dnd = (last_popup_hover_id_ == 11);
    const uint32_t dnd_bg = notify_state_.dnd ? 0x4f46e5 : (hov_dnd ? 0x334155 : 0x1e293b);
    fill_rounded_rect_aa(popup_canvas_, 14.0f, 48.0f, 172.0f, 26.0f, 13.0f, dnd_bg,
                         notify_state_.dnd ? 0.92f : 0.86f);
    stroke_rounded_rect_aa(popup_canvas_, 14.5f, 48.5f, 171.0f, 25.0f, 12.5f, 1.0f,
                           notify_state_.dnd ? 0x818cf8 : 0x475569, 0.82f);
    fill_circle_aa(popup_canvas_, notify_state_.dnd ? 31.0f : 27.0f, 61.0f, 5.0f,
                   notify_state_.dnd ? 0xf87171 : 0x64748b, 0.96f);
    f_bold.draw_text(popup_canvas_, 44, 65,
                     notify_state_.dnd ? "Do Not Disturb: ON" : "Do Not Disturb: OFF",
                     10, 0xf8fafc);

    // Clear All button (right)
    if (!notify_state_.notifications.empty()) {
        const bool hov_clr = (last_popup_hover_id_ == 12);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 96), 48.0f,
                             82.0f, 26.0f, 8.0f, hov_clr ? 0xdc2626 : 0x991b1b, 0.88f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 95.5f), 48.5f,
                               81.0f, 25.0f, 7.5f, 1.0f, 0xef4444, 0.78f);
        const int cw = f_bold.measure_text("Clear All", 10);
        f_bold.draw_text(popup_canvas_, popup_w_ - 96 + std::max(4, (82 - cw) / 2), 65,
                         "Clear All", 10, 0xffffff);
    }

    notif_card_hits_.clear();
    if (notify_state_.notifications.empty()) {
        const float cx = static_cast<float>(popup_w_) * 0.5f;
        const float cy = static_cast<float>(popup_h_) * 0.5f - 10.0f;
        fill_circle_aa(popup_canvas_, cx, cy, 26.0f, acc_fill, 0.25f);
        stroke_circle_aa(popup_canvas_, cx, cy, 25.5f, 1.0f, acc, 0.45f);
        draw_arc_aa(popup_canvas_, cx, cy - 1.0f, 9.0f, -180.0f, 0.0f, 2.0f, 0x94a3b8, 0.90f);
        draw_line_aa(popup_canvas_, cx - 9.0f, cy - 1.0f, cx - 11.0f, cy + 7.0f, 2.0f, 0x94a3b8, 0.90f);
        draw_line_aa(popup_canvas_, cx + 9.0f, cy - 1.0f, cx + 11.0f, cy + 7.0f, 2.0f, 0x94a3b8, 0.90f);
        draw_line_aa(popup_canvas_, cx - 12.0f, cy + 7.2f, cx + 12.0f, cy + 7.2f, 2.0f, 0x94a3b8, 0.90f);
        fill_circle_aa(popup_canvas_, cx, cy + 11.0f, 2.4f, 0x94a3b8, 0.90f);
        const std::string empty_lbl = "You're all caught up";
        const int ew = f_bold.measure_text(empty_lbl, 12);
        f_bold.draw_text(popup_canvas_, static_cast<int>(cx) - ew / 2, static_cast<int>(cy) + 46,
                         empty_lbl, 12, 0xcbd5e1);
        const std::string sub_lbl = "Desktop & app notifications will appear here";
        const int sw = f_reg.measure_text(sub_lbl, 10);
        f_reg.draw_text(popup_canvas_, static_cast<int>(cx) - sw / 2, static_cast<int>(cy) + 64,
                        sub_lbl, 10, 0x64748b);
        return;
    }

    const int max_scroll = compute_notif_max_scroll();
    notify_scroll_offset_ = std::clamp(notify_scroll_offset_, 0, max_scroll);

    int cur_y = 94;
    const int bottom_limit = static_cast<int>(popup_h_) - 22;
    const int card_w = static_cast<int>(popup_w_) - 24;
    const int text_max_w = card_w - 46;

    for (size_t idx = static_cast<size_t>(notify_scroll_offset_);
         idx < notify_state_.notifications.size(); ++idx) {
        const auto& n = notify_state_.notifications[idx];
        const auto sum_lines = f_bold.wrap_text_lines(n.summary, 12, text_max_w, 1);
        const auto body_lines = n.body.empty()
                                    ? std::vector<std::string>{}
                                    : f_reg.wrap_text_lines(n.body, 11, text_max_w, 2);
        std::vector<NotifyAction> vis_acts;
        for (const auto& a : n.actions) {
            if (a.key != "default") vis_acts.push_back(a);
        }

        int card_h = 30 + static_cast<int>(sum_lines.size()) * 16 +
                     static_cast<int>(body_lines.size()) * 14 + 12;
        if (!vis_acts.empty()) card_h += 28;
        card_h = std::max(card_h, 62);

        if (cur_y + card_h > bottom_limit && !notif_card_hits_.empty()) {
            break;
        }

        const int vis_i = static_cast<int>(notif_card_hits_.size());
        const bool hov_card = (last_popup_hover_id_ == 100 + vis_i ||
                               last_popup_hover_id_ == 200 + vis_i ||
                               (last_popup_hover_id_ >= 400 + vis_i * 8 &&
                                last_popup_hover_id_ < 400 + (vis_i + 1) * 8));
        const bool hov_dismiss = (last_popup_hover_id_ == 200 + vis_i);

        uint32_t urg_col = acc;
        if (n.urgency == 2) urg_col = 0xef4444;
        else if (n.urgency == 0) urg_col = 0x64748b;

        fill_rounded_rect_aa(popup_canvas_, 12.0f, static_cast<float>(cur_y),
                             static_cast<float>(card_w), static_cast<float>(card_h),
                             9.0f, 0xffffff, hov_card ? 0.095f : 0.055f);
        stroke_rounded_rect_aa(popup_canvas_, 12.5f, static_cast<float>(cur_y) + 0.5f,
                               static_cast<float>(card_w - 1), static_cast<float>(card_h - 1),
                               8.5f, 1.0f,
                               n.urgency == 2 ? 0xef4444 : (hov_card ? acc : 0x334155),
                               n.urgency == 2 ? 0.62f : (hov_card ? 0.55f : 0.45f));

        // Left urgency accent bar
        fill_rounded_rect_aa(popup_canvas_, 17.0f, static_cast<float>(cur_y + 9),
                             3.0f, static_cast<float>(card_h - 18), 1.5f, urg_col, 0.92f);

        // App name + timestamp
        const std::string ts_str = format_notify_timestamp(n.timestamp);
        const std::string hdr_app = f_bold.ellipsize_text(n.app_name, 10, text_max_w - 64);
        f_bold.draw_text(popup_canvas_, 28, cur_y + 19, hdr_app, 10,
                         n.urgency == 2 ? 0xfca5a5 : 0x94a3b8);
        if (!ts_str.empty()) {
            const int tw = f_reg.measure_text(ts_str, 9);
            f_reg.draw_text(popup_canvas_, static_cast<int>(popup_w_) - 46 - tw, cur_y + 19,
                            ts_str, 9, 0x64748b);
        }

        // Individual dismiss X
        NotifCardHit hit;
        hit.id = n.id;
        hit.y = cur_y;
        hit.h = card_h;
        hit.dismiss_w = 20;
        hit.dismiss_h = 20;
        hit.dismiss_x = static_cast<int>(popup_w_) - 38;
        hit.dismiss_y = cur_y + 7;
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(hit.dismiss_x),
                             static_cast<float>(hit.dismiss_y),
                             static_cast<float>(hit.dismiss_w), static_cast<float>(hit.dismiss_h),
                             5.0f, hov_dismiss ? 0xef4444 : 0xffffff, hov_dismiss ? 0.85f : 0.08f);
        draw_line_aa(popup_canvas_, static_cast<float>(hit.dismiss_x + 6),
                     static_cast<float>(hit.dismiss_y + 6),
                     static_cast<float>(hit.dismiss_x + 14),
                     static_cast<float>(hit.dismiss_y + 14), 1.3f, 0xe2e8f0, 0.92f);
        draw_line_aa(popup_canvas_, static_cast<float>(hit.dismiss_x + 14),
                     static_cast<float>(hit.dismiss_y + 6),
                     static_cast<float>(hit.dismiss_x + 6),
                     static_cast<float>(hit.dismiss_y + 14), 1.3f, 0xe2e8f0, 0.92f);

        // Summary + body
        int ty = cur_y + 36;
        for (const auto& sl : sum_lines) {
            f_bold.draw_text(popup_canvas_, 28, ty, sl, 12, 0xf8fafc);
            ty += 16;
        }
        for (const auto& bl : body_lines) {
            f_reg.draw_text(popup_canvas_, 28, ty, bl, 11, 0xcbd5e1);
            ty += 14;
        }

        // Action pills
        if (!vis_acts.empty()) {
            const int ay = cur_y + card_h - 28;
            int ax = 28;
            const int max_ax = static_cast<int>(popup_w_) - 18;
            for (size_t a = 0; a < vis_acts.size() && a < 3; ++a) {
                const std::string lbl = f_bold.ellipsize_text(vis_acts[a].label, 10, 94);
                const int bw = std::clamp(f_bold.measure_text(lbl, 10) + 16, 46, 108);
                if (ax + bw > max_ax) break;
                const bool hov_a = (last_popup_hover_id_ == 400 + vis_i * 8 + static_cast<int>(a));
                fill_rounded_rect_aa(popup_canvas_, static_cast<float>(ax), static_cast<float>(ay),
                                     static_cast<float>(bw), 20.0f, 5.0f,
                                     hov_a ? acc : 0xffffff, hov_a ? 0.34f : 0.10f);
                stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(ax) + 0.5f,
                                       static_cast<float>(ay) + 0.5f,
                                       static_cast<float>(bw - 1), 19.0f, 4.5f, 1.0f,
                                       hov_a ? acc : 0x475569, 0.65f);
                const int lw = f_bold.measure_text(lbl, 10);
                f_bold.draw_text(popup_canvas_, ax + std::max(4, (bw - lw) / 2), ay + 14,
                                 lbl, 10, 0xf8fafc);
                hit.actions.push_back(NotifActionHit{ax, ay, bw, 20, vis_acts[a].key});
                ax += bw + 6;
            }
        }

        notif_card_hits_.push_back(std::move(hit));
        cur_y += card_h + 8;
    }

    if (notify_state_.notifications.size() > notif_card_hits_.size()) {
        f_reg.draw_text(popup_canvas_, 16, static_cast<int>(popup_h_) - 8,
                        "Scroll to see older notifications (" +
                            std::to_string(notify_scroll_offset_ + 1) + "/" +
                            std::to_string(notify_state_.notifications.size()) + ")",
                        9, 0x64748b);
    }
}

void Panel::handle_notification_center_click(int16_t x, int16_t y, uint8_t button) {
    if (button == XCB_BUTTON_INDEX_4) {
        if (notify_scroll_offset_ > 0) {
            --notify_scroll_offset_;
            popup_dirty_ = true;
        }
        return;
    }
    if (button == XCB_BUTTON_INDEX_5) {
        const int max_scroll = compute_notif_max_scroll();
        if (notify_scroll_offset_ < max_scroll) {
            ++notify_scroll_offset_;
            popup_dirty_ = true;
        }
        return;
    }
    if (button != XCB_BUTTON_INDEX_1) return;

    // Close X
    if (y >= 12 && y <= 36 && x >= popup_w_ - 36 && x <= popup_w_ - 12) {
        close_popup();
        return;
    }
    // DND toggle pill
    if (y >= 48 && y <= 74 && x >= 14 && x <= 186) {
        const bool next_dnd = !notify_state_.dnd;
        notify_state_.dnd = next_dnd;
        send_notify_command(std::string("{\"cmd\":\"set_dnd\",\"dnd\":") +
                            (next_dnd ? "true}" : "false}"));
        panel_dirty_ = true;
        popup_dirty_ = true;
        return;
    }
    // Clear All
    if (!notify_state_.notifications.empty() &&
        y >= 48 && y <= 74 && x >= popup_w_ - 96 && x <= popup_w_ - 14) {
        send_notify_command("{\"cmd\":\"clear_all\"}");
        notify_state_.notifications.clear();
        notify_state_.unread_count = 0;
        notify_scroll_offset_ = 0;
        panel_dirty_ = true;
        popup_dirty_ = true;
        return;
    }
    // Cards: individual dismiss X or action pills
    for (const auto& c : notif_card_hits_) {
        if (y >= c.y && y <= c.y + c.h) {
            if (x >= c.dismiss_x && x <= c.dismiss_x + c.dismiss_w &&
                y >= c.dismiss_y && y <= c.dismiss_y + c.dismiss_h) {
                send_notify_command("{\"cmd\":\"dismiss\",\"id\":" + std::to_string(c.id) + "}");
                return;
            }
            for (const auto& ar : c.actions) {
                if (x >= ar.x && x <= ar.x + ar.w && y >= ar.y && y <= ar.y + ar.h) {
                    send_notify_command("{\"cmd\":\"invoke_action\",\"id\":" + std::to_string(c.id) +
                                        ",\"action\":\"" + notify_json_escape(ar.key) + "\"}");
                    return;
                }
            }
            return;
        }
    }
}

namespace {

struct RunActionDef {
    const char* key;
    const char* aliases;
    const char* badge;
    const char* title;
    const char* subtitle;
};

constexpr std::array<RunActionDef, 28> kRunActions = {{
    {"help", "help commands guide cheatsheet list manual ?", "?", "Command Palette Help", "Show all Alt+F2 commands & what they do (shortcut: help)"},
    {"c", "term terminal console shell luna bash", "sh", "Open Terminal", "Launch Lunar Terminal with Luna shell (shortcut: c)"},
    {"term", "terminal lunar-terminal skin zsh bash", "sh", "Lunar Terminal (Skinned)", "Launch translucent themed Lunar Terminal"},
    {"s", "settings lunar preferences config theme", "set", "Lunar Settings", "Open Lunar Settings app (shortcut: s)"},
    {"test", "testing sandbox vm showcase demo test features", "test", "DE Testing Sandbox VM", "Test DE features safely in isolated sandbox VM"},
    {"whatsnew", "new update changelog latest features", "new", "What's New (Latest)", "Preview & test only the latest Lunar DE features"},
    {"connect", "phone android mobile qr connect remote", "app", "Lunar DE Connect (Phone)", "Pair your Android phone via QR code or PIN"},
    {"bg", "background apps processes tasks kill close monitor", "bg", "Background Apps & Quick Close", "Inspect & close background/running apps (shortcut: bg)"},
    {"coverbar", "taskbar cover panel overlap over bar apps", "ui", "Toggle Apps Over Taskbar", "Allow non-fullscreen apps to cover the taskbar (shortcut: coverbar)"},
    {"shot", "screenshot snip area picture capture image", "shot", "Screenshot Selected Area", "Drag to capture area & copy PNG (shortcut: shot)"},
    {"shotfull", "fullscreen full screen snapshot", "shot", "Screenshot Full Screen", "Capture active display & copy PNG (shortcut: shotfull)"},
    {"rec", "record video screenrecord screen capture mp4", "rec", "Record Selected Screen (Video)", "Choose screen or area to record video (shortcut: rec)"},
    {"recarea", "record area region video", "rec", "Record Selected Area (Video)", "Drag area to record MP4 video (shortcut: recarea)"},
    {"borders", "border outline frame bar windows toggle", "ui", "Toggle Window Borders", "Show or hide border outline around windows (shortcut: borders)"},
    {"titlebars", "titlebar titlebars headers decorations window", "ui", "Toggle Window Titlebars", "Show or hide window titlebar decorations (shortcut: titlebars)"},
    {"livewp", "live wallpaper lw video html mp4 background", "wp", "Toggle Live Wallpaper", "Start or stop built-in live wallpaper service (shortcut: livewp)"},
    {"livewpgrid", "live wallpapers gallery 40 animated background", "wp", "Live Wallpapers (40+)", "Browse & pick from 40+ animated live wallpapers"},
    {"livewpnext", "next live wallpaper cycle", "wp", "Next Live Wallpaper", "Advance to the next shipped or custom live wallpaper"},
    {"d", "display displays monitor screen resolution", "disp", "Display Settings", "Configure monitors & scaling (shortcut: d)"},
    {"w", "wp wallpaper wallpapers background picture", "wp", "Wallpaper Picker", "Choose from 40+ Live & 48+ Static wallpapers (shortcut: w)"},
    {"a", "appearance layout layouts bar dock theme", "ui", "Appearance & 6 Layouts", "Switch panel layout & theme (shortcut: a)"},
    {"g", "apps grid overview launcher menu", "apps", "Full-Screen Apps Grid", "Open full-screen GNOME overview (shortcut: g)"},
    {"live", "gemini ai voice assistant", "ai", "Gemini Live Assistant", "Toggle voice & screen vision (shortcut: live)"},
    {"lock", "lock screen lockscreen sleep", "lock", "Lock Screen", "Lock current session (shortcut: lock)"},
    {"r", "restart update reload rebuild", "sys", "Restart & Update Lunar DE", "Reload Lunar DE components (shortcut: r)"},
    {"l", "logout exit quit session", "exit", "Log Out of Lunar DE", "End X11 desktop session (shortcut: l)"},
    {"reboot", "reboot restart-pc", "pwr", "Reboot Computer", "Restart system now"},
    {"p", "poweroff shutdown halt", "pwr", "Power Off Computer", "Shut down system (shortcut: p)"},
}};

} // namespace

void Panel::load_bar_layout() {
    settings_ = load_lunar_settings();
    if (!settings_.cursor_theme.empty()) {
        setenv("XCURSOR_THEME", settings_.cursor_theme.c_str(), 1);
    }
    const std::string xcs = std::to_string(std::clamp(settings_.cursor_size, 16, 64));
    setenv("XCURSOR_SIZE", xcs.c_str(), 1);
    const std::string n = normalize_panel_layout(settings_.panel_layout);
    if (n == "taskbar") bar_layout_ = BarLayout::Taskbar;
    else if (n == "taskbar-top") bar_layout_ = BarLayout::TaskbarTop;
    else if (n == "floating-dock") bar_layout_ = BarLayout::FloatingDock;
    else if (n == "classic-bottom") bar_layout_ = BarLayout::ClassicBottom;
    else if (n == "compact-bottom") bar_layout_ = BarLayout::CompactBottom;
    else bar_layout_ = BarLayout::TopBar;

    num_desktops_ = static_cast<uint32_t>(std::max(1, settings_.workspaces));
    if (current_desktop_ >= num_desktops_) {
        current_desktop_ = num_desktops_ - 1;
    }
    compute_bar_geometry(primary_mon_rect_, bar_layout_, panel_x_, panel_y_, width_, height_);
}

void Panel::set_bar_layout(BarLayout layout) {
    if (bar_layout_ == layout) return;
    settings_ = load_lunar_settings();
    bar_layout_ = layout;
    switch (layout) {
    case BarLayout::Taskbar: settings_.panel_layout = "taskbar"; break;
    case BarLayout::TaskbarTop: settings_.panel_layout = "taskbar-top"; break;
    case BarLayout::FloatingDock: settings_.panel_layout = "floating-dock"; break;
    case BarLayout::ClassicBottom: settings_.panel_layout = "classic-bottom"; break;
    case BarLayout::CompactBottom: settings_.panel_layout = "compact-bottom"; break;
    default: settings_.panel_layout = "top"; break;
    }
    save_lunar_settings(settings_);

    compute_bar_geometry(primary_mon_rect_, bar_layout_, panel_x_, panel_y_, width_, height_);
    apply_panel_window_geometry();
    recreate_backbuffer();
    rebuild_background_strip();
    publish_dock_properties();
    redraw();
    close_popup();
    xcb_flush(conn_);
}

void Panel::reload_settings() {
    load_bar_layout();
    taskbar_pins_ = load_taskbar_pins(app_registry_);
    app_registry_.ensure_icons_cached(taskbar_pins_);
    refresh_client_list();
    apply_panel_window_geometry();
    recreate_backbuffer();
    rebuild_background_strip(false);
    sync_taskbar_visibility();
    last_clock_ = format_clock();
    redraw();
    if (popup_kind_ != PopupKind::None) {
        popup_dirty_ = true;
        redraw_popup();
    }
    xcb_flush(conn_);
}

void Panel::reload_pins() {
    taskbar_pins_ = load_taskbar_pins(app_registry_);
    app_registry_.ensure_icons_cached(taskbar_pins_);
    bind_tasks_to_pins();
    panel_dirty_ = true;
    redraw();
    if (popup_kind_ == PopupKind::AppMenu || popup_kind_ == PopupKind::GnomeAppGrid) {
        popup_dirty_ = true;
        redraw_popup();
    }
    xcb_flush(conn_);
}

void Panel::handle_appearance_click(int16_t x, int16_t y, uint8_t button) {
    if (button != XCB_BUTTON_INDEX_1) return;

    // Close X
    if (x >= popup_w_ - 36 && x <= popup_w_ - 10 && y >= 10 && y <= 36) {
        close_popup();
        return;
    }

    const int card_w = std::max(96, (static_cast<int>(popup_w_) - 60) / 3);
    const int gap = 12;
    constexpr std::array<BarLayout, 6> kLayouts = {
        BarLayout::TopBar,
        BarLayout::Taskbar,
        BarLayout::TaskbarTop,
        BarLayout::FloatingDock,
        BarLayout::ClassicBottom,
        BarLayout::CompactBottom,
    };

    // 2x3 Layout Option Cards (row 0: y=56..192, row 1: y=204..340)
    int clicked_row = -1;
    if (y >= 56 && y <= 192) {
        clicked_row = 0;
    } else if (y >= 204 && y <= 340) {
        clicked_row = 1;
    }
    if (clicked_row >= 0) {
        for (int col = 0; col < 3; ++col) {
            const int cx = 18 + col * (card_w + gap);
            if (x >= cx && x <= cx + card_w) {
                set_bar_layout(kLayouts[static_cast<size_t>(clicked_row * 3 + col)]);
                return;
            }
        }
    }

    // Bottom 4 Action Buttons (y=358..394)
    if (y >= 358 && y <= 394) {
        const int btn_w = std::max(80, (static_cast<int>(popup_w_) - 72) / 4);
        const int bx0 = 18;
        const int bx1 = bx0 + btn_w + gap;
        const int bx2 = bx1 + btn_w + gap;
        const int bx3 = bx2 + btn_w + gap;
        if (x >= bx0 && x <= bx0 + btn_w) {
            wp_group_ = "Live (40+)";
            open_popup(PopupKind::WallpaperPicker);
        } else if (x >= bx1 && x <= bx1 + btn_w) {
            wp_group_ = "48 Free";
            open_popup(PopupKind::WallpaperPicker);
        } else if (x >= bx2 && x <= bx2 + btn_w) {
            close_popup();
            spawn_display_settings();
        } else if (x >= bx3 && x <= bx3 + btn_w) {
            close_popup();
            spawn_lunar_settings();
        }
    }
}

void Panel::draw_appearance() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);
    const uint32_t acc_tint = accent_tint_rgb(settings_.accent_color);

    f_bold.draw_text(popup_canvas_, 18, 34, "Appearance - 6 Panel Layouts", 15, 0xf8fafc);

    // Close X
    {
        const float cx = static_cast<float>(popup_w_ - 24);
        const float cy = 26.0f;
        const bool hov = (last_popup_hover_id_ == 10);
        fill_circle_aa(popup_canvas_, cx, cy, 12.0f, hov ? 0xef4444 : 0x262d3b, 1.0f);
        draw_line_aa(popup_canvas_, cx - 4.0f, cy - 4.0f, cx + 4.0f, cy + 4.0f, 1.5f, 0xe2e8f0, 0.95f);
        draw_line_aa(popup_canvas_, cx + 4.0f, cy - 4.0f, cx - 4.0f, cy + 4.0f, 1.5f, 0xe2e8f0, 0.95f);
    }

    const int card_w = std::max(96, (static_cast<int>(popup_w_) - 60) / 3);
    const int gap = 12;

    struct LayoutCardSpec {
        BarLayout layout;
        const char* title;
        const char* desc;
    };
    constexpr std::array<LayoutCardSpec, 6> kCards = {{
        {BarLayout::TopBar, "Top Bar", "Compact 28px top bar"},
        {BarLayout::Taskbar, "Taskbar (Bottom)", "Centered 46px bottom bar"},
        {BarLayout::TaskbarTop, "Taskbar (Top)", "Centered 46px top bar"},
        {BarLayout::FloatingDock, "Floating Dock", "Rounded 52px bottom dock"},
        {BarLayout::ClassicBottom, "Classic Bottom", "Left Apps + wide tasks"},
        {BarLayout::CompactBottom, "Compact Bottom", "Minimal 30px bottom bar"},
    }};

    for (size_t i = 0; i < kCards.size(); ++i) {
        const auto& spec = kCards[i];
        const int row = static_cast<int>(i / 3);
        const int col = static_cast<int>(i % 3);
        const int x = 18 + col * (card_w + gap);
        const int y = (row == 0) ? 56 : 204;
        const int h = 136;
        const bool active = (bar_layout_ == spec.layout);
        const bool hov = (last_popup_hover_id_ == static_cast<int>(100 + i));

        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(x), static_cast<float>(y),
                             static_cast<float>(card_w), static_cast<float>(h),
                             10.0f, active ? acc_tint : (hov ? 0x252d3e : 0x1e2430), 1.0f);
        stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(x + 0.5f), static_cast<float>(y + 0.5f),
                               static_cast<float>(card_w - 1), static_cast<float>(h - 1),
                               10.0f, active ? 2.0f : 1.0f,
                               active ? acc : (hov ? 0x64748b : 0x334155), 0.95f);

        // Mini desktop preview box
        const int px = x + 12;
        const int py = y + 12;
        const int pw = card_w - 24;
        const int ph = 72;
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px), static_cast<float>(py),
                             static_cast<float>(pw), static_cast<float>(ph),
                             6.0f, 0x0f172a, 1.0f);
        // Decorative window inside preview
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + 18), static_cast<float>(py + 16),
                             static_cast<float>(std::max(32, pw / 2)), static_cast<float>(ph - 34),
                             4.0f, 0x1e293b, 0.72f);

        if (spec.layout == BarLayout::Taskbar) {
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px), static_cast<float>(py + ph - 14),
                                 static_cast<float>(pw), 14.0f, 4.0f, 0x1e293b, 1.0f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + pw / 2 - 24),
                                 static_cast<float>(py + ph - 11), 48.0f, 8.0f, 3.0f, acc, 0.92f);
        } else if (spec.layout == BarLayout::TaskbarTop) {
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px), static_cast<float>(py),
                                 static_cast<float>(pw), 14.0f, 4.0f, 0x1e293b, 1.0f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + pw / 2 - 24),
                                 static_cast<float>(py + 3), 48.0f, 8.0f, 3.0f, acc, 0.92f);
        } else if (spec.layout == BarLayout::FloatingDock) {
            const float dw = static_cast<float>(std::max(80, pw - 26));
            const float dx = static_cast<float>(px) + (pw - dw) * 0.5f;
            fill_rounded_rect_aa(popup_canvas_, dx, static_cast<float>(py + ph - 18),
                                 dw, 14.0f, 7.0f, 0x263348, 0.96f);
            stroke_rounded_rect_aa(popup_canvas_, dx + 0.5f, static_cast<float>(py + ph - 17.5f),
                                   dw - 1.0f, 13.0f, 6.5f, 1.0f, acc, 0.85f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + pw / 2 - 22),
                                 static_cast<float>(py + ph - 14), 44.0f, 6.0f, 3.0f, acc, 0.92f);
        } else if (spec.layout == BarLayout::ClassicBottom) {
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px), static_cast<float>(py + ph - 14),
                                 static_cast<float>(pw), 14.0f, 4.0f, 0x1e293b, 1.0f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + 4), static_cast<float>(py + ph - 11),
                                 22.0f, 8.0f, 2.5f, acc, 0.95f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + 30), static_cast<float>(py + ph - 11),
                                 38.0f, 8.0f, 2.5f, 0x64748b, 0.85f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + 72), static_cast<float>(py + ph - 11),
                                 32.0f, 8.0f, 2.5f, 0x475569, 0.75f);
        } else if (spec.layout == BarLayout::CompactBottom) {
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px), static_cast<float>(py + ph - 10),
                                 static_cast<float>(pw), 10.0f, 4.0f, 0x1e293b, 1.0f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + 6), static_cast<float>(py + ph - 7),
                                 12.0f, 4.0f, 2.0f, acc, 0.92f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + pw / 2 - 12), static_cast<float>(py + ph - 7),
                                 24.0f, 4.0f, 2.0f, 0xe2e8f0, 0.8f);
        } else {
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px), static_cast<float>(py),
                                 static_cast<float>(pw), 10.0f, 4.0f, 0x1e293b, 1.0f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + 6), static_cast<float>(py + 3),
                                 12.0f, 4.0f, 2.0f, acc, 0.92f);
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(px + pw / 2 - 12), static_cast<float>(py + 3),
                                 24.0f, 4.0f, 2.0f, 0xe2e8f0, 0.8f);
        }

        if (active) {
            const int aw = 46;
            fill_rounded_rect_aa(popup_canvas_, static_cast<float>(x + card_w - aw - 12),
                                 static_cast<float>(y + 88), static_cast<float>(aw), 18.0f,
                                 9.0f, acc_fill, 0.96f);
            f_bold.draw_text(popup_canvas_, x + card_w - aw - 5, y + 100, "Active", 10, 0xffffff);
        }

        f_bold.draw_text(popup_canvas_, x + 12, y + 104, spec.title, 13, 0xf8fafc);
        f_reg.draw_text(popup_canvas_, x + 12, y + 123,
                        ellipsize(f_reg, spec.desc, 11, card_w - 24), 11,
                        active ? 0xe2e8f0 : 0x94a3b8);
    }

    struct ActionBtnSpec {
        const char* label;
        uint32_t bg;
        uint32_t fg;
    };
    const std::array<ActionBtnSpec, 4> kBtns = {{
        {"Live Wallpapers", 0x1e3a5f, 0x93c5fd},
        {"Static Wallpapers", 0x262d3b, 0xf1f5f9},
        {"Display Settings", 0x262d3b, 0xf1f5f9},
        {"Lunar Settings", acc_fill, 0xffffff},
    }};
    const int btn_w = std::max(80, (static_cast<int>(popup_w_) - 72) / 4);
    for (size_t i = 0; i < kBtns.size(); ++i) {
        const int bx = 18 + static_cast<int>(i) * (btn_w + gap);
        const bool bhov = (last_popup_hover_id_ == static_cast<int>(200 + i));
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(bx), 358.0f,
                             static_cast<float>(btn_w), 36.0f, 8.0f,
                             bhov && i < 3 ? 0x334155 : kBtns[i].bg, 1.0f);
        if (bhov) {
            stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(bx) + 0.5f, 358.5f,
                                   static_cast<float>(btn_w - 1), 35.0f, 8.0f, 1.0f, acc, 0.85f);
        }
        const int tw = f_bold.measure_text(kBtns[i].label, 11);
        f_bold.draw_text(popup_canvas_, bx + std::max(6, (btn_w - tw) / 2), 380,
                         kBtns[i].label, 11, kBtns[i].fg);
    }
}

void Panel::spawn_display_settings() {
    const std::string tool = resolve_lunar_tool("lunar-displays");
    const std::string cmd = shell_single_quote(tool);
    spawn_command(cmd.c_str());
}

void Panel::spawn_lunar_settings(const char* extra_arg) {
    const std::string tool = resolve_lunar_tool("lunar-settings");
    std::string cmd = shell_single_quote(tool);
    if (extra_arg && *extra_arg) {
        cmd += " ";
        cmd += extra_arg;
    }
    spawn_command(cmd.c_str());
}

void Panel::spawn_lunar_capture(const char* mode) {
    const std::string tool = resolve_lunar_tool("lunar-capture");
    std::string cmd = shell_single_quote(tool);
    if (mode && *mode) {
        cmd += " ";
        cmd += shell_single_quote(mode);
    }
    spawn_command(cmd.c_str());
}

void Panel::power_off_system() {
    spawn_command("systemctl poweroff || loginctl poweroff");
}

void Panel::restart_and_update_lunar() {
    const std::string script_path = resolve_lunar_tool("lunar-restart-update");
    const std::string cmd = shell_single_quote(script_path) + " --panel-pid " + std::to_string(getpid());
    spawn_command(cmd.c_str());
}

void Panel::load_run_history() {
    run_history_.clear();
    const std::string path = lunar_cache_dir() + "/run_history";
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = trim_copy(line);
        if (!t.empty()) {
            run_history_.push_back(t);
            if (run_history_.size() >= 24) break;
        }
    }
}

void Panel::append_run_history(const std::string& cmd) {
    const std::string t = trim_copy(cmd);
    if (t.empty() || t.size() > 240) return;

    run_history_.erase(
        std::remove(run_history_.begin(), run_history_.end(), t),
        run_history_.end());
    run_history_.insert(run_history_.begin(), t);
    if (run_history_.size() > 24) {
        run_history_.resize(24);
    }

    std::error_code ec;
    const std::filesystem::path dir(lunar_cache_dir());
    std::filesystem::create_directories(dir, ec);
    std::ofstream out(dir / "run_history", std::ios::trunc);
    if (out.is_open()) {
        for (const auto& item : run_history_) {
            out << item << '\n';
        }
    }
}

void Panel::update_run_suggestions() {
    run_suggestions_.clear();
    run_selected_idx_ = 0;

    const std::string q = trim_copy(run_query_);
    const std::string ql = to_lower_copy(q);

    auto add_sug = [&](const RunSuggestion& s) {
        if (static_cast<int>(run_suggestions_.size()) >= kMaxRunRows) return;
        for (const auto& existing : run_suggestions_) {
            if (existing.kind == s.kind && existing.payload == s.payload &&
                existing.app_index == s.app_index) {
                return;
            }
        }
        run_suggestions_.push_back(s);
    };

    if (q.empty()) {
        if (recording_active_) {
            add_sug(RunSuggestion{
                "action", "stop", "Stop Video Recording",
                "Finalize & save active screen recording (" + recording_elapsed_ + ")",
                "stop", -1
            });
        }
        for (size_t i = 0; i < run_history_.size() && i < 1; ++i) {
            add_sug(RunSuggestion{
                "shell", "rec", run_history_[i], "Recent command", run_history_[i], -1
            });
        }
        constexpr std::array<const char*, 7> kDefaultOrder = {"c", "s", "shot", "rec", "w", "a", "p"};
        for (const char* k : kDefaultOrder) {
            for (const auto& act : kRunActions) {
                if (std::string(act.key) == k) {
                    add_sug(RunSuggestion{"action", act.badge, act.title, act.subtitle, act.key, -1});
                    break;
                }
            }
        }
        return;
    }

    if (recording_active_ &&
        (ql == "stop" || std::string("stop video recording").find(ql) != std::string::npos)) {
        add_sug(RunSuggestion{
            "action", "stop", "Stop Video Recording",
            "Finalize & save active screen recording (" + recording_elapsed_ + ")",
            "stop", -1
        });
    }

    // Web search explicit trigger (? query or web query)
    if (q.front() == '?' || ql.rfind("web ", 0) == 0) {
        const std::string term = trim_copy(q.front() == '?' ? q.substr(1) : q.substr(4));
        if (!term.empty()) {
            add_sug(RunSuggestion{
                "web", "web", "Search Web: " + term, "Open default browser", term, -1
            });
        }
    }

    // Path trigger (/... or ~...)
    if (q.front() == '/' || q.front() == '~') {
        add_sug(RunSuggestion{
            "path", "path", "Open Path: " + q, "Open file or folder with xdg-open", q, -1
        });
        add_sug(RunSuggestion{
            "shell", "sh", "Execute: " + q, "Run directly in /bin/sh", q, -1
        });
        return;
    }

    // Explicit shell prefix or shell metacharacters (keeps `sh -c '...' > ...` deterministic)
    const bool explicit_shell =
        (!q.empty() && q.front() == '>') ||
        (q.find_first_of("'\"|;&$`") != std::string::npos) ||
        (q.find(" >") != std::string::npos) ||
        (q.find(">>") != std::string::npos);
    if (explicit_shell) {
        const std::string shell_cmd = (q.front() == '>') ? trim_copy(q.substr(1)) : q;
        if (!shell_cmd.empty()) {
            add_sug(RunSuggestion{
                "shell", "sh", "Run Shell: " + shell_cmd, "Execute in /bin/sh -c", shell_cmd, -1
            });
        }
    } else {
        std::string math_res;
        if (try_eval_math_expr(q, math_res)) {
            add_sug(RunSuggestion{
                "calc", "=", math_res, "Result copied to clipboard on Enter", math_res, -1
            });
        }
    }

    // 1. Built-in quick actions (exact key match prioritized first!)
    for (const auto& act : kRunActions) {
        if (ql == act.key) {
            add_sug(RunSuggestion{"action", act.badge, act.title, act.subtitle, act.key, -1});
        }
    }
    for (const auto& act : kRunActions) {
        const std::string key_l = act.key;
        const std::string alias_l = act.aliases;
        const std::string title_l = to_lower_copy(act.title);
        if (key_l != ql &&
            (key_l.rfind(ql, 0) == 0 || alias_l.find(ql) != std::string::npos ||
             title_l.find(ql) != std::string::npos)) {
            add_sug(RunSuggestion{"action", act.badge, act.title, act.subtitle, act.key, -1});
        }
    }

    // 2. Installed desktop applications (prefix matches first, then substring)
    const auto& apps = app_registry_.apps();
    std::vector<std::pair<int, int>> app_matches;
    for (size_t i = 0; i < apps.size(); ++i) {
        const std::string nlow = to_lower_copy(apps[i].name);
        const std::string clow = to_lower_copy(apps[i].exec_cmd);
        const std::string mlow = to_lower_copy(apps[i].comment);
        int score = 999;
        if (nlow == ql) score = 0;
        else if (nlow.rfind(ql, 0) == 0) score = 1;
        else if (nlow.find(ql) != std::string::npos) score = 2;
        else if (clow.find(ql) != std::string::npos || mlow.find(ql) != std::string::npos) score = 3;
        if (score < 999) {
            app_matches.emplace_back(score, static_cast<int>(i));
        }
    }
    std::sort(app_matches.begin(), app_matches.end());
    for (const auto& [score, idx] : app_matches) {
        (void)score;
        const auto& app = apps[idx];
        add_sug(RunSuggestion{
            "app", "app", app.name,
            app.comment.empty() ? app.exec_cmd : app.comment,
            app.name, idx
        });
        if (static_cast<int>(run_suggestions_.size()) >= kMaxRunRows) break;
    }

    // 3. Matching recent commands
    for (const auto& h : run_history_) {
        if (to_lower_copy(h).find(ql) != std::string::npos) {
            add_sug(RunSuggestion{"shell", "rec", h, "Recent command", h, -1});
        }
    }

    // 4. Shell & Web fallbacks
    if (q.front() != '=' && q.front() != '?') {
        const std::string sh_cmd = (q.front() == '>') ? trim_copy(q.substr(1)) : q;
        if (!sh_cmd.empty()) {
            add_sug(RunSuggestion{"shell", "sh", "Run Command: " + sh_cmd, "Execute in /bin/sh", sh_cmd, -1});
        }
        add_sug(RunSuggestion{"web", "web", "Search Web for \"" + q + "\"", "Open default browser", q, -1});
    }
}

void Panel::execute_run_suggestion(const RunSuggestion& s) {
    if (s.kind == "calc") {
        close_popup();
        const std::string cmd =
            "printf '%s' " + shell_single_quote(s.payload) +
            " | (xclip -in -selection clipboard >/dev/null 2>&1 || "
            "xsel --clipboard --input >/dev/null 2>&1)";
        spawn_command(cmd.c_str());
        return;
    }

    if (s.kind == "app" && s.app_index >= 0 &&
        static_cast<size_t>(s.app_index) < app_registry_.apps().size()) {
        const DesktopApp app = app_registry_.apps()[s.app_index];
        append_run_history(app.name);
        if (app.id == "zorin-appearance.desktop") {
            open_popup(PopupKind::Appearance);
            return;
        }
        close_popup();
        AppRegistry::launch_app(app);
        return;
    }

    if (s.kind == "action") {
        const std::string key = to_lower_copy(trim_copy(s.payload));
        if (key == "help" || key == "?") {
            open_popup(PopupKind::RunHelp);
        } else if (key == "w") {
            open_popup(PopupKind::WallpaperPicker);
        } else if (key == "a") {
            open_popup(PopupKind::Appearance);
        } else if (key == "g") {
            open_popup(PopupKind::GnomeAppGrid);
        } else if (key == "live") {
            open_popup(PopupKind::GeminiLive);
        } else if (key == "bg") {
            open_popup(PopupKind::BackgroundApps);
        } else if (key == "coverbar") {
            settings_ = load_lunar_settings();
            settings_.windows_cover_taskbar = !settings_.windows_cover_taskbar;
            save_lunar_settings(settings_);
            send_wm_action(ipc::kWmReloadSettings);
            close_popup();
        } else if (key == "s") {
            close_popup();
            spawn_lunar_settings();
        } else if (key == "test") {
            close_popup();
            spawn_lunar_settings("--page testing");
        } else if (key == "whatsnew") {
            close_popup();
            spawn_lunar_settings("--page testing --latest-only");
        } else if (key == "connect") {
            close_popup();
            spawn_lunar_settings("--page connect");
        } else if (key == "term") {
            close_popup();
            spawn_terminal();
        } else if (key == "d") {
            close_popup();
            spawn_display_settings();
        } else if (key == "shot") {
            close_popup();
            spawn_lunar_capture("area");
        } else if (key == "shotfull") {
            close_popup();
            spawn_lunar_capture("screen");
        } else if (key == "rec") {
            close_popup();
            spawn_lunar_capture("record");
        } else if (key == "recarea") {
            close_popup();
            spawn_lunar_capture("record-area");
        } else if (key == "stop") {
            close_popup();
            spawn_lunar_capture("stop");
        } else if (key == "borders") {
            settings_ = load_lunar_settings();
            settings_.show_window_borders = !settings_.show_window_borders;
            save_lunar_settings(settings_);
            send_wm_action(ipc::kWmReloadSettings);
            close_popup();
        } else if (key == "titlebars") {
            settings_ = load_lunar_settings();
            settings_.show_window_titlebars = !settings_.show_window_titlebars;
            save_lunar_settings(settings_);
            send_wm_action(ipc::kWmReloadSettings);
            close_popup();
        } else if (key == "livewp" || key == "lw") {
            close_popup();
            const std::string cmd = shell_single_quote(resolve_lunar_tool("lunar-live-wallpaper")) + " toggle";
            spawn_command(cmd.c_str());
        } else if (key == "livewpgrid") {
            wp_group_ = "Live (40+)";
            open_popup(PopupKind::WallpaperPicker);
        } else if (key == "livewpnext") {
            close_popup();
            const std::string cmd = shell_single_quote(resolve_lunar_tool("lunar-live-wallpaper")) + " next";
            spawn_command(cmd.c_str());
        } else if (key == "lock") {
            close_popup();
            spawn_command("loginctl lock-session || xdg-screensaver lock");
        } else if (key == "reboot") {
            close_popup();
            spawn_command("systemctl reboot || loginctl reboot");
        } else {
            execute_run_command(key);
        }
        return;
    }

    if (s.kind == "web") {
        append_run_history("? " + s.payload);
        close_popup();
        const std::string url = "https://www.google.com/search?q=" + url_encode_query(s.payload);
        const std::string cmd = "xdg-open " + shell_single_quote(url);
        spawn_command(cmd.c_str());
        return;
    }

    if (s.kind == "path") {
        std::string target = s.payload;
        if (!target.empty() && target.front() == '~') {
            if (const char* home = std::getenv("HOME"); home && *home) {
                target = std::string(home) + target.substr(1);
            }
        }
        append_run_history(s.payload);
        close_popup();
        const std::string cmd = "xdg-open " + shell_single_quote(target);
        spawn_command(cmd.c_str());
        return;
    }

    if (!s.payload.empty()) {
        append_run_history(s.payload);
    }
    execute_run_command(s.payload);
}

void Panel::execute_run_command(const std::string& raw) {
    const std::string trimmed = trim_copy(raw);
    close_popup();
    if (trimmed.empty()) return;

    const std::string lower = to_lower_copy(trimmed);
    if (lower == "help" || lower == "?") {
        open_popup(PopupKind::RunHelp);
    } else if (lower == "c") {
        spawn_terminal();
    } else if (lower == "s") {
        spawn_lunar_settings();
    } else if (lower == "d") {
        spawn_display_settings();
    } else if (lower == "r") {
        restart_and_update_lunar();
    } else if (lower == "l") {
        send_wm_exit();
    } else if (lower == "p") {
        power_off_system();
    } else {
        spawn_command(trimmed.c_str());
    }
}

void Panel::handle_run_dialog_click(int16_t x, int16_t y, uint8_t button) {
    if (button != XCB_BUTTON_INDEX_1) return;

    // Close X
    if (x >= popup_w_ - 38 && y <= 38) {
        close_popup();
        return;
    }

    // "? Help" pill button next to Alt+F2 badge
    if (x >= 210 && x <= 274 && y >= 13 && y <= 35) {
        open_popup(PopupKind::RunHelp);
        return;
    }

    // Clear input 'x' pill
    if (!run_query_.empty() && y >= 46 && y <= 86 &&
        x >= popup_w_ - 52 && x <= popup_w_ - 18) {
        run_query_.clear();
        update_run_suggestions();
        return;
    }

    const int list_end_y = kRunListY + static_cast<int>(run_suggestions_.size()) * kRunRowH;
    if (y >= kRunListY && y < list_end_y && x >= 16 && x <= popup_w_ - 16) {
        const size_t idx = static_cast<size_t>((y - kRunListY) / kRunRowH);
        if (idx < run_suggestions_.size()) {
            execute_run_suggestion(run_suggestions_[idx]);
        }
    }
}

void Panel::draw_run_dialog() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);
    const uint32_t acc_tint = accent_tint_rgb(settings_.accent_color);

    f_bold.draw_text(popup_canvas_, 18, 30, "Command Palette", 14, 0xf8fafc);

    // Subtle Alt+F2 badge next to title + clickable "? Help" pill
    fill_rounded_rect_aa(popup_canvas_, 152.0f, 15.0f, 52.0f, 18.0f, 5.0f, 0x262d3b, 1.0f);
    f_reg.draw_text(popup_canvas_, 160, 28, "Alt+F2", 11, 0x94a3b8);

    {
        const bool help_hov = (last_popup_hover_id_ == 12);
        fill_rounded_rect_aa(popup_canvas_, 212.0f, 14.0f, 60.0f, 20.0f, 6.0f,
                             help_hov ? acc_fill : 0x262d3b, 1.0f);
        stroke_rounded_rect_aa(popup_canvas_, 212.5f, 14.5f, 59.0f, 19.0f, 6.0f, 1.0f,
                               acc, help_hov ? 0.95f : 0.45f);
        f_bold.draw_text(popup_canvas_, 222, 28, "? Help", 11, help_hov ? 0xffffff : acc);
    }

    // Close X button
    {
        const float cx = static_cast<float>(popup_w_ - 24);
        const float cy = 24.0f;
        const bool close_hov = (last_popup_hover_id_ == 10);
        fill_circle_aa(popup_canvas_, cx, cy, 11.0f, close_hov ? 0xdc2626 : 0x262d3b, 1.0f);
        draw_line_aa(popup_canvas_, cx - 4.0f, cy - 4.0f, cx + 4.0f, cy + 4.0f, 1.5f, 0xe2e8f0, 0.95f);
        draw_line_aa(popup_canvas_, cx + 4.0f, cy - 4.0f, cx - 4.0f, cy + 4.0f, 1.5f, 0xe2e8f0, 0.95f);
    }

    // Input box
    const int box_x = 16;
    const int box_y = 46;
    const int box_w = popup_w_ - 32;
    const int box_h = 40;
    fill_rounded_rect_aa(popup_canvas_, static_cast<float>(box_x), static_cast<float>(box_y),
                         static_cast<float>(box_w), static_cast<float>(box_h),
                         9.0f, 0x202736, 1.0f);
    stroke_rounded_rect_aa(popup_canvas_, static_cast<float>(box_x) + 0.5f,
                           static_cast<float>(box_y) + 0.5f,
                           static_cast<float>(box_w - 1), static_cast<float>(box_h - 1),
                           9.0f, 1.4f, acc, 0.92f);

    f_bold.draw_text(popup_canvas_, box_x + 12, box_y + 25, ">", 13, acc);
    if (run_query_.empty()) {
        f_reg.draw_text(popup_canvas_, box_x + 28, box_y + 25,
                        "Type app, =math, ?web, /path, or command...", 13, 0x64748b);
    } else {
        const std::string shown = ellipsize(f_reg, run_query_ + "|", 13, box_w - 68);
        f_reg.draw_text(popup_canvas_, box_x + 28, box_y + 25, shown, 13, 0xf8fafc);

        const float clx = static_cast<float>(popup_w_ - 34);
        const float cly = static_cast<float>(box_y) + static_cast<float>(box_h) * 0.5f;
        fill_circle_aa(popup_canvas_, clx, cly, 9.5f, last_popup_hover_id_ == 11 ? 0x475569 : 0x2d3748, 1.0f);
        draw_line_aa(popup_canvas_, clx - 3.0f, cly - 3.0f, clx + 3.0f, cly + 3.0f, 1.4f, 0xe2e8f0, 0.95f);
        draw_line_aa(popup_canvas_, clx + 3.0f, cly - 3.0f, clx - 3.0f, cly + 3.0f, 1.4f, 0xe2e8f0, 0.95f);
    }

    // Dynamic Suggestion Rows (up to 7 rows)
    const int n_rows = std::min<int>(kMaxRunRows, static_cast<int>(run_suggestions_.size()));
    for (int i = 0; i < n_rows; ++i) {
        const RunSuggestion& s = run_suggestions_[i];
        const int ry = kRunListY + i * kRunRowH;
        const bool selected = (i == run_selected_idx_);
        const bool hov = (last_popup_hover_id_ == 20 + i);
        if (selected || hov) {
            fill_rounded_rect_aa(popup_canvas_, 16.0f, static_cast<float>(ry + 1),
                                 static_cast<float>(popup_w_ - 32),
                                 static_cast<float>(kRunRowH - 2),
                                 7.0f, selected ? acc_tint : 0x252d3d, 1.0f);
        }
        if (selected) {
            fill_rounded_rect_aa(popup_canvas_, 16.0f, static_cast<float>(ry + 6),
                                 3.0f, static_cast<float>(kRunRowH - 12), 1.5f, acc, 0.98f);
        }

        if (s.kind == "app" && s.app_index >= 0 &&
            static_cast<size_t>(s.app_index) < app_registry_.apps().size()) {
            app_registry_.draw_app_icon(popup_canvas_, app_registry_.apps()[s.app_index],
                                        24, ry + (kRunRowH - 22) / 2, 22, f_bold);
        } else {
            uint32_t badge_bg = 0x262d3b;
            uint32_t badge_fg = acc;
            if (s.kind == "calc") {
                badge_bg = 0x064e3b;
                badge_fg = 0x34d399;
            } else if (s.kind == "web") {
                badge_bg = 0x312e81;
                badge_fg = 0xa5b4fc;
            } else if (s.kind == "path") {
                badge_bg = 0x451a03;
                badge_fg = 0xfbbf24;
            } else if (s.badge == "stop") {
                badge_bg = 0x7f1d1d;
                badge_fg = 0xfca5a5;
            } else if (s.badge == "rec") {
                badge_bg = 0x4c0519;
                badge_fg = 0xfda4af;
            } else if (s.kind == "action") {
                badge_bg = selected ? acc_fill : 0x262d3b;
                badge_fg = selected ? 0xffffff : acc;
            }
            fill_rounded_rect_aa(popup_canvas_, 24.0f, static_cast<float>(ry + 6),
                                 34.0f, 22.0f, 6.0f, badge_bg, 1.0f);
            const std::string blbl = ellipsize(f_bold, s.badge.empty() ? s.kind : s.badge, 10, 30);
            const int btw = f_bold.measure_text(blbl, 10);
            f_bold.draw_text(popup_canvas_, 24 + (34 - btw) / 2, ry + 20, blbl, 10, badge_fg);
        }

        const int text_x = 68;
        const int max_title_w = std::max(120, static_cast<int>(popup_w_) - text_x - 165);
        const std::string title_el = ellipsize(f_bold, s.title, 12, max_title_w);
        f_bold.draw_text(popup_canvas_, text_x, ry + 21, title_el, 12,
                         (selected || hov) ? 0xffffff : 0xf1f5f9);

        if (!s.subtitle.empty()) {
            const int title_w = f_bold.measure_text(title_el, 12);
            const int sub_avail = std::max(60, static_cast<int>(popup_w_) - (text_x + title_w + 28));
            const std::string sub_el = ellipsize(f_reg, s.subtitle, 11, sub_avail);
            const int sub_w = f_reg.measure_text(sub_el, 11);
            f_reg.draw_text(popup_canvas_, popup_w_ - sub_w - 24, ry + 21, sub_el, 11,
                            selected ? 0xcbd5e1 : 0x64748b);
        }
    }

    f_reg.draw_text(popup_canvas_, 18, popup_h_ - 12,
                    "Enter: Run  |  Up/Down: Select  |  Type 'help' for all commands  |  Esc: Close", 11, 0x64748b);
}

void Panel::handle_run_help_click(int16_t x, int16_t y, uint8_t button) {
    struct PrefixHelp { const char* cmd; const char* desc; };
    static constexpr std::array<PrefixHelp, 4> kPrefixHelps = {{
        {"=<expr>", "Instant math calculator (e.g. =2+2*10)"},
        {"?<query>", "Search the web in your default browser"},
        {"/path", "Open folder or file path (supports ~/...)"},
        {"<app>", "Fuzzy-search & launch any installed application"},
    }};
    const int total_rows = static_cast<int>(kPrefixHelps.size() + kRunActions.size());
    const int vis_rows = std::max(1, (static_cast<int>(popup_h_) - kRunHelpListY - 30) / kRunHelpRowH);
    const int max_scroll = std::max(0, total_rows - vis_rows);

    if (button == XCB_BUTTON_INDEX_4) {
        run_help_scroll_ = std::max(0, run_help_scroll_ - 2);
        return;
    }
    if (button == XCB_BUTTON_INDEX_5) {
        run_help_scroll_ = std::min(max_scroll, run_help_scroll_ + 2);
        return;
    }
    if (button != XCB_BUTTON_INDEX_1) return;

    // Close X button
    if (x >= popup_w_ - 38 && y <= 38) {
        close_popup();
        return;
    }
    // Back button -> return to Command Palette
    if (x >= popup_w_ - 116 && x <= popup_w_ - 46 && y >= 12 && y <= 36) {
        open_popup(PopupKind::RunDialog);
        return;
    }

    // Click any built-in command row to execute it directly
    if (y >= kRunHelpListY && y < popup_h_ - 26 && x >= 14 && x <= popup_w_ - 18) {
        const int row_idx = run_help_scroll_ + (y - kRunHelpListY) / kRunHelpRowH;
        const int act_idx = row_idx - static_cast<int>(kPrefixHelps.size());
        if (act_idx >= 0 && static_cast<size_t>(act_idx) < kRunActions.size()) {
            const auto& act = kRunActions[act_idx];
            if (std::string_view(act.key) == "help") {
                open_popup(PopupKind::RunDialog);
                return;
            }
            RunSuggestion s;
            s.kind = "action";
            s.badge = act.badge;
            s.title = act.title;
            s.subtitle = act.subtitle;
            s.payload = act.key;
            execute_run_suggestion(s);
        }
    }
}

void Panel::draw_run_help() {
    const FontRenderer& f_bold = has_bold_font_ ? font_bold_ : font_regular_;
    const FontRenderer& f_reg = has_regular_font_ ? font_regular_ : font_bold_;
    const uint32_t acc = accent_primary_rgb(settings_.accent_color);
    const uint32_t acc_fill = accent_fill_rgb(settings_.accent_color);
    const uint32_t acc_tint = accent_tint_rgb(settings_.accent_color);

    struct HelpRow {
        std::string cmd;
        std::string desc;
        bool is_prefix = false;
    };
    std::vector<HelpRow> rows;
    rows.reserve(4 + kRunActions.size());
    rows.push_back({"=<expr>", "Instant math calculator (e.g. =2+2*10)", true});
    rows.push_back({"?<query>", "Search the web in your default browser", true});
    rows.push_back({"/path", "Open folder or file path (supports ~/...)", true});
    rows.push_back({"<app>", "Fuzzy-search & launch any installed application", true});
    for (const auto& act : kRunActions) {
        rows.push_back({act.key, std::string(act.title) + " — " + act.subtitle, false});
    }

    const int vis_rows = std::max(1, (static_cast<int>(popup_h_) - kRunHelpListY - 30) / kRunHelpRowH);
    const int max_scroll = std::max(0, static_cast<int>(rows.size()) - vis_rows);
    run_help_scroll_ = std::clamp(run_help_scroll_, 0, max_scroll);

    // Header
    f_bold.draw_text(popup_canvas_, 18, 30, "Alt+F2 Command Palette Help", 14, 0xf8fafc);
    fill_rect_alpha(popup_canvas_, 16, 44, popup_w_ - 32, 1, 0xffffff, 0.10f);

    // Back button
    {
        const bool back_hov = (last_popup_hover_id_ == 11);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(popup_w_ - 114), 13.0f,
                             64.0f, 22.0f, 7.0f, back_hov ? acc_fill : 0x262d3b, 1.0f);
        f_bold.draw_text(popup_canvas_, popup_w_ - 102, 28, "< Back", 11,
                         back_hov ? 0xffffff : 0xcbd5e1);
    }

    // Close X button
    {
        const float cx = static_cast<float>(popup_w_ - 24);
        const float cy = 24.0f;
        const bool close_hov = (last_popup_hover_id_ == 10);
        fill_circle_aa(popup_canvas_, cx, cy, 11.0f, close_hov ? 0xdc2626 : 0x262d3b, 1.0f);
        draw_line_aa(popup_canvas_, cx - 4.0f, cy - 4.0f, cx + 4.0f, cy + 4.0f, 1.5f, 0xe2e8f0, 0.95f);
        draw_line_aa(popup_canvas_, cx + 4.0f, cy - 4.0f, cx - 4.0f, cy + 4.0f, 1.5f, 0xe2e8f0, 0.95f);
    }

    // Scrollable command rows
    for (int i = 0; i < vis_rows; ++i) {
        const int idx = run_help_scroll_ + i;
        if (idx < 0 || static_cast<size_t>(idx) >= rows.size()) break;
        const HelpRow& row = rows[idx];
        const int ry = kRunHelpListY + i * kRunHelpRowH;
        const bool hov = (last_popup_hover_id_ == 20 + i);
        if (hov) {
            fill_rounded_rect_aa(popup_canvas_, 14.0f, static_cast<float>(ry + 1),
                                 static_cast<float>(popup_w_ - 34),
                                 static_cast<float>(kRunHelpRowH - 2),
                                 7.0f, row.is_prefix ? 0x252d3d : acc_tint, 1.0f);
        }

        const uint32_t pill_bg = row.is_prefix ? 0x1e293b : (hov ? acc_fill : 0x262d3b);
        const uint32_t pill_fg = row.is_prefix ? 0x34d399 : (hov ? 0xffffff : acc);
        fill_rounded_rect_aa(popup_canvas_, 18.0f, static_cast<float>(ry + 5),
                             96.0f, 20.0f, 5.0f, pill_bg, 1.0f);
        const std::string cmd_el = ellipsize(f_bold, row.cmd, 11, 86);
        const int cw = f_bold.measure_text(cmd_el, 11);
        f_bold.draw_text(popup_canvas_, 18 + (96 - cw) / 2, ry + 19, cmd_el, 11, pill_fg);

        const int desc_x = 124;
        const int desc_w = std::max(100, static_cast<int>(popup_w_) - desc_x - 24);
        const std::string desc_el = ellipsize(f_reg, row.desc, 12, desc_w);
        f_reg.draw_text(popup_canvas_, desc_x, ry + 19, desc_el, 12,
                        hov ? 0xffffff : 0xdbeafe);
    }

    // Subtle scrollbar track + thumb
    if (max_scroll > 0) {
        const int track_x = popup_w_ - 12;
        const int track_y = kRunHelpListY + 2;
        const int track_h = vis_rows * kRunHelpRowH - 4;
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(track_x), static_cast<float>(track_y),
                             4.0f, static_cast<float>(track_h), 2.0f, 0xffffff, 0.08f);
        const float ratio = static_cast<float>(vis_rows) / static_cast<float>(rows.size());
        const float thumb_h = std::max(24.0f, static_cast<float>(track_h) * ratio);
        const float frac = static_cast<float>(run_help_scroll_) / static_cast<float>(max_scroll);
        const float thumb_y = static_cast<float>(track_y) + frac * (static_cast<float>(track_h) - thumb_h);
        fill_rounded_rect_aa(popup_canvas_, static_cast<float>(track_x), thumb_y,
                             4.0f, thumb_h, 2.0f, acc, 0.72f);
    }

    f_reg.draw_text(popup_canvas_, 18, popup_h_ - 11,
                    "Click any command to run  |  Scroll / Up-Down: Browse  |  Backspace: Back  |  Esc: Close",
                    11, 0x64748b);
}

} // namespace lunar
