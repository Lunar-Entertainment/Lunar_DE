#pragma once

#include <xcb/xcb.h>

#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/desktop_apps.hpp"

namespace lunar {

enum class BgAppState {
    Background,
    Minimized,
    OtherWorkspace,
    Active,
};

struct WindowPidInfo {
    xcb_window_t window = XCB_WINDOW_NONE;
    pid_t pid = 0;
    uint32_t desktop = 0;
    bool minimized = false;
    std::string title;
};

struct BgAppEntry {
    std::string key;
    std::string name;
    BgAppState state = BgAppState::Background;
    uint32_t rss_mb = 0;
    int proc_count = 0;
    pid_t leader_pid = 0;
    std::vector<pid_t> pids;
    xcb_window_t window = XCB_WINDOW_NONE;
    uint32_t desktop = 0;
    int app_index = -1;
    bool is_live_wallpaper = false;
};

namespace bg_detail {

inline std::string lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

inline std::string base_name(const std::string& p) {
    const size_t sl = p.find_last_of('/');
    std::string b = (sl == std::string::npos) ? p : p.substr(sl + 1);
    while (!b.empty() && (b.front() == '"' || b.front() == '\'')) b.erase(b.begin());
    while (!b.empty() && (b.back() == '"' || b.back() == '\'')) b.pop_back();
    return b;
}

inline std::vector<std::string> split_ws_quoted(const std::string& cmd) {
    std::vector<std::string> out;
    std::string cur;
    char q = 0;
    for (char c : cmd) {
        if (q != 0) {
            if (c == q) q = 0;
            else cur.push_back(c);
        } else if (c == '"' || c == '\'') {
            q = c;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            if (!cur.empty()) {
                out.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

inline std::string extract_exec_bin(const std::string& exec_cmd, std::string& out_flatpak) {
    out_flatpak.clear();
    const auto toks = split_ws_quoted(exec_cmd);
    bool next_flatpak_id = false;
    for (size_t i = 0; i < toks.size(); ++i) {
        const std::string& t = toks[i];
        if (t.empty() || t[0] == '%') continue;
        const std::string b = base_name(t);
        if (next_flatpak_id) {
            if (!b.empty() && b[0] != '-') {
                out_flatpak = b;
                return b;
            }
            continue;
        }
        if (b == "env" || b.find('=') != std::string::npos) continue;
        if (b == "flatpak") {
            if (i + 1 < toks.size() && toks[i + 1] == "run") {
                next_flatpak_id = true;
                ++i;
            }
            continue;
        }
        if ((b == "python3" || b == "python" || b == "sh" || b == "bash" || b == "node") &&
            i + 1 < toks.size() && toks[i + 1][0] != '-') {
            const std::string sub = base_name(toks[i + 1]);
            if (!sub.empty()) return sub;
        }
        return b;
    }
    return {};
}

inline std::string first_ws_token(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = start;
    while (end < s.size() && !std::isspace(static_cast<unsigned char>(s[end]))) ++end;
    return s.substr(start, end - start);
}

inline std::string normalize_display(std::string d) {
    while (!d.empty() && (d.back() == '\0' || std::isspace(static_cast<unsigned char>(d.back())))) {
        d.pop_back();
    }
    if (d.empty()) return {};
    if (d.rfind("unix:", 0) == 0) {
        d.erase(0, 4); // "unix:0" -> ":0"
    }
    const size_t colon = d.rfind(':');
    if (colon != std::string::npos) {
        const size_t dot = d.find('.', colon + 1);
        if (dot != std::string::npos) {
            bool digits_only = (dot + 1 < d.size());
            for (size_t i = dot + 1; i < d.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(d[i]))) {
                    digits_only = false;
                    break;
                }
            }
            if (digits_only) d.erase(dot);
        }
    }
    return d;
}

inline std::string read_proc_display(const std::string& pdir) {
    const int fd = open((pdir + "/environ").c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    std::string buf;
    char tmp[4096];
    ssize_t n = 0;
    while ((n = read(fd, tmp, sizeof(tmp))) > 0) {
        buf.append(tmp, static_cast<size_t>(n));
        if (buf.size() >= 262144) break;
    }
    close(fd);
    size_t pos = 0;
    while (pos < buf.size()) {
        size_t nul = buf.find('\0', pos);
        if (nul == std::string::npos) nul = buf.size();
        const size_t len = nul - pos;
        if (len > 8 && buf.compare(pos, 8, "DISPLAY=") == 0) {
            return normalize_display(buf.substr(pos + 8, len - 8));
        }
        pos = nul + 1;
    }
    return {};
}

inline std::string clean_argv0_base(const std::string& raw_argv0) {
    if (raw_argv0.empty()) return {};
    std::string pre = raw_argv0;
    // Strip Chromium/Electron appended flags like "app.asar --type=renderer ..."
    const size_t flag_pos = pre.find(" --");
    if (flag_pos != std::string::npos) {
        pre.erase(flag_pos);
    }
    while (!pre.empty() && std::isspace(static_cast<unsigned char>(pre.back()))) {
        pre.pop_back();
    }
    if (pre.empty()) return {};
    if (pre.find(' ') != std::string::npos && pre[0] != '/') {
        pre = first_ws_token(pre);
    } else if (pre.find(' ') != std::string::npos && access(pre.c_str(), F_OK) != 0) {
        pre = first_ws_token(pre);
    }
    return base_name(pre);
}

inline bool is_rewritten_argv0_token(const std::string& raw_argv0, const std::string& lc) {
    if (lc.empty() || lc[0] == '-') return true;
    if (lc.find('=') != std::string::npos || lc.find(':') != std::string::npos ||
        lc.find(',') != std::string::npos || lc.find('(') != std::string::npos ||
        lc.find('[') != std::string::npos) {
        return true;
    }
    if (lc.size() >= 3 && lc.compare(lc.size() - 3, 3, ".so") == 0) return true;
    if (lc.find(".so.") != std::string::npos) return true;
    if (lc.size() >= 5 && lc.compare(lc.size() - 5, 5, ".asar") == 0) return true;
    if (raw_argv0.find(" --type=") != std::string::npos ||
        raw_argv0.find(" --utility-sub-type=") != std::string::npos ||
        raw_argv0.find(" --enable-libopenh264") != std::string::npos) {
        return true;
    }
    return false;
}

inline std::vector<std::string> read_proc_cmdline(const std::string& pdir) {
    std::vector<std::string> out;
    std::ifstream in(pdir + "/cmdline", std::ios::binary);
    if (!in.is_open()) return out;
    std::string buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t start = 0;
    while (start < buf.size()) {
        size_t nul = buf.find('\0', start);
        if (nul == std::string::npos) nul = buf.size();
        if (nul > start) out.push_back(buf.substr(start, nul - start));
        start = nul + 1;
    }
    return out;
}

inline bool read_proc_stat(const std::string& pdir, std::string& out_comm, pid_t& out_ppid) {
    std::ifstream in(pdir + "/stat");
    if (!in.is_open()) return false;
    std::string line;
    if (!std::getline(in, line)) return false;
    const size_t lp = line.find('(');
    const size_t rp = line.rfind(')');
    if (lp == std::string::npos || rp == std::string::npos || rp <= lp) return false;
    out_comm = line.substr(lp + 1, rp - lp - 1);
    std::istringstream iss(line.substr(rp + 1));
    char st_ch = 0;
    long ppid_v = 0;
    if (!(iss >> st_ch >> ppid_v)) return false;
    out_ppid = static_cast<pid_t>(ppid_v);
    return true;
}

inline uint64_t read_proc_rss_kb(const std::string& pdir) {
    std::ifstream in(pdir + "/statm");
    uint64_t size_p = 0;
    uint64_t res_p = 0;
    if (in.is_open() && (in >> size_p >> res_p)) {
        const long pg = sysconf(_SC_PAGESIZE);
        const uint64_t psz = pg > 0 ? static_cast<uint64_t>(pg) : 4096ULL;
        return (res_p * psz) / 1024ULL;
    }
    return 0;
}

inline std::string read_proc_exe_base(const std::string& pdir) {
    char buf[4096]{};
    const ssize_t n = readlink((pdir + "/exe").c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    buf[n] = '\0';
    std::string p(buf);
    const std::string del = " (deleted)";
    if (p.size() > del.size() && p.compare(p.size() - del.size(), del.size(), del) == 0) {
        p.erase(p.size() - del.size());
    }
    return base_name(p);
}

inline bool is_ignored_daemon(const std::string& lc) {
    if (lc.empty()) return true;
    static const std::unordered_set<std::string> kExact = {
        "systemd", "dbus-daemon", "dbus-broker", "dbus-broker-launch", "dbus-launch",
        "pipewire", "pipewire-pulse", "pipewire-media-session", "wireplumber", "pulseaudio",
        "picom", "xorg", "xephyr", "xwayland", "lunar-wm", "lunar-panel", "lunar-session",
        "lunar-capture", "lunar-desktop-action", "dconf-service", "gconfd-2", "ibus-daemon",
        "ssh-agent", "gpg-agent", "keyboxd", "dirmngr", "scdaemon", "fusermount", "fusermount3",
        "sh", "bash", "zsh", "dash", "fish", "ksh", "sleep", "cat", "timeout", "tail",
        "head", "awk", "gawk", "mawk", "sed", "grep", "egrep", "fgrep", "ps", "top", "htop",
        "bwrap", "flatpak-session-helper", "flatpak-portal", "flatpak-document-portal",
        "flatpak-permission-store", "xdg-dbus-proxy", "start-pulseaudio-x11",
        "xsettingsd", "gnome-session-binary", "kwalletd5", "kwalletd6", "sd-pam",
        "ffmpeg", "xprop", "xdotool", "xwininfo", "wmctrl",
        "chrome_crashpad_handler", "chrome_crashpad", "gamemoded", "inotifywait",
        "gdm-x-session", "gdm-wayland-session", "language_server", "uv", "adb",
        "android-cli", "gnome-terminal-server"
    };
    if (kExact.contains(lc)) return true;
    static constexpr const char* kPrefixes[] = {
        "(sd-", "gvfs", "xdg-", "at-spi", "gnome-keyring", "polkit",
        "ibus-", "fcitx", "evolution-", "goa-", "tracker-", "gsd-", "gnome-shell",
        "language_server", "chrome_crashpad"
    };
    for (const char* pfx : kPrefixes) {
        if (lc.rfind(pfx, 0) == 0) return true;
    }
    return false;
}

inline bool is_known_gui_or_tray_bin(const std::string& lc) {
    static const std::unordered_set<std::string> kKnown = {
        "discord", "vesktop", "webcord", "sober", "vinegar", "steam", "steamwebhelper",
        "spotify", "slack", "telegram-desktop", "signal-desktop", "obs", "vlc",
        "qbittorrent", "lutris", "heroic", "brave", "brave-browser", "chrome",
        "google-chrome", "chromium", "chromium-browser", "firefox", "code", "antigravity",
        "alacritty", "kitty", "wezterm", "gnome-terminal", "xfce4-terminal", "nautilus",
        "nemo", "thunar", "gimp", "blender", "prismlauncher"
    };
    return kKnown.contains(lc);
}

inline bool is_interpreter(const std::string& lc) {
    return lc == "python" || lc == "python3" || lc.rfind("python3.", 0) == 0 ||
           lc == "node" || lc == "nodejs" || lc == "java" || lc == "flatpak" ||
           lc == "bwrap" || lc == "gjs";
}

inline std::string strip_helper_suffix(const std::string& lc) {
    static constexpr const char* kSuf[] = {
        "-bin", ".bin", ".exe", "-app", "webhelper", "-helper"
    };
    std::string out = lc;
    for (const char* s : kSuf) {
        const std::string ss(s);
        if (out.size() > ss.size() + 2 && out.compare(out.size() - ss.size(), ss.size(), ss) == 0) {
            out.erase(out.size() - ss.size());
            break;
        }
    }
    return out;
}

inline std::string resolve_lunar_live_wallpaper_bin() {
    static constexpr const char* kCandidates[] = {
        "/home/lunar/Lunar_DE/scripts/lunar-live-wallpaper",
        "/usr/bin/lunar-live-wallpaper",
        "/usr/local/bin/lunar-live-wallpaper",
    };
    for (const char* p : kCandidates) {
        if (access(p, X_OK) == 0) return p;
    }
    return "lunar-live-wallpaper";
}

} // namespace bg_detail

inline std::vector<BgAppEntry> scan_background_apps(
    const AppRegistry& reg,
    const std::vector<WindowPidInfo>& open_windows,
    uint32_t current_desktop,
    const std::string& current_display = "") {
    const auto& apps = reg.apps();

    struct CachedAppMaps {
        const DesktopApp* data_ptr = nullptr;
        size_t count = 0;
        std::unordered_map<std::string, int> bin_to_app;
        std::unordered_map<std::string, int> flatpak_to_app;
        std::unordered_map<std::string, int> id_to_app;
    };
    static thread_local CachedAppMaps s_cache;
    if (s_cache.data_ptr != apps.data() || s_cache.count != apps.size()) {
        s_cache.data_ptr = apps.data();
        s_cache.count = apps.size();
        s_cache.bin_to_app.clear();
        s_cache.flatpak_to_app.clear();
        s_cache.id_to_app.clear();
        for (size_t i = 0; i < apps.size(); ++i) {
            std::string fp_id;
            const std::string bin = bg_detail::lower_ascii(bg_detail::extract_exec_bin(apps[i].exec_cmd, fp_id));
            if (!bin.empty() && !s_cache.bin_to_app.contains(bin)) {
                s_cache.bin_to_app[bin] = static_cast<int>(i);
                const std::string stripped = bg_detail::strip_helper_suffix(bin);
                if (!stripped.empty() && !s_cache.bin_to_app.contains(stripped)) {
                    s_cache.bin_to_app[stripped] = static_cast<int>(i);
                }
            }
            if (!fp_id.empty()) {
                s_cache.flatpak_to_app[bg_detail::lower_ascii(fp_id)] = static_cast<int>(i);
            }
            std::string stem = bg_detail::lower_ascii(apps[i].id);
            constexpr const char* kDsuf = ".desktop";
            if (stem.size() > 8 && stem.compare(stem.size() - 8, 8, kDsuf) == 0) {
                stem.erase(stem.size() - 8);
            }
            if (!stem.empty() && !s_cache.id_to_app.contains(stem)) {
                s_cache.id_to_app[stem] = static_cast<int>(i);
            }
            if (!apps[i].wm_class.empty()) {
                const std::string wc = bg_detail::lower_ascii(apps[i].wm_class);
                if (!s_cache.id_to_app.contains(wc)) s_cache.id_to_app[wc] = static_cast<int>(i);
            }
        }
    }
    const auto& bin_to_app = s_cache.bin_to_app;
    const auto& flatpak_to_app = s_cache.flatpak_to_app;
    const auto& id_to_app = s_cache.id_to_app;

    std::unordered_map<pid_t, std::vector<const WindowPidInfo*>> win_by_pid;
    for (const auto& w : open_windows) {
        if (w.pid > 0) win_by_pid[w.pid].push_back(&w);
    }

    struct RawProc {
        pid_t pid = 0;
        pid_t ppid = 0;
        uint64_t rss_kb = 0;
        std::string group_key;
        std::string display_name;
        int app_index = -1;
        bool is_live_wp = false;
        std::vector<const WindowPidInfo*> windows;
    };

    const char* disp_env = std::getenv("DISPLAY");
    std::string norm_cur_disp = bg_detail::normalize_display(
        !current_display.empty() ? current_display : (disp_env ? std::string(disp_env) : std::string(":0")));
    if (norm_cur_disp.empty()) norm_cur_disp = ":0";
    const char* xephyr_env = std::getenv("LUNAR_XEPHYR");
    const bool strict_display_isolation =
        (xephyr_env && *xephyr_env && std::string(xephyr_env) != "0") || (norm_cur_disp != ":0");

    const uid_t my_uid = getuid();
    const pid_t self_pid = getpid();

    struct ProcSnap {
        pid_t pid = 0;
        pid_t ppid = 0;
        std::string pdir;
        std::string comm;
    };
    std::vector<ProcSnap> proc_snaps;
    proc_snaps.reserve(128);
    std::unordered_map<pid_t, pid_t> ppid_map;
    std::unordered_map<pid_t, std::string> pdir_map;
    std::unordered_map<pid_t, std::string> raw_disp_map;

    DIR* proc_dir = opendir("/proc");
    if (!proc_dir) return {};

    while (const dirent* de = readdir(proc_dir)) {
        if (!de->d_name[0] || !std::isdigit(static_cast<unsigned char>(de->d_name[0]))) continue;
        bool all_digits = true;
        for (const char* p = de->d_name; *p; ++p) {
            if (!std::isdigit(static_cast<unsigned char>(*p))) {
                all_digits = false;
                break;
            }
        }
        if (!all_digits) continue;
        const pid_t pid = static_cast<pid_t>(std::strtol(de->d_name, nullptr, 10));
        if (pid <= 1) continue;

        const std::string pdir = std::string("/proc/") + de->d_name;
        struct stat st{};
        if (stat(pdir.c_str(), &st) != 0 || st.st_uid != my_uid) continue;

        std::string comm;
        pid_t ppid = 0;
        if (!bg_detail::read_proc_stat(pdir, comm, ppid)) continue;

        ppid_map[pid] = ppid;
        pdir_map[pid] = pdir;
        if (pid != self_pid) {
            proc_snaps.push_back(ProcSnap{pid, ppid, pdir, std::move(comm)});
        }
    }
    closedir(proc_dir);

    auto resolve_proc_display = [&](pid_t start_pid) -> std::string {
        pid_t cur = start_pid;
        for (int hop = 0; hop < 8 && cur > 1; ++hop) {
            auto it = raw_disp_map.find(cur);
            if (it == raw_disp_map.end()) {
                std::string d;
                if (auto dit = pdir_map.find(cur); dit != pdir_map.end()) {
                    d = bg_detail::read_proc_display(dit->second);
                }
                it = raw_disp_map.emplace(cur, std::move(d)).first;
            }
            if (!it->second.empty()) {
                return it->second;
            }
            auto pit = ppid_map.find(cur);
            if (pit == ppid_map.end() || pit->second == cur) break;
            cur = pit->second;
        }
        return {};
    };

    std::vector<RawProc> procs;
    for (const auto& ps : proc_snaps) {
        const pid_t pid = ps.pid;
        const pid_t ppid = ps.ppid;
        const std::string& pdir = ps.pdir;
        const std::string& comm = ps.comm;
        const std::string comm_lc = bg_detail::lower_ascii(comm);

        std::vector<const WindowPidInfo*> proc_wins;
        if (auto wit = win_by_pid.find(pid); wit != win_by_pid.end()) {
            proc_wins = wit->second;
        }
        const bool has_win = !proc_wins.empty();

        // Fast early reject before opening cmdline/exe/environ for known system daemons
        if (!has_win && bg_detail::is_ignored_daemon(comm_lc) && comm_lc != "sleep") {
            continue;
        }

        const auto cmdline = bg_detail::read_proc_cmdline(pdir);
        const std::string raw_argv0 = cmdline.empty() ? std::string{} : cmdline[0];
        std::string argv0_base = bg_detail::clean_argv0_base(raw_argv0);
        std::string argv0_lc = bg_detail::lower_ascii(argv0_base);

        if (!has_win && comm_lc == "sleep" && (argv0_lc.empty() || argv0_lc == "sleep")) {
            continue;
        }

        const std::string exe_base = bg_detail::read_proc_exe_base(pdir);
        const std::string exe_lc = bg_detail::lower_ascii(exe_base);

        // Discard Chromium/Electron rewritten argv[0] strings (random tokens, .so, .asar, flags)
        if (bg_detail::is_rewritten_argv0_token(raw_argv0, argv0_lc)) {
            argv0_base.clear();
            argv0_lc.clear();
        } else if (!argv0_lc.empty() && !exe_lc.empty() && argv0_lc != exe_lc &&
                   !bg_detail::is_interpreter(exe_lc) && !bg_detail::is_ignored_daemon(exe_lc) &&
                   !bin_to_app.contains(argv0_lc) && !id_to_app.contains(argv0_lc) &&
                   (exe_lc == comm_lc || bg_detail::is_known_gui_or_tray_bin(exe_lc) ||
                    bin_to_app.contains(exe_lc) || id_to_app.contains(exe_lc))) {
            argv0_base.clear();
            argv0_lc.clear();
        }

        // Prefer comm / valid argv[0] over exe_base so `exec -a my-app ...` resolves cleanly.
        const std::string primary_tok = !argv0_base.empty() ? argv0_base : (!comm.empty() ? comm : exe_base);
        const std::string primary_lc = bg_detail::lower_ascii(primary_tok);

        if (!has_win && bg_detail::is_ignored_daemon(primary_lc)) {
            continue;
        }
        if (!has_win && bg_detail::is_ignored_daemon(comm_lc) &&
            !bin_to_app.contains(primary_lc) && !id_to_app.contains(primary_lc) &&
            !bg_detail::is_known_gui_or_tray_bin(primary_lc)) {
            continue;
        }

        const std::string proc_disp = resolve_proc_display(pid);
        if (!has_win) {
            if (strict_display_isolation) {
                if (proc_disp != norm_cur_disp) continue;
            } else {
                if (!proc_disp.empty() && proc_disp != norm_cur_disp) continue;
            }
        }

        int matched_app = -1;
        bool is_live_wp = false;
        bool is_lunar_live = false;
        std::string custom_key;
        std::string custom_name;

        for (const auto& arg : cmdline) {
            const std::string b = bg_detail::clean_argv0_base(arg);
            const std::string bl = bg_detail::lower_ascii(b);
            if (bl == "lunar-live-wallpaper") {
                is_live_wp = true;
                custom_key = "special:lunar-live-wallpaper";
                custom_name = "Live Wallpaper";
                break;
            }
            if (bl == "lunar_live.py") {
                is_lunar_live = true;
                custom_key = "special:lunar-live";
                custom_name = "Gemini Live Voice";
                break;
            }
            if (bl == "lunar-settings") {
                custom_key = "special:lunar-settings";
                custom_name = "Lunar Settings";
            }
            if (auto fpit = flatpak_to_app.find(bl); fpit != flatpak_to_app.end()) {
                matched_app = fpit->second;
                break;
            }
            if (bl.find('.') != std::string::npos && std::count(bl.begin(), bl.end(), '.') >= 2) {
                if (auto dit = id_to_app.find(bl); dit != id_to_app.end()) {
                    matched_app = dit->second;
                    break;
                }
            }
        }

        if (matched_app < 0 && !is_live_wp && !is_lunar_live) {
            for (const std::string& cand : {primary_lc, comm_lc, exe_lc}) {
                if (cand.empty() || bg_detail::is_interpreter(cand)) continue;
                if (auto bit = bin_to_app.find(cand); bit != bin_to_app.end()) {
                    matched_app = bit->second;
                    break;
                }
                const std::string stripped = bg_detail::strip_helper_suffix(cand);
                if (auto bit = bin_to_app.find(stripped); bit != bin_to_app.end()) {
                    matched_app = bit->second;
                    break;
                }
                if (auto iit = id_to_app.find(cand); iit != id_to_app.end()) {
                    matched_app = iit->second;
                    break;
                }
            }
        }

        if (matched_app < 0 && !is_live_wp && !is_lunar_live && !has_win) {
            const bool gui_match =
                bg_detail::is_known_gui_or_tray_bin(primary_lc) ||
                bg_detail::is_known_gui_or_tray_bin(comm_lc) ||
                bg_detail::is_known_gui_or_tray_bin(exe_lc);
            if (!gui_match) continue;
        }

        // Do not show helper child interpreter processes if they didn't match an app or window
        if (matched_app < 0 && !is_live_wp && !is_lunar_live && !has_win && custom_key.empty() &&
            bg_detail::is_interpreter(primary_lc)) {
            continue;
        }

        RawProc rp;
        rp.pid = pid;
        rp.ppid = ppid;
        rp.rss_kb = bg_detail::read_proc_rss_kb(pdir);
        rp.app_index = matched_app;
        rp.is_live_wp = is_live_wp;
        rp.windows = std::move(proc_wins);

        if (matched_app >= 0) {
            rp.group_key = "app:" + apps[matched_app].id;
            rp.display_name = apps[matched_app].name;
        } else if (!custom_key.empty()) {
            rp.group_key = custom_key;
            rp.display_name = custom_name;
        } else {
            const std::string& base_id = !primary_lc.empty() ? primary_lc : comm_lc;
            const std::string stripped = bg_detail::strip_helper_suffix(base_id);
            rp.group_key = "bin:" + (stripped.empty() ? base_id : stripped);
            if (!rp.windows.empty() && !rp.windows.front()->title.empty()) {
                rp.display_name = rp.windows.front()->title;
            } else {
                rp.display_name = !argv0_base.empty() ? argv0_base : (!comm.empty() ? comm : exe_base);
                if (!rp.display_name.empty()) {
                    rp.display_name[0] = static_cast<char>(
                        std::toupper(static_cast<unsigned char>(rp.display_name[0])));
                }
            }
        }
        procs.push_back(std::move(rp));
    }

    struct GroupAcc {
        BgAppEntry entry;
        uint64_t rss_kb = 0;
        std::unordered_set<pid_t> pid_set;
        std::vector<RawProc> members;
        bool has_any_win = false;
        bool has_visible_win = false;
        bool has_current_ws_win = false;
        xcb_window_t best_win = XCB_WINDOW_NONE;
        uint32_t best_desktop = 0;
    };

    std::unordered_map<std::string, GroupAcc> groups;
    for (auto& rp : procs) {
        auto& g = groups[rp.group_key];
        if (g.entry.key.empty()) {
            g.entry.key = rp.group_key;
            g.entry.name = rp.display_name;
            g.entry.app_index = rp.app_index;
            g.entry.is_live_wallpaper = rp.is_live_wp;
        }
        if (rp.app_index >= 0 && g.entry.app_index < 0) {
            g.entry.app_index = rp.app_index;
            g.entry.name = apps[rp.app_index].name;
        }
        if (rp.is_live_wp) g.entry.is_live_wallpaper = true;
        g.rss_kb += rp.rss_kb;
        g.pid_set.insert(rp.pid);
        g.entry.pids.push_back(rp.pid);
        g.entry.proc_count += 1;

        for (const WindowPidInfo* wi : rp.windows) {
            g.has_any_win = true;
            if (!wi->minimized) {
                g.has_visible_win = true;
                if (wi->desktop == current_desktop) {
                    g.has_current_ws_win = true;
                    g.best_win = wi->window;
                    g.best_desktop = wi->desktop;
                } else if (g.best_win == XCB_WINDOW_NONE) {
                    g.best_win = wi->window;
                    g.best_desktop = wi->desktop;
                }
            } else if (g.best_win == XCB_WINDOW_NONE) {
                g.best_win = wi->window;
                g.best_desktop = wi->desktop;
            }
        }
        g.members.push_back(std::move(rp));
    }

    // Account for open X11 windows whose _NET_WM_PID might be missing or already dead/unreadable
    std::unordered_set<xcb_window_t> covered_wins;
    for (const auto& [k, g] : groups) {
        (void)k;
        for (const auto& m : g.members) {
            for (const auto* w : m.windows) covered_wins.insert(w->window);
        }
    }
    for (const auto& w : open_windows) {
        if (w.window == XCB_WINDOW_NONE || covered_wins.contains(w.window)) continue;
        std::string gk = "win:" + std::to_string(w.window);
        auto& g = groups[gk];
        g.entry.key = gk;
        g.entry.name = w.title.empty() ? "Window" : w.title;
        g.entry.leader_pid = w.pid;
        if (w.pid > 0) g.entry.pids.push_back(w.pid);
        g.entry.proc_count = 1;
        g.has_any_win = true;
        g.has_visible_win = !w.minimized;
        g.has_current_ws_win = (!w.minimized && w.desktop == current_desktop);
        g.best_win = w.window;
        g.best_desktop = w.desktop;
    }

    std::vector<BgAppEntry> result;
    result.reserve(groups.size());
    for (auto& [k, g] : groups) {
        (void)k;
        g.entry.rss_mb = static_cast<uint32_t>(g.rss_kb / 1024ULL);
        g.entry.window = g.best_win;
        g.entry.desktop = g.best_desktop;

        if (!g.has_any_win) {
            g.entry.state = BgAppState::Background;
        } else if (!g.has_visible_win) {
            g.entry.state = BgAppState::Minimized;
        } else if (!g.has_current_ws_win) {
            g.entry.state = BgAppState::OtherWorkspace;
        } else {
            g.entry.state = BgAppState::Active;
        }

        if (g.entry.leader_pid <= 0 && !g.members.empty()) {
            pid_t root_pid = g.members.front().pid;
            for (const auto& m : g.members) {
                if (!g.pid_set.contains(m.ppid)) {
                    root_pid = m.pid;
                    break;
                }
            }
            g.entry.leader_pid = root_pid;
        }
        result.push_back(std::move(g.entry));
    }

    auto rank = [](BgAppState st) -> int {
        switch (st) {
        case BgAppState::Background:     return 0;
        case BgAppState::Minimized:      return 1;
        case BgAppState::OtherWorkspace: return 2;
        case BgAppState::Active:         return 3;
        }
        return 4;
    };
    std::sort(result.begin(), result.end(), [&](const BgAppEntry& a, const BgAppEntry& b) {
        const int ra = rank(a.state);
        const int rb = rank(b.state);
        if (ra != rb) return ra < rb;
        if (a.rss_mb != b.rss_mb) return a.rss_mb > b.rss_mb;
        return a.name < b.name;
    });
    return result;
}

inline void terminate_background_app(const BgAppEntry& entry, bool force_kill) {
    if (entry.is_live_wallpaper && !force_kill) {
        const pid_t fpid = fork();
        if (fpid == 0) {
            setsid();
            const int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > 2) close(devnull);
            }
            for (int fd = 3; fd < 256; ++fd) {
                close(fd);
            }
            const std::string bin = bg_detail::resolve_lunar_live_wallpaper_bin();
            execlp(bin.c_str(), bin.c_str(), "stop", nullptr);
            _exit(127);
        }
        return;
    }

    const int sig = force_kill ? SIGKILL : SIGTERM;
    const pid_t self_pid = getpid();
    if (!force_kill && entry.leader_pid > 1 && entry.leader_pid != self_pid) {
        kill(entry.leader_pid, sig);
    }
    for (pid_t pid : entry.pids) {
        if (pid > 1 && pid != self_pid) {
            kill(pid, sig);
        }
    }
}

} // namespace lunar
