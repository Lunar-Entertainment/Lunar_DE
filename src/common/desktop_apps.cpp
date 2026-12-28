#include "common/desktop_apps.hpp"
#include "common/xcb_utils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <png.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_set>

namespace fs = std::filesystem;

namespace lunar {

namespace {

void png_quiet_warning_cb(png_structp, png_const_charp) {}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string clean_exec_line(const std::string& raw) {
    // Strip Flatpak @@u ... @@ / @@ ... @@ forwarding markers and --file-forwarding
    std::string s = raw;
    for (const char* marker : {"--file-forwarding", "@@u", "@@"}) {
        size_t pos = 0;
        const size_t mlen = std::char_traits<char>::length(marker);
        while ((pos = s.find(marker, pos)) != std::string::npos) {
            s.erase(pos, mlen);
        }
    }

    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 1 < s.size()) {
            char next = s[i + 1];
            if (next == '%') {
                out.push_back('%');
                ++i;
                continue;
            }
            if (std::string("fFuUdDnNickvm").find(next) != std::string::npos) {
                ++i;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return trim(out);
}

std::string map_category(const std::string& raw_cats) {
    const std::string low = to_lower(raw_cats);
    if (low.find("network") != std::string::npos ||
        low.find("webbrowser") != std::string::npos ||
        low.find("email") != std::string::npos) {
        return "Internet";
    }
    if (low.find("development") != std::string::npos ||
        low.find("ide") != std::string::npos) {
        return "Dev";
    }
    if (low.find("graphics") != std::string::npos ||
        low.find("photography") != std::string::npos ||
        low.find("3dgraphics") != std::string::npos) {
        return "Graphics";
    }
    if (low.find("audiovideo") != std::string::npos ||
        low.find("audio") != std::string::npos ||
        low.find("video") != std::string::npos ||
        low.find("music") != std::string::npos) {
        return "Media";
    }
    if (low.find("office") != std::string::npos) {
        return "Office";
    }
    if (low.find("settings") != std::string::npos ||
        low.find("system") != std::string::npos ||
        low.find("packagemanager") != std::string::npos) {
        return "System";
    }
    return "Utilities";
}

bool executable_exists(const std::string& bin) {
    if (bin.empty()) return false;
    if (bin.find('/') != std::string::npos) {
        return access(bin.c_str(), X_OK) == 0;
    }
    const char* path_env = std::getenv("PATH");
    if (!path_env || !*path_env) return false;
    std::string path_str(path_env);
    size_t start = 0;
    while (start <= path_str.size()) {
        size_t end = path_str.find(':', start);
        if (end == std::string::npos) end = path_str.size();
        const std::string dir = path_str.substr(start, end - start);
        const std::string full = (dir.empty() ? "." : dir) + "/" + bin;
        if (access(full.c_str(), X_OK) == 0) return true;
        if (end == path_str.size()) break;
        start = end + 1;
    }
    return false;
}

std::string resolve_executable_path(const std::string& bin) {
    if (bin.empty()) return {};
    std::error_code ec;
    if (bin.find('/') != std::string::npos) {
        if (access(bin.c_str(), X_OK) == 0) {
            fs::path canon = fs::weakly_canonical(bin, ec);
            return (!ec && !canon.empty()) ? canon.string() : bin;
        }
        return {};
    }
    const char* path_env = std::getenv("PATH");
    if (!path_env || !*path_env) return {};
    std::string path_str(path_env);
    size_t start = 0;
    while (start <= path_str.size()) {
        size_t end = path_str.find(':', start);
        if (end == std::string::npos) end = path_str.size();
        const std::string dir = path_str.substr(start, end - start);
        const std::string full = (dir.empty() ? "." : dir) + "/" + bin;
        if (access(full.c_str(), X_OK) == 0) {
            fs::path canon = fs::weakly_canonical(full, ec);
            return (!ec && !canon.empty()) ? canon.string() : full;
        }
        if (end == path_str.size()) break;
        start = end + 1;
    }
    return {};
}

std::string pin_icon_cache_dir_path() {
    const char* xdg_cache = std::getenv("XDG_CACHE_HOME");
    if (xdg_cache && *xdg_cache) {
        return std::string(xdg_cache) + "/lunar-de/pin-icons";
    }
    const char* home = std::getenv("HOME");
    if (home && *home) {
        return std::string(home) + "/.cache/lunar-de/pin-icons";
    }
    return "/tmp/lunar-de-pin-icons";
}

std::string shell_quote_exec_path(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

std::string icon_cache_dir_path() {
    const char* xdg_cache = std::getenv("XDG_CACHE_HOME");
    if (xdg_cache && *xdg_cache) {
        return std::string(xdg_cache) + "/lunar-de/icons";
    }
    const char* home = std::getenv("HOME");
    if (home && *home) {
        return std::string(home) + "/.cache/lunar-de/icons";
    }
    return "/tmp/lunar-de-icons";
}

std::string icon_index_cache_path() {
    const char* xdg_cache = std::getenv("XDG_CACHE_HOME");
    if (xdg_cache && *xdg_cache) {
        return std::string(xdg_cache) + "/lunar-de/icon-index-v1.tsv";
    }
    const char* home = std::getenv("HOME");
    if (home && *home) {
        return std::string(home) + "/.cache/lunar-de/icon-index-v1.tsv";
    }
    return "/tmp/lunar-de-icon-index-v1.tsv";
}

std::string compute_icon_roots_sig(const char* home) {
    std::vector<std::string> dirs;
    if (home && *home) {
        dirs.push_back(std::string(home) + "/.local/share/icons");
        dirs.push_back(std::string(home) + "/.local/share/flatpak/exports/share/icons");
    }
    dirs.emplace_back("/var/lib/flatpak/exports/share/icons/hicolor");
    dirs.emplace_back("/usr/share/icons");
    dirs.emplace_back("/usr/share/icons/hicolor");
    dirs.emplace_back("/usr/share/pixmaps");

    std::string sig;
    std::error_code ec;
    for (const auto& d : dirs) {
        struct stat st{};
        if (stat(d.c_str(), &st) == 0) {
            size_t cnt = 0;
            for (const auto& e : fs::directory_iterator(d, ec)) {
                (void)e;
                ++cnt;
                if (cnt >= 512) break;
            }
            sig += d + ":" + std::to_string(st.st_mtim.tv_sec) + "." +
                   std::to_string(st.st_mtim.tv_nsec) + "." + std::to_string(cnt) + ";";
        } else {
            sig += d + ":missing;";
        }
    }
    return sig;
}

std::string resolve_lunar_terminal_bin() {
    std::error_code ec;
    const std::string self_exe = resolve_self_exe_path("");
    if (!self_exe.empty()) {
        const fs::path exe_dir = fs::path(self_exe).parent_path();
        const std::array<fs::path, 3> cands = {{
            exe_dir / "lunar-terminal",
            exe_dir.parent_path() / "scripts" / "lunar-terminal",
            fs::path("/usr/bin/lunar-terminal"),
        }};
        for (const auto& c : cands) {
            if (fs::exists(c, ec) && ::access(c.c_str(), X_OK) == 0) {
                return c.lexically_normal().string();
            }
        }
    }
    const std::string from_path = resolve_executable_path("lunar-terminal");
    if (!from_path.empty()) return from_path;
    return "x-terminal-emulator";
}

bool has_shell_metacharacters(const std::string& cmd) {
    for (size_t i = 0; i < cmd.size(); ++i) {
        const char c = cmd[i];
        if (std::string("|&;<>()$`*?~=\n\r").find(c) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> parse_simple_argv(const std::string& cmd) {
    std::vector<std::string> out;
    std::string cur;
    bool in_tok = false;
    bool in_sq = false;
    bool in_dq = false;
    for (size_t i = 0; i < cmd.size(); ++i) {
        char c = cmd[i];
        if (in_sq) {
            if (c == '\'') {
                in_sq = false;
            } else {
                cur.push_back(c);
            }
            in_tok = true;
            continue;
        }
        if (in_dq) {
            if (c == '"') {
                in_dq = false;
            } else if (c == '\\' && i + 1 < cmd.size()) {
                cur.push_back(cmd[++i]);
            } else {
                cur.push_back(c);
            }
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
    if (in_sq || in_dq) return {};
    if (in_tok) out.push_back(std::move(cur));
    return out;
}

void close_inherited_fds_fast() {
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, 3, ~0U, 0) == 0) {
        return;
    }
#endif
    for (int fd = 3; fd < 256; ++fd) {
        ::close(fd);
    }
}

std::string fnv1a_64_hex(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[17]{};
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return std::string(buf);
}

std::string strip_icon_ext(std::string s) {
    const std::string low = to_lower(s);
    for (const char* ext : {".png", ".svg", ".xpm", ".ico"}) {
        const size_t elen = std::char_traits<char>::length(ext);
        if (low.size() > elen && low.compare(low.size() - elen, elen, ext) == 0) {
            s.resize(s.size() - elen);
            break;
        }
    }
    return s;
}

bool is_generic_icon_stem(const std::string& raw_stem) {
    const std::string low = to_lower(raw_stem);
    static constexpr std::array<const char*, 9> kGeneric = {
        "code", "icon", "app", "logo", "default", "application", "favicon", "main", "product"
    };
    for (const char* g : kGeneric) {
        if (low == g) return true;
    }
    return false;
}

bool needs_icon_raster_cache(const std::string& src) {
    if (src.empty()) return false;
    if (src.rfind("asar://", 0) == 0 || src.rfind("appimage://", 0) == 0) return true;
    const fs::path p(src);
    if (p.filename() == ".DirIcon") return true;
    const std::string ext = to_lower(p.extension().string());
    return ext == ".svg" || ext == ".xpm" || ext == ".ico" ||
           ext == ".jpg" || ext == ".jpeg" || ext == ".webp";
}

std::string make_icon_cache_path(const std::string& cache_dir, const std::string& app_id,
                                 const std::string& src) {
    std::string stem = (src.rfind("asar://", 0) == 0 || src.rfind("appimage://", 0) == 0)
                           ? fs::path(app_id).stem().string()
                           : fs::path(src).stem().string();
    std::string clean;
    clean.reserve(stem.size());
    for (unsigned char c : stem) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
            clean.push_back(static_cast<char>(c));
        } else {
            clean.push_back('_');
        }
    }
    if (clean.empty()) clean = "icon";
    return cache_dir + "/" + clean + "_" + fnv1a_64_hex(src) + "_128.png";
}

int score_icon_file(const fs::path& p, int theme_priority) {
    const std::string low_path = to_lower(p.string());
    const std::string low_stem = to_lower(p.stem().string());
    const std::string ext = to_lower(p.extension().string());

    int score = theme_priority * 10;
    if (low_path.find("/apps/") != std::string::npos) {
        score += 400;
    } else if (low_path.find("/pixmaps/") != std::string::npos) {
        score += 300;
    } else if (low_path.find("/categories/") != std::string::npos ||
               low_path.find("/places/") != std::string::npos ||
               low_path.find("/devices/") != std::string::npos) {
        score += 200;
    } else if (low_path.find("/mimetypes/") != std::string::npos) {
        score += 120;
    } else if (low_path.find("/status/") != std::string::npos ||
               low_path.find("/emblems/") != std::string::npos) {
        score += 60;
    } else if (low_path.find("/actions/") != std::string::npos) {
        score += 20;
    }

    if ((low_stem.size() >= 9 && low_stem.compare(low_stem.size() - 9, 9, "-symbolic") == 0) ||
        low_stem.find("-symbolic.") != std::string::npos ||
        low_path.find("/symbolic/") != std::string::npos) {
        score -= 500;
    }

    if (ext == ".png") {
        if (low_path.find("/128x128") != std::string::npos ||
            low_path.find("/256x256") != std::string::npos) {
            score += 180;
        } else if (low_path.find("/512x512") != std::string::npos ||
                   low_path.find("/1024x1024") != std::string::npos ||
                   low_path.find("/64x64") != std::string::npos) {
            score += 165;
        } else if (low_path.find("/96x96") != std::string::npos ||
                   low_path.find("/72x72") != std::string::npos ||
                   low_path.find("/192x192") != std::string::npos) {
            score += 155;
        } else if (low_path.find("/48x48") != std::string::npos) {
            score += 140;
        } else if (low_path.find("/36x36") != std::string::npos) {
            score += 100;
        } else if (low_path.find("/32x32") != std::string::npos) {
            score += 80;
        } else if (low_path.find("/24x24") != std::string::npos ||
                   low_path.find("/22x22") != std::string::npos ||
                   low_path.find("/16x16") != std::string::npos) {
            score += 20;
        } else {
            score += 130;
        }
    } else if (ext == ".svg") {
        score += 160;
    } else if (ext == ".xpm") {
        score += 10;
    } else if (ext == ".ico") {
        score += 5;
    }
    return score;
}

std::string next_exec_token(const std::string& cmd, size_t& pos) {
    while (pos < cmd.size() && std::isspace(static_cast<unsigned char>(cmd[pos]))) ++pos;
    if (pos >= cmd.size()) return {};
    std::string tok;
    const char q = (cmd[pos] == '"' || cmd[pos] == '\'') ? cmd[pos++] : '\0';
    while (pos < cmd.size()) {
        const char ch = cmd[pos++];
        if (q != '\0') {
            if (ch == '\\' && q == '"' && pos < cmd.size()) {
                tok.push_back(cmd[pos++]);
            } else if (ch == q) {
                break;
            } else {
                tok.push_back(ch);
            }
        } else {
            if (std::isspace(static_cast<unsigned char>(ch))) break;
            if (ch == '\\' && pos < cmd.size()) tok.push_back(cmd[pos++]);
            else tok.push_back(ch);
        }
    }
    return tok;
}

std::string extract_first_command_token(const std::string& cmd) {
    const auto argv = parse_simple_argv(cmd);
    if (!argv.empty()) {
        bool in_systemd_run = false;
        for (size_t i = 0; i < argv.size(); ++i) {
            const std::string& tok = argv[i];
            if (tok.empty()) continue;
            const std::string base = fs::path(tok).filename().string();
            if (in_systemd_run) {
                if (tok == "--") {
                    in_systemd_run = false;
                    continue;
                }
                if (tok == "-p" || tok == "--property" || tok == "-E" || tok == "--setenv" ||
                    tok == "-u" || tok == "--unit" || tok == "--slice" ||
                    tok == "--working-directory" || tok == "--description") {
                    if (i + 1 < argv.size()) ++i;
                    continue;
                }
                if (tok.front() == '-') continue;
                in_systemd_run = false;
            }
            if (base == "systemd-run") {
                in_systemd_run = true;
                continue;
            }
            if (base == "env" || base == "nohup" || base == "gamemoderun" ||
                base == "mangohud" || base == "prime-run" || base == "dbus-launch") {
                continue;
            }
            if (base == "nice" || base == "ionice") {
                while (i + 1 < argv.size() && !argv[i + 1].empty() && argv[i + 1].front() == '-') {
                    ++i;
                    if ((argv[i] == "-n" || argv[i] == "-c") && i + 1 < argv.size()) ++i;
                }
                continue;
            }
            if (tok == "-i" || tok == "-u") {
                if (tok == "-u" && i + 1 < argv.size()) ++i;
                continue;
            }
            if (tok.find('=') != std::string::npos && tok.front() != '/') continue;
            return tok;
        }
        return {};
    }
    size_t pos = 0;
    std::string tok = next_exec_token(cmd, pos);
    if (tok == "env" || tok == "/usr/bin/env") {
        while (!(tok = next_exec_token(cmd, pos)).empty()) {
            if (tok.find('=') == std::string::npos && tok != "-i" && tok != "-u") {
                return tok;
            }
        }
        return {};
    }
    return tok;
}

std::string clean_executable_display_name(const std::string& filename, std::string& out_wm_hint) {
    std::string base = filename;
    static constexpr std::array<const char*, 16> kExecExts = {
        ".appimage", ".x86_64", ".x86", ".amd64", ".arm64", ".aarch64",
        ".desktop", ".bin", ".run", ".sh", ".py", ".pl", ".rb", ".lua",
        ".out", ".elf"
    };
    bool stripped = true;
    while (stripped && base.size() > 1) {
        stripped = false;
        const std::string low = to_lower(base);
        for (const char* ext : kExecExts) {
            const size_t elen = std::char_traits<char>::length(ext);
            if (low.size() > elen && low.compare(low.size() - elen, elen, ext) == 0) {
                base.resize(base.size() - elen);
                stripped = true;
                break;
            }
        }
    }
    if (base.empty()) base = filename;

    std::string low_base = to_lower(base);
    size_t wm_end = low_base.size();
    for (size_t i = 1; i + 1 < low_base.size(); ++i) {
        if (low_base[i] == '-' || low_base[i] == '_') {
            const char next = low_base[i + 1];
            if (std::isdigit(static_cast<unsigned char>(next)) ||
                (next == 'v' && i + 2 < low_base.size() &&
                 std::isdigit(static_cast<unsigned char>(low_base[i + 2])))) {
                wm_end = i;
                break;
            }
            const std::string tail = low_base.substr(i + 1);
            if (tail.rfind("linux", 0) == 0 || tail.rfind("x86", 0) == 0 ||
                tail.rfind("amd64", 0) == 0 || tail.rfind("arm64", 0) == 0 ||
                tail.rfind("aarch64", 0) == 0) {
                wm_end = i;
                break;
            }
        }
    }
    out_wm_hint = low_base.substr(0, wm_end);

    if (base.find(' ') == std::string::npos && base.find('_') != std::string::npos) {
        std::replace(base.begin(), base.end(), '_', ' ');
    }
    return trim(base.empty() ? filename : base);
}

void spawn_icon_raster_batch(const std::string& cache_dir, const std::string& batch) {
    if (batch.empty()) return;
    std::error_code ec;
    fs::create_directories(cache_dir, ec);
    std::string helper_script;
    const std::string self_exe = resolve_self_exe_path("");
    if (!self_exe.empty()) {
        const fs::path base_dir = fs::path(self_exe).parent_path().parent_path();
        const std::array<fs::path, 2> exe_cands = {{
            base_dir / "share" / "lunar-de" / "scripts" / "render_icons.py",
            base_dir / "scripts" / "render_icons.py",
        }};
        for (const fs::path& cand : exe_cands) {
            if (fs::exists(cand, ec)) {
                helper_script = cand.lexically_normal().string();
                break;
            }
        }
    }
    if (helper_script.empty()) {
        const std::array<const char*, 3> fallbacks = {
            "/usr/share/lunar-de/scripts/render_icons.py",
            "/usr/local/share/lunar-de/scripts/render_icons.py",
            "/home/lunar/Lunar_DE/scripts/render_icons.py",
        };
        for (const char* cand : fallbacks) {
            if (fs::exists(cand, ec)) {
                helper_script = cand;
                break;
            }
        }
    }
    if (helper_script.empty()) return;

    const std::string batch_file = "/tmp/lunar-icon-batch-" + std::to_string(getpid()) + ".tsv";
    std::ofstream bout(batch_file, std::ios::trunc);
    if (!bout.is_open()) return;
    bout.write(batch.data(), static_cast<std::streamsize>(batch.size()));
    bout.close();

    const pid_t rpid = fork();
    if (rpid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        const int in_fd = open(batch_file.c_str(), O_RDONLY);
        if (in_fd >= 0) {
            dup2(in_fd, STDIN_FILENO);
            if (in_fd > STDIN_FILENO) close(in_fd);
        }
        const int null_fd = open("/dev/null", O_WRONLY);
        if (null_fd >= 0) {
            dup2(null_fd, STDOUT_FILENO);
            dup2(null_fd, STDERR_FILENO);
            if (null_fd > STDERR_FILENO) close(null_fd);
        }
        close_inherited_fds_fast();
        const std::string lock_file = "/tmp/lunar-icon-raster-" + std::to_string(getuid()) + ".lock";
        const std::string sh_cmd =
            "flock " + shell_quote_exec_path(lock_file) + " python3 " +
            shell_quote_exec_path(helper_script) + "; rm -f " +
            shell_quote_exec_path(batch_file);
        const char* argv[] = {"/bin/sh", "-c", sh_cmd.c_str(), nullptr};
        execvp(argv[0], const_cast<char* const*>(argv));
        _exit(127);
    }
}

bool parse_desktop_file(const fs::path& path, DesktopApp& out) {
    std::ifstream in(path);
    if (!in.is_open()) return false;

    bool in_main_group = false;
    bool no_display = false;
    bool hidden = false;
    std::string type;
    std::string raw_cats;
    std::string try_exec;

    out = DesktopApp{};
    out.id = path.filename().string();

    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            if (line == "[Desktop Entry]") {
                in_main_group = true;
            } else if (in_main_group) {
                break; // Stop before [Desktop Action ...] sections
            }
            continue;
        }
        if (!in_main_group) continue;

        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim(line.substr(0, eq));
        const std::string val = trim(line.substr(eq + 1));

        if (key == "Type") type = val;
        else if (key == "Name" && out.name.empty()) out.name = val;
        else if (key == "Comment" && out.comment.empty()) out.comment = val;
        else if (key == "Exec" && out.exec_cmd.empty()) out.exec_cmd = clean_exec_line(val);
        else if (key == "TryExec" && try_exec.empty()) try_exec = val;
        else if (key == "Path" && out.working_dir.empty()) out.working_dir = val;
        else if (key == "Icon" && out.icon_name.empty()) out.icon_name = val;
        else if (key == "StartupWMClass" && out.wm_class.empty()) out.wm_class = val;
        else if (key == "Categories" && raw_cats.empty()) raw_cats = val;
        else if (key == "NoDisplay") no_display = (to_lower(val) == "true");
        else if (key == "Hidden") hidden = (to_lower(val) == "true");
        else if (key == "Terminal") out.terminal = (to_lower(val) == "true");
    }

    if (type != "Application" || no_display || hidden || out.name.empty() || out.exec_cmd.empty()) {
        return false;
    }
    if (!try_exec.empty() && !executable_exists(try_exec)) {
        return false;
    }
    const std::string first_bin = extract_first_command_token(out.exec_cmd);
    if (!first_bin.empty() && first_bin.front() == '/' && !executable_exists(first_bin)) {
        return false;
    }

    out.category = map_category(raw_cats);
    return true;
}

bool decode_png_rgba_into(FILE* fp, std::vector<uint8_t>& rgba, std::vector<png_bytep>& row_ptrs,
                          png_uint_32& out_w, png_uint_32& out_h) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, png_quiet_warning_cb);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        return false;
    }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    png_init_io(png, fp);
    png_read_info(png, info);

    const png_uint_32 src_w = png_get_image_width(png, info);
    const png_uint_32 src_h = png_get_image_height(png, info);
    const png_byte color_type = png_get_color_type(png, info);
    const png_byte bit_depth = png_get_bit_depth(png, info);

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }

    png_read_update_info(png, info);
    if (src_w == 0 || src_h == 0 || src_w > 4096 || src_h > 4096) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    rgba.resize(static_cast<size_t>(src_w) * src_h * 4);
    row_ptrs.resize(src_h);
    for (png_uint_32 y = 0; y < src_h; ++y) {
        row_ptrs[y] = rgba.data() + static_cast<size_t>(y) * src_w * 4;
    }
    png_read_image(png, row_ptrs.data());
    png_destroy_read_struct(&png, &info, nullptr);
    out_w = src_w;
    out_h = src_h;
    return true;
}

RgbaIcon load_png_scaled(const std::string& path, int target_size) {
    RgbaIcon out;
    out.attempted = true;
    if (path.empty() || target_size <= 0) return out;

    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return out;

    std::vector<uint8_t> rgba;
    std::vector<png_bytep> row_ptrs;
    png_uint_32 src_w = 0, src_h = 0;
    const bool ok = decode_png_rgba_into(fp, rgba, row_ptrs, src_w, src_h);
    std::fclose(fp);
    if (!ok) return out;

    out.width = static_cast<uint16_t>(target_size);
    out.height = static_cast<uint16_t>(target_size);
    out.pixels.resize(static_cast<size_t>(target_size) * target_size);

    if (src_w == static_cast<png_uint_32>(target_size) &&
        src_h == static_cast<png_uint_32>(target_size)) {
        const size_t n = static_cast<size_t>(target_size) * target_size;
        for (size_t i = 0; i < n; ++i) {
            const size_t si = i * 4;
            out.pixels[i] = (static_cast<uint32_t>(rgba[si + 3]) << 24) |
                            (static_cast<uint32_t>(rgba[si]) << 16) |
                            (static_cast<uint32_t>(rgba[si + 1]) << 8) |
                            static_cast<uint32_t>(rgba[si + 2]);
        }
        return out;
    }

    if (src_w > static_cast<png_uint_32>(target_size) ||
        src_h > static_cast<png_uint_32>(target_size)) {
        // Premultiplied separable exact box-filter area downsampling (prevents dark halos & shimmering)
        const double sx_ratio = static_cast<double>(src_w) / static_cast<double>(target_size);
        const double sy_ratio = static_cast<double>(src_h) / static_cast<double>(target_size);

        std::vector<int> h_i0(target_size), h_i1(target_size);
        std::vector<double> h_lw(target_size), h_rw(target_size), h_inv(target_size);
        for (int x = 0; x < target_size; ++x) {
            const double s0 = std::clamp(x * sx_ratio, 0.0, static_cast<double>(src_w) - 1e-6);
            const double s1 = std::clamp((x + 1) * sx_ratio, s0 + 1e-6, static_cast<double>(src_w));
            const int i0 = std::clamp(static_cast<int>(std::floor(s0)), 0, static_cast<int>(src_w) - 1);
            const int i1 = std::clamp(static_cast<int>(std::ceil(s1)) - 1, i0, static_cast<int>(src_w) - 1);
            h_i0[x] = i0;
            h_i1[x] = i1;
            h_lw[x] = (i0 == i1) ? (s1 - s0) : (static_cast<double>(i0 + 1) - s0);
            h_rw[x] = s1 - static_cast<double>(i1);
            h_inv[x] = 1.0 / (s1 - s0);
        }

        std::vector<float> horiz(static_cast<size_t>(src_h) * target_size * 4);
        for (png_uint_32 sy = 0; sy < src_h; ++sy) {
            const uint8_t* src_row = rgba.data() + static_cast<size_t>(sy) * src_w * 4;
            float* dst_row = horiz.data() + static_cast<size_t>(sy) * target_size * 4;
            for (int x = 0; x < target_size; ++x) {
                const int i0 = h_i0[x];
                const int i1 = h_i1[x];
                auto add_px = [&](int sx, double w, double& ar, double& ag, double& ab, double& aa) {
                    const size_t idx = static_cast<size_t>(sx) * 4;
                    const double a = src_row[idx + 3];
                    const double pa = (a / 255.0) * w;
                    ar += src_row[idx] * pa;
                    ag += src_row[idx + 1] * pa;
                    ab += src_row[idx + 2] * pa;
                    aa += a * w;
                };
                double ar = 0.0, ag = 0.0, ab = 0.0, aa = 0.0;
                add_px(i0, h_lw[x], ar, ag, ab, aa);
                for (int sx = i0 + 1; sx < i1; ++sx) {
                    add_px(sx, 1.0, ar, ag, ab, aa);
                }
                if (i1 > i0) {
                    add_px(i1, h_rw[x], ar, ag, ab, aa);
                }
                const double inv = h_inv[x];
                const size_t o = static_cast<size_t>(x) * 4;
                dst_row[o] = static_cast<float>(ar * inv);
                dst_row[o + 1] = static_cast<float>(ag * inv);
                dst_row[o + 2] = static_cast<float>(ab * inv);
                dst_row[o + 3] = static_cast<float>(aa * inv);
            }
        }

        std::vector<float> acc(static_cast<size_t>(target_size) * 4);
        for (int y = 0; y < target_size; ++y) {
            const double t0 = std::clamp(y * sy_ratio, 0.0, static_cast<double>(src_h) - 1e-6);
            const double t1 = std::clamp((y + 1) * sy_ratio, t0 + 1e-6, static_cast<double>(src_h));
            const int j0 = std::clamp(static_cast<int>(std::floor(t0)), 0, static_cast<int>(src_h) - 1);
            const int j1 = std::clamp(static_cast<int>(std::ceil(t1)) - 1, j0, static_cast<int>(src_h) - 1);
            const float inv = static_cast<float>(1.0 / (t1 - t0));

            std::fill(acc.begin(), acc.end(), 0.0f);
            for (int sy = j0; sy <= j1; ++sy) {
                float w = 1.0f;
                if (j0 == j1) w = static_cast<float>(t1 - t0);
                else if (sy == j0) w = static_cast<float>(static_cast<double>(j0 + 1) - t0);
                else if (sy == j1) w = static_cast<float>(t1 - static_cast<double>(j1));
                const float* hrow = horiz.data() + static_cast<size_t>(sy) * target_size * 4;
                for (int x = 0; x < target_size * 4; ++x) {
                    acc[x] += hrow[x] * w;
                }
            }

            uint32_t* out_row = out.pixels.data() + static_cast<size_t>(y) * target_size;
            for (int x = 0; x < target_size; ++x) {
                const size_t o = static_cast<size_t>(x) * 4;
                const float out_a_f = std::clamp(acc[o + 3] * inv, 0.0f, 255.0f);
                const uint32_t a = static_cast<uint32_t>(out_a_f + 0.5f);
                uint32_t r = 0, g = 0, b = 0;
                if (out_a_f > 0.5f) {
                    const float af = out_a_f / 255.0f;
                    r = static_cast<uint32_t>(std::clamp(static_cast<int>(acc[o] * inv / af + 0.5f), 0, 255));
                    g = static_cast<uint32_t>(std::clamp(static_cast<int>(acc[o + 1] * inv / af + 0.5f), 0, 255));
                    b = static_cast<uint32_t>(std::clamp(static_cast<int>(acc[o + 2] * inv / af + 0.5f), 0, 255));
                }
                out_row[x] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
        return out;
    }

    for (int y = 0; y < target_size; ++y) {
        const double sy = ((y + 0.5) * src_h) / target_size - 0.5;
        const uint32_t y0 = static_cast<uint32_t>(std::clamp(sy, 0.0, static_cast<double>(src_h - 1)));
        const uint32_t y1 = std::min(y0 + 1, src_h - 1);
        const double fy = std::max(0.0, sy - y0);

        for (int x = 0; x < target_size; ++x) {
            const double sx = ((x + 0.5) * src_w) / target_size - 0.5;
            const uint32_t x0 = static_cast<uint32_t>(std::clamp(sx, 0.0, static_cast<double>(src_w - 1)));
            const uint32_t x1 = std::min(x0 + 1, src_w - 1);
            const double fx = std::max(0.0, sx - x0);

            const size_t i00 = (static_cast<size_t>(y0) * src_w + x0) * 4;
            const size_t i10 = (static_cast<size_t>(y0) * src_w + x1) * 4;
            const size_t i01 = (static_cast<size_t>(y1) * src_w + x0) * 4;
            const size_t i11 = (static_cast<size_t>(y1) * src_w + x1) * 4;

            const double w00 = (1.0 - fx) * (1.0 - fy);
            const double w10 = fx * (1.0 - fy);
            const double w01 = (1.0 - fx) * fy;
            const double w11 = fx * fy;

            const double a_f = rgba[i00 + 3] * w00 + rgba[i10 + 3] * w10 + rgba[i01 + 3] * w01 + rgba[i11 + 3] * w11;
            const uint32_t a = static_cast<uint32_t>(std::clamp(static_cast<int>(a_f + 0.5), 0, 255));
            uint32_t r = 0, g = 0, b = 0;
            if (a_f > 0.5) {
                const double pa00 = (rgba[i00 + 3] / 255.0) * w00;
                const double pa10 = (rgba[i10 + 3] / 255.0) * w10;
                const double pa01 = (rgba[i01 + 3] / 255.0) * w01;
                const double pa11 = (rgba[i11 + 3] / 255.0) * w11;
                const double af = a_f / 255.0;
                r = static_cast<uint32_t>(std::clamp(static_cast<int>((rgba[i00] * pa00 + rgba[i10] * pa10 + rgba[i01] * pa01 + rgba[i11] * pa11) / af + 0.5), 0, 255));
                g = static_cast<uint32_t>(std::clamp(static_cast<int>((rgba[i00 + 1] * pa00 + rgba[i10 + 1] * pa10 + rgba[i01 + 1] * pa01 + rgba[i11 + 1] * pa11) / af + 0.5), 0, 255));
                b = static_cast<uint32_t>(std::clamp(static_cast<int>((rgba[i00 + 2] * pa00 + rgba[i10 + 2] * pa10 + rgba[i01 + 2] * pa01 + rgba[i11 + 2] * pa11) / af + 0.5), 0, 255));
            }

            out.pixels[static_cast<size_t>(y) * target_size + x] =
                (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    return out;
}

} // namespace

void AppRegistry::load() {
    apps_.clear();
    icon_paths_.clear();
    icon_paths_lower_.clear();
    resolved_app_icons_.clear();
    icon_cache_.clear();

    const char* home = std::getenv("HOME");
    std::vector<std::string> app_dirs;
    if (home && *home) {
        app_dirs.push_back(std::string(home) + "/.local/share/applications");
    }
    app_dirs.push_back("/usr/share/applications");
    if (home && *home) {
        app_dirs.push_back(std::string(home) + "/.local/share/flatpak/exports/share/applications");
    }
    app_dirs.push_back("/var/lib/flatpak/exports/share/applications");
    app_dirs.push_back("/var/lib/snapd/desktop/applications");

    std::unordered_set<std::string> seen_ids;
    std::unordered_set<std::string> seen_names;

    for (const auto& dir : app_dirs) {
        std::error_code ec;
        if (!fs::exists(dir, ec)) continue;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() != ".desktop") continue;
            const std::string id = entry.path().filename().string();
            if (seen_ids.contains(id)) continue;

            DesktopApp app;
            if (parse_desktop_file(entry.path(), app)) {
                std::string name_key = to_lower(app.name);
                if (seen_names.contains(name_key)) {
                    if (dir.find("flatpak") != std::string::npos) {
                        app.name += " (Flatpak)";
                    } else if (dir.find("snapd") != std::string::npos) {
                        app.name += " (Snap)";
                    } else {
                        app.name += " (" + entry.path().stem().string() + ")";
                    }
                    name_key = to_lower(app.name);
                    if (seen_names.contains(name_key)) {
                        app.name += " [" + id + "]";
                        name_key = to_lower(app.name);
                    }
                }
                seen_ids.insert(id);
                seen_names.insert(name_key);
                apps_.push_back(std::move(app));
            }
        }
    }

    std::sort(apps_.begin(), apps_.end(), [](const DesktopApp& a, const DesktopApp& b) {
        return to_lower(a.name) < to_lower(b.name);
    });

    // Load cached icon index if roots are unchanged; otherwise scan & write cache
    const std::string idx_cache_file = icon_index_cache_path();
    const std::string roots_sig = compute_icon_roots_sig(home);
    bool loaded_icon_cache = false;
    {
        std::ifstream cin(idx_cache_file);
        std::string hdr;
        if (cin.is_open() && std::getline(cin, hdr) && hdr == ("LIV1\t" + roots_sig)) {
            std::string line;
            while (std::getline(cin, line)) {
                const size_t t1 = line.find('\t');
                if (t1 == std::string::npos) continue;
                const size_t t2 = line.find('\t', t1 + 1);
                if (t2 == std::string::npos) continue;
                const std::string stem = line.substr(0, t1);
                const int score = std::atoi(line.substr(t1 + 1, t2 - t1 - 1).c_str());
                const std::string path_str = line.substr(t2 + 1);
                if (stem.empty() || path_str.empty()) continue;
                auto it_exact = icon_paths_.find(stem);
                if (it_exact == icon_paths_.end() || score > it_exact->second.score) {
                    icon_paths_[stem] = IndexedIcon{path_str, score};
                }
                const std::string low_stem = to_lower(stem);
                auto it_low = icon_paths_lower_.find(low_stem);
                if (it_low == icon_paths_lower_.end() || score > it_low->second.score) {
                    icon_paths_lower_[low_stem] = IndexedIcon{path_str, score};
                }
            }
            loaded_icon_cache = !icon_paths_.empty();
        }
    }

    if (!loaded_icon_cache) {
        // Scan complete icon theme roots in priority order with quality scoring
        if (home && *home) {
            index_icon_directory(std::string(home) + "/.local/share/icons", 500);
            index_icon_directory(std::string(home) + "/.local/share/flatpak/exports/share/icons", 500);
        }
        struct IconRoot {
            const char* path;
            int priority;
        };
        static constexpr std::array<IconRoot, 9> kIconRoots = {{
            {"/var/lib/flatpak/exports/share/icons/hicolor", 450},
            {"/usr/share/icons/Zorin", 400},
            {"/usr/share/icons/ZorinBlue-Light", 380},
            {"/usr/share/icons/ZorinBlue-Dark", 380},
            {"/usr/share/icons/hicolor", 350},
            {"/usr/share/icons/Adwaita", 300},
            {"/usr/share/icons/gnome", 300},
            {"/usr/share/pixmaps", 250},
            {"/snap", 0}, // Unused placeholder filtered below
        }};
        for (size_t i = 0; i + 1 < kIconRoots.size(); ++i) {
            index_icon_directory(kIconRoots[i].path, kIconRoots[i].priority);
        }

        std::error_code ec;
        fs::create_directories(fs::path(idx_cache_file).parent_path(), ec);
        const std::string tmp_idx = idx_cache_file + ".tmp." + std::to_string(getpid());
        std::ofstream cout_idx(tmp_idx, std::ios::trunc);
        if (cout_idx.is_open()) {
            cout_idx << "LIV1\t" << roots_sig << '\n';
            for (const auto& [stem, entry] : icon_paths_) {
                if (stem.find('\t') != std::string::npos || stem.find('\n') != std::string::npos ||
                    entry.path.find('\t') != std::string::npos || entry.path.find('\n') != std::string::npos) {
                    continue;
                }
                cout_idx << stem << '\t' << entry.score << '\t' << entry.path << '\n';
            }
            cout_idx.close();
            fs::rename(tmp_idx, idx_cache_file, ec);
        }
    }

    const std::string cache_dir = icon_cache_dir_path();
    std::string batch;
    std::unordered_set<std::string> queued_dsts;

    for (const auto& app : apps_) {
        const std::string src = resolve_app_icon_source(app);
        if (src.empty()) continue;
        resolved_app_icons_[app.id] = src;

        if (needs_icon_raster_cache(src)) {
            const std::string dst = make_icon_cache_path(cache_dir, app.id, src);
            std::error_code ec;
            if (!fs::exists(dst, ec) && queued_dsts.insert(dst).second) {
                batch += src + "\t" + dst + "\t128\n";
            }
        }
    }

    if (!batch.empty()) {
        spawn_icon_raster_batch(cache_dir, batch);
    }
}

void AppRegistry::ensure_icons_cached(const std::vector<DesktopApp>& apps) {
    if (apps.empty()) return;
    const std::string cache_dir = icon_cache_dir_path();
    std::string batch;
    std::unordered_set<std::string> queued_dsts;
    std::error_code ec;

    for (const auto& app : apps) {
        if (app.id.empty()) continue;
        const std::string src = resolve_app_icon_source(app);
        const auto prev = resolved_app_icons_.find(app.id);
        const bool src_changed = (prev == resolved_app_icons_.end())
                                     ? !src.empty()
                                     : (prev->second != src);

        if (src_changed || app.id.front() == '/') {
            const std::string prefix = app.id + "#";
            for (auto it = icon_cache_.begin(); it != icon_cache_.end();) {
                if (it->first.rfind(prefix, 0) == 0) {
                    it = icon_cache_.erase(it);
                } else {
                    ++it;
                }
            }
        }

        if (src.empty()) {
            if (prev != resolved_app_icons_.end()) {
                resolved_app_icons_.erase(prev);
            }
            continue;
        }

        resolved_app_icons_[app.id] = src;
        if (needs_icon_raster_cache(src)) {
            const std::string dst = make_icon_cache_path(cache_dir, app.id, src);
            if (!fs::exists(dst, ec) && queued_dsts.insert(dst).second) {
                batch += src + "\t" + dst + "\t128\n";
            }
        }
    }

    if (!batch.empty()) {
        spawn_icon_raster_batch(cache_dir, batch);
    }
}

void AppRegistry::index_icon_directory(const std::string& dir, int theme_priority) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) return;
    const auto opts = fs::directory_options::skip_permission_denied |
                      fs::directory_options::follow_directory_symlink;
    for (auto it = fs::recursive_directory_iterator(dir, opts, ec);
         !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (it.depth() >= 6) {
            it.disable_recursion_pending();
        }
        if (!it->is_regular_file(ec)) continue;
        const fs::path& p = it->path();
        const std::string ext = to_lower(p.extension().string());
        if (ext != ".png" && ext != ".svg" && ext != ".xpm" && ext != ".ico") continue;

        const int score = score_icon_file(p, theme_priority);
        const std::string stem = p.stem().string();
        const std::string low_stem = to_lower(stem);
        const std::string path_str = p.string();

        auto it_exact = icon_paths_.find(stem);
        if (it_exact == icon_paths_.end() || score > it_exact->second.score) {
            icon_paths_[stem] = IndexedIcon{path_str, score};
        }
        auto it_low = icon_paths_lower_.find(low_stem);
        if (it_low == icon_paths_lower_.end() || score > it_low->second.score) {
            icon_paths_lower_[low_stem] = IndexedIcon{path_str, score};
        }
    }
}

std::string AppRegistry::lookup_indexed_icon(const std::string& raw_name) const {
    if (raw_name.empty()) return {};
    const std::string clean = strip_icon_ext(raw_name);
    auto it = icon_paths_.find(clean);
    if (it != icon_paths_.end()) return it->second.path;
    auto it_low = icon_paths_lower_.find(to_lower(clean));
    if (it_low != icon_paths_lower_.end()) return it_low->second.path;
    return {};
}

std::string AppRegistry::resolve_app_icon_source(const DesktopApp& app) const {
    std::error_code ec;
    const bool is_generic_exec_icon = (app.icon_name == "application-x-executable");
    if (!app.icon_name.empty() && !is_generic_exec_icon) {
        if (app.icon_name.rfind("asar://", 0) == 0 || app.icon_name.rfind("appimage://", 0) == 0) {
            return app.icon_name;
        }
        if (app.icon_name.front() == '/') {
            if (fs::exists(app.icon_name, ec) && fs::is_regular_file(app.icon_name, ec)) {
                return app.icon_name;
            }
        } else {
            const std::string hit = lookup_indexed_icon(app.icon_name);
            if (!hit.empty()) return hit;
        }
    }

    // Smart app-identity fallback (before risking a wrong stem match)
    if (!app.id.empty()) {
        const std::string id_stem = fs::path(app.id).stem().string();
        const std::string hit = lookup_indexed_icon(id_stem);
        if (!hit.empty()) return hit;
    }
    if (!app.wm_class.empty()) {
        const std::string hit = lookup_indexed_icon(app.wm_class);
        if (!hit.empty()) return hit;
    }

    // Inspect app binary directory (AppImages, Electron/custom bundles & app.asar resources)
    const std::string first_bin = extract_first_command_token(app.exec_cmd);
    const std::string exe_path = resolve_executable_path(first_bin);
    if (!exe_path.empty()) {
        const fs::path exe_p(exe_path);
        const std::string exe_ext = to_lower(exe_p.extension().string());
        if (exe_ext == ".appimage" && fs::exists(exe_p, ec) && fs::is_regular_file(exe_p, ec)) {
            return "appimage://" + exe_p.string();
        }
        const fs::path exe_dir = exe_p.parent_path();
        const std::string exe_stem = exe_p.stem().string();
        const std::array<fs::path, 11> cands = {{
            exe_dir / "resources" / "icon.png",
            exe_dir / "icon.png",
            exe_dir / "icon.svg",
            exe_dir / "resources" / "app" / "icon.png",
            exe_dir / "resources" / "app.asar.unpacked" / "icon.png",
            exe_dir / (exe_stem + ".png"),
            exe_dir / "resources" / (exe_stem + ".png"),
            exe_dir / "resources" / "app.asar.unpacked" / "icon.ico",
            exe_dir / "resources" / "icon.ico",
            exe_dir / "icon.ico",
            exe_dir / ".DirIcon",
        }};
        for (const fs::path& cand : cands) {
            if (fs::exists(cand, ec) && fs::is_regular_file(cand, ec)) {
                return cand.string();
            }
        }
        const fs::path asar_path = exe_dir / "resources" / "app.asar";
        if (fs::exists(asar_path, ec) && fs::is_regular_file(asar_path, ec)) {
            return "asar://" + asar_path.string();
        }
    }

    // Non-generic broken absolute Icon= stem fallback
    if (!app.icon_name.empty() && app.icon_name.front() == '/') {
        const std::string stem = fs::path(app.icon_name).stem().string();
        if (!is_generic_icon_stem(stem)) {
            const std::string hit = lookup_indexed_icon(stem);
            if (!hit.empty()) return hit;
        }
    }
    if (is_generic_exec_icon) {
        const std::string hit = lookup_indexed_icon("application-x-executable");
        if (!hit.empty()) return hit;
    }
    return {};
}

std::string AppRegistry::find_png_icon(const DesktopApp& app) const {
    std::string resolved;
    if (!app.id.empty()) {
        auto it = resolved_app_icons_.find(app.id);
        if (it != resolved_app_icons_.end()) resolved = it->second;
    }
    if (resolved.empty()) {
        resolved = resolve_app_icon_source(app);
    }
    if (resolved.empty()) return {};

    if (!needs_icon_raster_cache(resolved)) {
        return resolved;
    }

    const std::string cache_dir = icon_cache_dir_path();
    const std::string cached = make_icon_cache_path(cache_dir, app.id, resolved);
    std::error_code ec;
    if (fs::exists(cached, ec)) return cached;
    return {};
}

const RgbaIcon& AppRegistry::get_or_load_icon(const DesktopApp& app, int target_size) {
    static const RgbaIcon kEmptyIcon{};
    std::string id_key = !app.id.empty() ? app.id : app.icon_name;
    const std::string key = id_key + "#" + std::to_string(target_size);
    auto it = icon_cache_.find(key);
    if (it != icon_cache_.end()) return it->second;

    const std::string path = find_png_icon(app);
    if (path.empty()) {
        // Do not negatively cache icons that are still being rasterized asynchronously.
        std::string resolved;
        if (!app.id.empty()) {
            auto rit = resolved_app_icons_.find(app.id);
            if (rit != resolved_app_icons_.end()) resolved = rit->second;
        }
        if (resolved.empty()) resolved = resolve_app_icon_source(app);
        if (!resolved.empty() && needs_icon_raster_cache(resolved)) {
            return kEmptyIcon;
        }
    }
    RgbaIcon loaded = load_png_scaled(path, target_size);
    auto [ins_it, ok] = icon_cache_.emplace(key, std::move(loaded));
    (void)ok;
    return ins_it->second;
}

void AppRegistry::draw_app_icon(ImageBuffer& target, const DesktopApp& app, int x, int y, int size,
                                const FontRenderer& font_bold) {
    if (target.pixels.empty() || size <= 0) return;
    const RgbaIcon& icon = get_or_load_icon(app, size);
    if (!icon.pixels.empty() && icon.width == size && icon.height == size) {
        const int rx0 = std::max(0, x);
        const int ry0 = std::max(0, y);
        const int rx1 = std::min<int>(target.width, x + size);
        const int ry1 = std::min<int>(target.height, y + size);
        if (rx0 >= rx1 || ry0 >= ry1) return;

        for (int dy = ry0; dy < ry1; ++dy) {
            const uint32_t* srow = icon.pixels.data() + static_cast<size_t>(dy - y) * size - x;
            uint32_t* drow = target.pixels.data() + static_cast<size_t>(dy) * target.width;
            for (int dx = rx0; dx < rx1; ++dx) {
                const uint32_t argb = srow[dx];
                const uint32_t a = (argb >> 24) & 0xFF;
                if (a == 0) continue;
                if (a == 255) {
                    drow[dx] = argb & 0x00FFFFFF;
                    continue;
                }
                const uint32_t inv = 255u - a;
                const uint32_t dst = drow[dx];
                const uint32_t r = (((argb >> 16) & 0xFF) * a + ((dst >> 16) & 0xFF) * inv + 128u) >> 8;
                const uint32_t g = (((argb >> 8) & 0xFF) * a + ((dst >> 8) & 0xFF) * inv + 128u) >> 8;
                const uint32_t b = ((argb & 0xFF) * a + (dst & 0xFF) * inv + 128u) >> 8;
                drow[dx] = (r << 16) | (g << 8) | b;
            }
        }
        return;
    }

    // Fallback: sleek colored monogram badge for SVG-only or missing icons
    static constexpr std::array<uint32_t, 6> kPalette = {
        0x2563eb, 0x0891b2, 0x059669, 0x7c3aed, 0xd97706, 0xdb2777
    };
    const uint32_t badge_col = kPalette[std::hash<std::string>{}(app.name) % kPalette.size()];
    fill_rounded_rect_aa(target, static_cast<float>(x), static_cast<float>(y),
                         static_cast<float>(size), static_cast<float>(size),
                         std::max(5.0f, size * 0.2f), badge_col, 0.92f);

    const int font_px = std::max(10, size * 2 / 5);
    std::string letter(1, app.name.empty()
                              ? '?'
                              : static_cast<char>(std::toupper(static_cast<unsigned char>(app.name[0]))));
    const int lw = font_bold.measure_text(letter, font_px);
    font_bold.draw_text(target, x + (size - lw) / 2, y + size / 2 + font_px / 3, letter, font_px, 0xffffff);
}

void AppRegistry::launch_app(const DesktopApp& app) {
    std::string cmd = app.exec_cmd;
    const char* disp = std::getenv("DISPLAY");
    const std::string display_str = (disp && *disp) ? disp : ":0";

    // Ensure Flatpak apps inherit DISPLAY and X11 backend flags cleanly inside sandbox
    const size_t fp_pos = cmd.find("flatpak run");
    if (fp_pos != std::string::npos) {
        const size_t insert_at = fp_pos + 11;
        std::string extra =
            " --env=DISPLAY=" + display_str +
            " --env=GDK_BACKEND=x11 --env=QT_QPA_PLATFORM=xcb"
            " --env=SDL_VIDEODRIVER=x11 --env=SDL_VIDEO_DRIVER=x11"
            " --env=SDL_MOUSE_FOCUS_CLICKTHROUGH=1 --env=XMODIFIERS=@im=none"
            " --env=ELECTRON_OZONE_PLATFORM_HINT=x11"
            " --env=NO_AT_BRIDGE=0 --env=GTK_A11Y=atspi"
            " --env=QT_ACCESSIBILITY=1 --env=ACCESSIBILITY_ENABLED=1"
            " --env=XDG_CURRENT_DESKTOP=LunarDE"
            " --unset-env=WAYLAND_DISPLAY --unset-env=GTK_MODULES"
            " --unset-env=GTK3_MODULES"
            " --unset-env=GIO_USE_VFS";
        if (const char* xct = std::getenv("XCURSOR_THEME"); xct && *xct) {
            bool safe_theme = true;
            for (const char* p = xct; *p; ++p) {
                const unsigned char ch = static_cast<unsigned char>(*p);
                if (!(std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.')) {
                    safe_theme = false;
                    break;
                }
            }
            if (safe_theme) {
                extra += " --env=XCURSOR_THEME=" + std::string(xct);
            }
        }
        if (const char* xcs = std::getenv("XCURSOR_SIZE"); xcs && *xcs) {
            bool digits = true;
            for (const char* p = xcs; *p; ++p) {
                if (!std::isdigit(static_cast<unsigned char>(*p))) { digits = false; break; }
            }
            if (digits) {
                extra += " --env=XCURSOR_SIZE=" + std::string(xcs);
            }
        }
        if (has_nvidia_gpu() && cmd.find("WEBKIT_DISABLE_DMABUF_RENDERER") == std::string::npos) {
            extra += " --env=WEBKIT_DISABLE_DMABUF_RENDERER=1";
        }
        cmd.insert(insert_at, extra);
    }

    // Inside Xephyr, isolate Chromium-based browser single-instance socket so windows open in :2
    if (const char* xephyr_env = std::getenv("LUNAR_XEPHYR"); xephyr_env && *xephyr_env == '1') {
        const std::string low = to_lower(cmd);
        if (low.find("brave-browser") != std::string::npos ||
            low.find("google-chrome") != std::string::npos ||
            low.find("chromium") != std::string::npos) {
            cmd += " --user-data-dir=/tmp/lunar-xephyr-browser --no-first-run --new-window";
        }
    }

    // GNOME Settings (gnome-control-center) refuses to start unless XDG_CURRENT_DESKTOP is GNOME
    if (cmd.find("gnome-control-center") != std::string::npos ||
        app.id == "org.gnome.Settings.desktop" ||
        app.id == "gnome-control-center.desktop") {
        cmd = "env XDG_CURRENT_DESKTOP=GNOME " + cmd;
    }

    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        const int devnull_fd = open("/dev/null", O_RDONLY);
        if (devnull_fd >= 0) {
            dup2(devnull_fd, STDIN_FILENO);
            if (devnull_fd > STDERR_FILENO) close(devnull_fd);
        }
        const std::string log_path = "/tmp/lunar-apps-" + std::to_string(getuid()) + ".log";
        const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log_fd >= 0) {
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            if (log_fd > STDERR_FILENO) close(log_fd);
        }
        dprintf(STDERR_FILENO, "[lunar-launch] %s (%s): %s\n",
                app.name.c_str(), app.id.c_str(), cmd.c_str());
        prepare_x11_app_env();
        if (cmd.find("gnome-control-center") != std::string::npos) {
            setenv("XDG_CURRENT_DESKTOP", "GNOME", 1);
        }
        if (!app.working_dir.empty()) {
            if (chdir(app.working_dir.c_str()) != 0) {
                // ignore if directory missing
            }
        } else if (const char* home = std::getenv("HOME"); home && *home) {
            if (chdir(home) != 0) {
                // ignore if directory missing
            }
        }
        close_inherited_fds_fast();
        if (app.terminal) {
            const std::string term_bin = resolve_lunar_terminal_bin();
            const char* argv[] = {term_bin.c_str(), "-e", "sh", "-c", cmd.c_str(), nullptr};
            execvp(argv[0], const_cast<char* const*>(argv));
            const char* fb[] = {"x-terminal-emulator", "-e", "sh", "-c", cmd.c_str(), nullptr};
            execvp(fb[0], const_cast<char* const*>(fb));
        } else {
            if (!has_shell_metacharacters(cmd)) {
                auto tokens = parse_simple_argv(cmd);
                if (!tokens.empty()) {
                    std::vector<char*> argv;
                    argv.reserve(tokens.size() + 1);
                    for (auto& tok : tokens) {
                        argv.push_back(tok.data());
                    }
                    argv.push_back(nullptr);
                    execvp(argv[0], argv.data());
                }
            }
            const char* argv[] = {"/bin/sh", "-c", cmd.c_str(), nullptr};
            execvp(argv[0], const_cast<char* const*>(argv));
        }
        _exit(127);
    }
}

std::string desktop_icons_config_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    std::string base;
    if (xdg && *xdg) {
        base = xdg;
    } else if (home && *home) {
        base = std::string(home) + "/.config";
    } else {
        return "/tmp/lunar-de-desktop-icons";
    }
    return base + "/lunar-de/desktop_icons";
}

std::vector<DesktopApp> load_desktop_icons(const AppRegistry& registry) {
    const std::string path = desktop_icons_config_path();
    std::vector<DesktopApp> result;

    if (!std::filesystem::exists(path)) {
        // Seed useful defaults on first run
        const char* default_queries[] = {"terminal", "files", "antigravity"};
        for (const char* q : default_queries) {
            for (const auto& app : registry.apps()) {
                if (to_lower(app.name).find(q) != std::string::npos) {
                    if (!is_on_desktop(result, app.id)) {
                        result.push_back(app);
                    }
                    break;
                }
            }
        }
        save_desktop_icons(result);
        return result;
    }

    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.empty()) continue;
        bool matched = false;
        for (const auto& app : registry.apps()) {
            if (app.id == line || app.name == line) {
                if (!is_on_desktop(result, app.id)) {
                    result.push_back(app);
                }
                matched = true;
                break;
            }
        }
        if (!matched && line.front() == '/') {
            DesktopApp direct_app;
            if (build_direct_executable_app(line, registry, direct_app) &&
                !is_on_desktop(result, direct_app.id)) {
                result.push_back(std::move(direct_app));
            }
        }
    }
    return result;
}

void save_desktop_icons(const std::vector<DesktopApp>& icons) {
    const std::string path = desktop_icons_config_path();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) return;
    for (const auto& app : icons) {
        out << (!app.id.empty() ? app.id : app.name) << '\n';
    }
}

bool is_on_desktop(const std::vector<DesktopApp>& icons, const std::string& app_id) {
    for (const auto& ic : icons) {
        if (ic.id == app_id) return true;
    }
    return false;
}

bool toggle_desktop_icon(const AppRegistry& registry, const DesktopApp& app) {
    std::vector<DesktopApp> icons = load_desktop_icons(registry);
    for (auto it = icons.begin(); it != icons.end(); ++it) {
        if (it->id == app.id) {
            icons.erase(it);
            save_desktop_icons(icons);
            return false;
        }
    }
    icons.push_back(app);
    save_desktop_icons(icons);
    return true;
}

std::string resolve_desktop_dir() {
    const char* xdg_cfg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    std::string cfg_base = (xdg_cfg && *xdg_cfg)
                               ? std::string(xdg_cfg)
                               : ((home && *home) ? (std::string(home) + "/.config") : std::string{});
    const std::string fallback = (home && *home) ? (std::string(home) + "/Desktop") : std::string{};

    if (!cfg_base.empty()) {
        std::ifstream in(cfg_base + "/user-dirs.dirs");
        std::string line;
        while (std::getline(in, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#') continue;
            constexpr const char* kPrefix = "XDG_DESKTOP_DIR=";
            if (line.rfind(kPrefix, 0) != 0) continue;
            std::string val = trim(line.substr(std::char_traits<char>::length(kPrefix)));
            if (val.size() >= 2 &&
                ((val.front() == '"' && val.back() == '"') ||
                 (val.front() == '\'' && val.back() == '\''))) {
                val = val.substr(1, val.size() - 2);
            }
            if (val.rfind("$HOME", 0) == 0 && home && *home) {
                val = std::string(home) + val.substr(5);
            } else if (val.rfind("${HOME}", 0) == 0 && home && *home) {
                val = std::string(home) + val.substr(7);
            }
            if (!val.empty()) {
                std::error_code ec;
                if (fs::exists(val, ec) && fs::is_directory(val, ec)) {
                    return val;
                }
                if (!fallback.empty() && val == fallback) return val;
            }
        }
    }
    return fallback;
}

std::string desktop_positions_config_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    std::string base;
    if (xdg && *xdg) {
        base = xdg;
    } else if (home && *home) {
        base = std::string(home) + "/.config";
    } else {
        return "/tmp/lunar-de-desktop-positions";
    }
    return base + "/lunar-de/desktop_positions";
}

std::unordered_map<std::string, std::pair<int, int>> load_desktop_positions() {
    std::unordered_map<std::string, std::pair<int, int>> pos;
    std::ifstream in(desktop_positions_config_path());
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        const std::string coord = trim(line.substr(0, eq));
        const std::string key = trim(line.substr(eq + 1));
        if (key.empty()) continue;
        const size_t comma = coord.find(',');
        if (comma == std::string::npos) continue;
        try {
            const int col = std::stoi(coord.substr(0, comma));
            const int row = std::stoi(coord.substr(comma + 1));
            if (col >= 0 && row >= 0 && col < 128 && row < 128) {
                pos[key] = {col, row};
            }
        } catch (...) {
            // Ignore malformed lines
        }
    }
    return pos;
}

void save_desktop_positions(const std::vector<DesktopItem>& items) {
    const std::string path = desktop_positions_config_path();
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmp_path = path + ".tmp." + std::to_string(getpid());
    {
        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out.is_open()) return;
        for (const auto& item : items) {
            if (item.key.empty() || item.grid_col < 0 || item.grid_row < 0) continue;
            out << item.grid_col << ',' << item.grid_row << '=' << item.key << '\n';
        }
        out.flush();
        if (out.fail()) {
            out.close();
            fs::remove(tmp_path, ec);
            return;
        }
    }
    fs::rename(tmp_path, path, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
    }
}

std::vector<DesktopItem> load_desktop_items(const AppRegistry& registry) {
    std::vector<DesktopItem> items;
    const auto saved_pos = load_desktop_positions();

    const std::vector<DesktopApp> pinned = load_desktop_icons(registry);
    for (const auto& app : pinned) {
        DesktopItem it;
        it.key = "app:" + (!app.id.empty() ? app.id : app.name);
        it.kind = DesktopItemKind::PinnedApp;
        it.name = app.name;
        it.app = app;
        if (auto pit = saved_pos.find(it.key); pit != saved_pos.end()) {
            it.grid_col = pit->second.first;
            it.grid_row = pit->second.second;
        }
        items.push_back(std::move(it));
    }

    const std::string ddir = resolve_desktop_dir();
    if (!ddir.empty()) {
        std::error_code ec;
        if (fs::exists(ddir, ec) && fs::is_directory(ddir, ec)) {
            std::vector<DesktopItem> fs_items;
            for (const auto& entry : fs::directory_iterator(ddir, ec)) {
                const std::string fname = entry.path().filename().string();
                if (fname.empty() || fname.front() == '.') continue;

                DesktopItem it;
                it.key = "fs:" + fname;
                it.path = entry.path().string();

                std::error_code stat_ec;
                if (entry.is_directory(stat_ec)) {
                    it.kind = DesktopItemKind::Folder;
                    it.name = fname;
                } else if (to_lower(entry.path().extension().string()) == ".desktop") {
                    DesktopApp parsed;
                    if (parse_desktop_file(entry.path(), parsed)) {
                        it.kind = DesktopItemKind::DesktopEntry;
                        it.name = parsed.name;
                        it.app = std::move(parsed);
                        // Reuse icon_name / id from registry if available
                        for (const auto& reg_app : registry.apps()) {
                            if (reg_app.id == it.app.id) {
                                if (it.app.icon_name.empty()) it.app.icon_name = reg_app.icon_name;
                                break;
                            }
                        }
                    } else {
                        it.kind = DesktopItemKind::File;
                        it.name = fname;
                    }
                } else {
                    it.kind = DesktopItemKind::File;
                    it.name = fname;
                }

                if (auto pit = saved_pos.find(it.key); pit != saved_pos.end()) {
                    it.grid_col = pit->second.first;
                    it.grid_row = pit->second.second;
                }
                fs_items.push_back(std::move(it));
            }

            std::sort(fs_items.begin(), fs_items.end(),
                      [](const DesktopItem& a, const DesktopItem& b) {
                          const bool a_dir = (a.kind == DesktopItemKind::Folder);
                          const bool b_dir = (b.kind == DesktopItemKind::Folder);
                          if (a_dir != b_dir) return a_dir > b_dir;
                          return to_lower(a.name) < to_lower(b.name);
                      });
            for (auto& fi : fs_items) {
                items.push_back(std::move(fi));
            }
        }
    }
    return items;
}

void open_desktop_item(const DesktopItem& item) {
    if (item.kind == DesktopItemKind::PinnedApp || item.kind == DesktopItemKind::DesktopEntry) {
        AppRegistry::launch_app(item.app);
        return;
    }
    if (item.path.empty()) return;

    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGPIPE, SIG_DFL);
        setsid();
        const int devnull_fd = open("/dev/null", O_RDONLY);
        if (devnull_fd >= 0) {
            dup2(devnull_fd, STDIN_FILENO);
            if (devnull_fd > STDERR_FILENO) close(devnull_fd);
        }
        const std::string log_path = "/tmp/lunar-apps-" + std::to_string(getuid()) + ".log";
        const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log_fd >= 0) {
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            if (log_fd > STDERR_FILENO) close(log_fd);
        }
        prepare_x11_app_env();
        close_inherited_fds_fast();
        const char* argv[] = {"xdg-open", item.path.c_str(), nullptr};
        execvp(argv[0], const_cast<char* const*>(argv));
        if (item.kind == DesktopItemKind::Folder) {
            const char* nargv[] = {"nautilus", item.path.c_str(), nullptr};
            execvp(nargv[0], const_cast<char* const*>(nargv));
        }
        _exit(127);
    }
}

bool is_pin_eligible_executable_file(const std::string& path) {
    if (path.empty()) return false;
    std::error_code ec;
    const fs::path p(path);
    if (!fs::exists(p, ec) || !fs::is_regular_file(p, ec)) return false;

    const std::string fname_low = to_lower(p.filename().string());
    if (fname_low.find(".so.") != std::string::npos) return false;

    const std::string ext = to_lower(p.extension().string());
    static constexpr std::array<const char*, 45> kNonExecExts = {
        ".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".svg", ".ico",
        ".mp4", ".mkv", ".webm", ".avi", ".mov", ".mp3", ".wav", ".flac", ".ogg",
        ".pdf", ".txt", ".md", ".json", ".yaml", ".yml", ".toml", ".ini", ".cfg",
        ".conf", ".xml", ".html", ".htm", ".css", ".csv",
        ".zip", ".tar", ".gz", ".xz", ".zst", ".bz2", ".7z", ".rar",
        ".iso", ".deb", ".rpm", ".apk", ".ttf"
    };
    for (const char* nex : kNonExecExts) {
        if (ext == nex) return false;
    }
    static constexpr std::array<const char*, 10> kMoreNonExec = {
        ".otf", ".woff", ".woff2", ".so", ".a", ".o", ".c", ".cpp", ".h", ".hpp"
    };
    for (const char* nex : kMoreNonExec) {
        if (ext == nex) return false;
    }
    if (ext == ".pyc" || ext == ".log" || ext == ".lock") return false;

    if (ext == ".appimage" || ext == ".desktop" || ext == ".run" ||
        ext == ".bin" || ext == ".x86_64" || ext == ".x86") {
        return true;
    }
    return ::access(path.c_str(), X_OK) == 0;
}

bool build_direct_executable_app(const std::string& raw_path, const AppRegistry& registry, DesktopApp& out) {
    if (raw_path.empty()) return false;
    const fs::path p = fs::path(raw_path).lexically_normal();
    const std::string abs_path = p.string();
    if (abs_path.empty() || abs_path.front() != '/') return false;

    std::error_code ec;
    const std::string ext = to_lower(p.extension().string());
    if (ext == ".desktop") {
        if (fs::exists(p, ec) && parse_desktop_file(p, out)) {
            out.id = abs_path;
            return true;
        }
        out = DesktopApp{};
        out.id = abs_path;
        out.name = p.stem().string().empty() ? p.filename().string() : p.stem().string();
        out.exec_cmd = shell_quote_exec_path(abs_path);
        out.working_dir = p.parent_path().string();
        out.icon_name = "application-x-desktop";
        out.category = "Other";
        return true;
    }

    out = DesktopApp{};
    out.id = abs_path;
    std::string wm_hint;
    out.name = clean_executable_display_name(p.filename().string(), wm_hint);
    out.wm_class = wm_hint;
    out.exec_cmd = shell_quote_exec_path(abs_path);
    out.working_dir = p.parent_path().string();
    out.category = "Other";

    const std::string pin_cache_dir = pin_icon_cache_dir_path();
    const std::string key_hash = fnv1a_64_hex(abs_path);

    // Optional cached metadata extracted passively from AppImage/sibling .desktop
    {
        std::ifstream min(pin_cache_dir + "/" + key_hash + ".meta");
        std::string mline;
        while (std::getline(min, mline)) {
            const size_t eq = mline.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = trim(mline.substr(0, eq));
            const std::string v = trim(mline.substr(eq + 1));
            if (k == "name" && !v.empty()) {
                out.name = v;
            } else if (k == "wm_class" && !v.empty()) {
                out.wm_class = v;
            } else if (k == "terminal") {
                const std::string vl = to_lower(v);
                out.terminal = (vl == "1" || vl == "true");
            }
        }
    }

    // Icon resolution: (1) cached extracted PNG, (2) sibling icons, (3) theme lookup
    const std::string cached_png = pin_cache_dir + "/" + key_hash + ".png";
    if (fs::exists(cached_png, ec) && fs::is_regular_file(cached_png, ec)) {
        out.icon_name = cached_png;
        return true;
    }

    const fs::path parent_dir = p.parent_path();
    const std::string raw_stem = p.stem().string();
    const std::string ext_low = to_lower(p.extension().string());
    if (ext_low == ".appimage") {
        out.icon_name = "appimage://" + abs_path;
        return true;
    }
    if (!parent_dir.empty() && fs::exists(parent_dir, ec) && fs::is_directory(parent_dir, ec)) {
        const std::array<fs::path, 11> sib_cands = {{
            parent_dir / (raw_stem + ".png"),
            !wm_hint.empty() ? (parent_dir / (wm_hint + ".png")) : fs::path{},
            parent_dir / "icon.png",
            parent_dir / "resources" / "icon.png",
            parent_dir / "resources" / "app" / "icon.png",
            parent_dir / "resources" / "app.asar.unpacked" / "icon.png",
            parent_dir / ".DirIcon",
            parent_dir / (raw_stem + ".svg"),
            parent_dir / "icon.svg",
            parent_dir / "resources" / "app.asar.unpacked" / "icon.ico",
            parent_dir / "icon.ico",
        }};
        for (const fs::path& cand : sib_cands) {
            if (!cand.empty() && fs::exists(cand, ec) && fs::is_regular_file(cand, ec)) {
                out.icon_name = cand.string();
                return true;
            }
        }
        const fs::path asar_path = parent_dir / "resources" / "app.asar";
        if (fs::exists(asar_path, ec) && fs::is_regular_file(asar_path, ec)) {
            out.icon_name = "asar://" + asar_path.string();
            return true;
        }
    }

    if (!out.wm_class.empty()) {
        const std::string hit = registry.lookup_indexed_icon(out.wm_class);
        if (!hit.empty()) {
            out.icon_name = hit;
            return true;
        }
    }
    if (!raw_stem.empty()) {
        const std::string hit = registry.lookup_indexed_icon(raw_stem);
        if (!hit.empty()) {
            out.icon_name = hit;
            return true;
        }
    }
    out.icon_name = "application-x-executable";
    return true;
}

std::string taskbar_pins_config_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    std::string base;
    if (xdg && *xdg) {
        base = xdg;
    } else if (home && *home) {
        base = std::string(home) + "/.config";
    } else {
        return "/tmp/lunar-de-taskbar-pins";
    }
    return base + "/lunar-de/taskbar_pins";
}

std::vector<DesktopApp> load_taskbar_pins(const AppRegistry& registry) {
    const std::string path = taskbar_pins_config_path();
    std::vector<DesktopApp> result;

    if (!std::filesystem::exists(path)) {
        const char* default_queries[] = {"files", "brave", "terminal"};
        for (const char* q : default_queries) {
            for (const auto& app : registry.apps()) {
                if (to_lower(app.name).find(q) != std::string::npos) {
                    if (!is_on_desktop(result, app.id)) {
                        result.push_back(app);
                    }
                    break;
                }
            }
        }
        save_taskbar_pins(result);
        return result;
    }

    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.empty()) continue;
        bool matched = false;
        for (const auto& app : registry.apps()) {
            if (app.id == line || app.name == line) {
                if (!is_on_desktop(result, app.id)) {
                    result.push_back(app);
                }
                matched = true;
                break;
            }
        }
        if (!matched && line.front() == '/') {
            DesktopApp direct_app;
            if (build_direct_executable_app(line, registry, direct_app) &&
                !is_on_desktop(result, direct_app.id)) {
                result.push_back(std::move(direct_app));
            }
        }
    }
    return result;
}

void save_taskbar_pins(const std::vector<DesktopApp>& pins) {
    const std::string path = taskbar_pins_config_path();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) return;
    for (const auto& app : pins) {
        out << (!app.id.empty() ? app.id : app.name) << '\n';
    }
}

bool toggle_taskbar_pin(const AppRegistry& registry, const DesktopApp& app) {
    std::vector<DesktopApp> pins = load_taskbar_pins(registry);
    for (auto it = pins.begin(); it != pins.end(); ++it) {
        if (it->id == app.id) {
            pins.erase(it);
            save_taskbar_pins(pins);
            return false;
        }
    }
    pins.push_back(app);
    save_taskbar_pins(pins);
    return true;
}

} // namespace lunar
