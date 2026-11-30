#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <xcb/xcb.h>

namespace lunar {

struct ImageBuffer {
    uint16_t width = 0;
    uint16_t height = 0;
    // Pixel format: 0x00RRGGBB (little-endian BGRX matching X11 24-bit ZPixmap)
    std::vector<uint32_t> pixels;
};

struct WallpaperEntry {
    std::string name;
    std::string path;
    std::string group; // "Live (24+)", "48 Free", "Zorin OS", "Custom"
    bool is_live = false;
    std::string live_id; // "__STOP_LIVE__" for stop tile, or live wallpaper id
};

struct ActiveLiveWallpaper {
    bool active = false;
    std::string id;
    std::string title;
    std::string thumbnail;
    std::string path;
};

inline constexpr const char* kWallpaperCycleToken = "CYCLE_ALL";
inline constexpr const char* kCycleActiveFile = "/tmp/lunar-cycle-wallpaper";

std::string resolve_wallpaper_path();
ActiveLiveWallpaper read_active_live_wallpaper();
bool is_wallpaper_cycle_enabled();
bool save_wallpaper_path(const std::string& path);
bool write_cycle_active_wallpaper(const std::string& path);
std::vector<WallpaperEntry> collect_wallpapers();

ImageBuffer load_jpeg_cover_scaled(const std::string& path, uint16_t target_w, uint16_t target_h);
ImageBuffer load_image_cover_scaled(const std::string& path, uint16_t target_w, uint16_t target_h);
ImageBuffer load_image_cover_strip(const std::string& path, uint16_t mon_w, uint16_t mon_h,
                                   int strip_x, int strip_y, uint16_t strip_w, uint16_t strip_h);
bool upload_pixels_to_pixmap(xcb_connection_t* conn, const xcb_screen_t* screen,
                             xcb_pixmap_t pixmap, uint16_t width, uint16_t height,
                             const std::vector<uint32_t>& pixels);
bool upload_pixels_to_drawable(xcb_connection_t* conn, const xcb_screen_t* screen,
                               xcb_drawable_t drawable, xcb_gcontext_t gc,
                               uint16_t width, uint16_t height,
                               const std::vector<uint32_t>& pixels);

class ShmBlitter {
public:
    ShmBlitter() = default;
    ~ShmBlitter();

    ShmBlitter(const ShmBlitter&) = delete;
    ShmBlitter& operator=(const ShmBlitter&) = delete;

    void release(xcb_connection_t* conn = nullptr);
    bool upload(xcb_connection_t* conn, const xcb_screen_t* screen,
                xcb_drawable_t drawable, xcb_gcontext_t gc,
                uint16_t width, uint16_t height,
                const std::vector<uint32_t>& pixels);
    bool upload_subrect(xcb_connection_t* conn, const xcb_screen_t* screen,
                        xcb_drawable_t drawable, xcb_gcontext_t gc,
                        uint16_t src_total_w, uint16_t src_total_h,
                        int16_t dst_x, int16_t dst_y,
                        uint16_t src_x, uint16_t src_y,
                        uint16_t rw, uint16_t rh,
                        const std::vector<uint32_t>& pixels,
                        uint8_t depth_override = 0);

private:
    bool ensure_segment(xcb_connection_t* conn, size_t needed_bytes);
    void wait_slot(xcb_connection_t* conn, int slot);

    xcb_connection_t* bound_conn_ = nullptr;
    uint32_t shmseg_ = 0;
    void* shm_addr_ = nullptr;
    size_t slot_cap_ = 0;
    int slot_ = 0;
    bool attached_ = false;
    bool shm_unavailable_ = false;
    bool slot_pending_[2] = {false, false};
    xcb_get_input_focus_cookie_t slot_cookie_[2]{};
};

class FontRenderer {
public:
    FontRenderer() = default;
    ~FontRenderer();

    FontRenderer(const FontRenderer&) = delete;
    FontRenderer& operator=(const FontRenderer&) = delete;

    bool init(bool bold = true);
    int measure_text(const std::string& utf8, int px_size) const;
    void draw_text(ImageBuffer& target, int x, int baseline_y, const std::string& utf8,
                   int px_size, uint32_t rgb) const;
    std::string ellipsize_text(const std::string& utf8, int px_size, int max_px) const;
    std::vector<std::string> wrap_text_lines(const std::string& utf8, int px_size,
                                             int max_px, int max_lines) const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

// Anti-aliased 2D software drawing helpers on 0x00RRGGBB ImageBuffer
void blend_pixel(ImageBuffer& buf, int x, int y, uint32_t rgb, float alpha);
void fill_rect_alpha(ImageBuffer& buf, int x, int y, int w, int h, uint32_t rgb, float alpha);
void fill_rounded_rect_aa(ImageBuffer& buf, float x, float y, float w, float h,
                          float radius, uint32_t rgb, float alpha);
void stroke_rounded_rect_aa(ImageBuffer& buf, float x, float y, float w, float h,
                            float radius, float thickness, uint32_t rgb, float alpha);
void fill_circle_aa(ImageBuffer& buf, float cx, float cy, float r, uint32_t rgb, float alpha);
void stroke_circle_aa(ImageBuffer& buf, float cx, float cy, float r, float thickness,
                      uint32_t rgb, float alpha);
void draw_line_aa(ImageBuffer& buf, float x0, float y0, float x1, float y1,
                  float thickness, uint32_t rgb, float alpha);
void draw_arc_aa(ImageBuffer& buf, float cx, float cy, float r,
                 float start_deg, float end_deg, float thickness,
                 uint32_t rgb, float alpha);
void blit_rounded_image(ImageBuffer& dst, const ImageBuffer& src, int dst_x, int dst_y,
                        float radius);
ImageBuffer make_blurred_backdrop(const std::string& wp_path, uint16_t width, uint16_t height,
                                  uint32_t tint_rgb, float tint_alpha);

} // namespace lunar
