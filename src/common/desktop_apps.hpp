#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/image_utils.hpp"

namespace lunar {

struct DesktopApp {
    std::string id;
    std::string name;
    std::string comment;
    std::string exec_cmd;
    std::string working_dir;
    std::string icon_name;
    std::string wm_class;
    std::string category; // Internet, Office, Graphics, Dev, Media, System, Utilities
    bool terminal = false;
};

enum class DesktopItemKind {
    PinnedApp,
    Folder,
    File,
    DesktopEntry,
};

struct DesktopItem {
    std::string key;                 // "app:<id>" or "fs:<filename>"
    DesktopItemKind kind = DesktopItemKind::PinnedApp;
    std::string name;
    std::string path;                // full path on disk for Folder / File / DesktopEntry
    DesktopApp app;                  // populated for PinnedApp and DesktopEntry
    int grid_col = -1;
    int grid_row = -1;
};

struct RgbaIcon {
    uint16_t width = 0;
    uint16_t height = 0;
    // Packed 0xAARRGGBB
    std::vector<uint32_t> pixels;
    bool attempted = false;
};

class AppRegistry {
public:
    void load();
    void ensure_icons_cached(const std::vector<DesktopApp>& apps);
    const std::vector<DesktopApp>& apps() const noexcept { return apps_; }

    void draw_app_icon(ImageBuffer& target, const DesktopApp& app, int x, int y, int size,
                       const FontRenderer& font_bold);
    static void launch_app(const DesktopApp& app);

    std::string lookup_indexed_icon(const std::string& raw_name) const;

private:
    struct IndexedIcon {
        std::string path;
        int score = -1;
    };

    void index_icon_directory(const std::string& dir, int theme_priority);
    std::string resolve_app_icon_source(const DesktopApp& app) const;
    std::string find_png_icon(const DesktopApp& app) const;
    const RgbaIcon& get_or_load_icon(const DesktopApp& app, int target_size);

    std::vector<DesktopApp> apps_;
    std::unordered_map<std::string, IndexedIcon> icon_paths_;
    std::unordered_map<std::string, IndexedIcon> icon_paths_lower_;
    std::unordered_map<std::string, std::string> resolved_app_icons_;
    std::unordered_map<std::string, RgbaIcon> icon_cache_;
};

std::string desktop_icons_config_path();
std::vector<DesktopApp> load_desktop_icons(const AppRegistry& registry);
void save_desktop_icons(const std::vector<DesktopApp>& icons);
bool is_on_desktop(const std::vector<DesktopApp>& icons, const std::string& app_id);
bool toggle_desktop_icon(const AppRegistry& registry, const DesktopApp& app);

std::string resolve_desktop_dir();
std::string desktop_positions_config_path();
std::unordered_map<std::string, std::pair<int, int>> load_desktop_positions();
void save_desktop_positions(const std::vector<DesktopItem>& items);
std::vector<DesktopItem> load_desktop_items(const AppRegistry& registry);
void open_desktop_item(const DesktopItem& item);

bool is_pin_eligible_executable_file(const std::string& path);
bool build_direct_executable_app(const std::string& raw_path, const AppRegistry& registry, DesktopApp& out);

std::string taskbar_pins_config_path();
std::vector<DesktopApp> load_taskbar_pins(const AppRegistry& registry);
void save_taskbar_pins(const std::vector<DesktopApp>& pins);
bool toggle_taskbar_pin(const AppRegistry& registry, const DesktopApp& app);

} // namespace lunar
