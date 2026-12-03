#include "common/image_utils.hpp"
#include "common/xcb_utils.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <jpeglib.h>
#include <png.h>

namespace fs = std::filesystem;

namespace lunar {

namespace {

void png_quiet_warning_cb(png_structp, png_const_charp) {}

std::atomic<uint64_t> g_cache_tmp_seq{0};
constexpr uint32_t kWpCacheMagic = 0x3143574Cu; // "LWC1"

uint64_t fnv1a_64_str(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

fs::path wp_cache_dir() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME")) {
        if (*xdg) return fs::path(xdg) / "lunar-de" / "wp-cache";
    }
    if (const char* home = std::getenv("HOME")) {
        if (*home) return fs::path(home) / ".cache" / "lunar-de" / "wp-cache";
    }
    return fs::path("/tmp") / "lunar-de-wp-cache";
}

fs::path wp_cache_path_for(const std::string& path, uint16_t target_w, uint16_t target_h) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return {};
    const std::string sig = path + "|" + std::to_string(st.st_mtim.tv_sec) + "|" +
                            std::to_string(st.st_mtim.tv_nsec) + "|" +
                            std::to_string(st.st_size) + "|" +
                            std::to_string(target_w) + "x" + std::to_string(target_h);
    char name_buf[64]{};
    std::snprintf(name_buf, sizeof(name_buf), "%016llx_%ux%u.raw",
                  static_cast<unsigned long long>(fnv1a_64_str(sig)),
                  static_cast<unsigned>(target_w), static_cast<unsigned>(target_h));
    return wp_cache_dir() / name_buf;
}

void prune_wp_cache_if_needed(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) return;
    std::vector<std::pair<fs::file_time_type, fs::path>> entries;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (e.is_regular_file(ec) && e.path().extension() == ".raw") {
            entries.emplace_back(e.last_write_time(ec), e.path());
        }
    }
    if (entries.size() <= 96) return;
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    const size_t remove_cnt = entries.size() - 72;
    for (size_t i = 0; i < remove_cnt; ++i) {
        fs::remove(entries[i].second, ec);
    }
}

uint32_t next_utf8_codepoint(const std::string& s, size_t& i) {
    const auto* b = reinterpret_cast<const uint8_t*>(s.data());
    const size_t n = s.size();
    uint8_t b0 = b[i];
    if (b0 < 0x80) {
        i += 1;
        return b0;
    }
    if ((b0 & 0xE0) == 0xC0 && i + 1 < n && (b[i + 1] & 0xC0) == 0x80) {
        uint32_t cp = ((b0 & 0x1F) << 6) | (b[i + 1] & 0x3F);
        i += 2;
        return cp;
    }
    if ((b0 & 0xF0) == 0xE0 && i + 2 < n &&
        (b[i + 1] & 0xC0) == 0x80 && (b[i + 2] & 0xC0) == 0x80) {
        uint32_t cp = ((b0 & 0x0F) << 12) | ((b[i + 1] & 0x3F) << 6) | (b[i + 2] & 0x3F);
        i += 3;
        return cp;
    }
    if ((b0 & 0xF8) == 0xF0 && i + 3 < n &&
        (b[i + 1] & 0xC0) == 0x80 && (b[i + 2] & 0xC0) == 0x80 && (b[i + 3] & 0xC0) == 0x80) {
        uint32_t cp = ((b0 & 0x07) << 18) | ((b[i + 1] & 0x3F) << 12) |
                      ((b[i + 2] & 0x3F) << 6) | (b[i + 3] & 0x3F);
        i += 4;
        return cp;
    }
    i += 1;
    return '?';
}

std::string resolve_font_path(bool bold) {
    std::string resolved;
    if (FcInit()) {
        const char* query = bold ? "sans:bold" : "sans";
        FcPattern* pat = FcNameParse(reinterpret_cast<const FcChar8*>(query));
        if (pat) {
            FcConfigSubstitute(nullptr, pat, FcMatchPattern);
            FcDefaultSubstitute(pat);
            FcResult res = FcResultMatch;
            FcPattern* match = FcFontMatch(nullptr, pat, &res);
            if (match) {
                FcChar8* file = nullptr;
                if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch && file) {
                    resolved = reinterpret_cast<const char*>(file);
                }
                FcPatternDestroy(match);
            }
            FcPatternDestroy(pat);
        }
    }

    if (!resolved.empty() && fs::exists(resolved)) {
        return resolved;
    }

    const char* fallbacks[] = {
        bold ? "/usr/share/fonts/truetype/croscore/Arimo-Bold.ttf"
             : "/usr/share/fonts/truetype/croscore/Arimo-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    };
    for (const char* path : fallbacks) {
        if (fs::exists(path)) return path;
    }
    return {};
}

std::string format_wallpaper_label(const fs::path& p) {
    std::string stem = p.stem().string();
    // Strip leading "01_" index prefix if present
    if (stem.size() > 3 && std::isdigit(static_cast<unsigned char>(stem[0])) &&
        std::isdigit(static_cast<unsigned char>(stem[1])) && stem[2] == '_') {
        stem = stem.substr(3);
    }
    bool cap_next = true;
    for (char& c : stem) {
        if (c == '_' || c == '-') {
            c = ' ';
            cap_next = true;
        } else if (cap_next) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            cap_next = false;
        }
    }
    return stem;
}

fs::path canonical_or_abs(const fs::path& p) {
    if (p.empty()) return {};
    std::error_code ec;
    fs::path c = fs::weakly_canonical(p, ec);
    if (!ec && !c.empty()) return c;
    fs::path a = fs::absolute(p, ec);
    return (!ec && !a.empty()) ? a : p;
}

std::string normalize_wallpaper_path(const std::string& path) {
    if (path.empty() || path == kWallpaperCycleToken) return path;
    return canonical_or_abs(fs::path(path)).string();
}

fs::path find_bundled_wallpapers_dir() {
    std::error_code ec;
    std::vector<fs::path> candidates;
    const std::string self_exe = resolve_self_exe_path("");
    if (!self_exe.empty()) {
        const fs::path exe_dir = fs::path(self_exe).parent_path();
        candidates.push_back(exe_dir.parent_path() / "share" / "lunar-de" / "assets" / "wallpapers");
        candidates.push_back(exe_dir.parent_path() / "assets" / "wallpapers");
        candidates.push_back(exe_dir / "assets" / "wallpapers");
    }
    candidates.emplace_back("/usr/share/lunar-de/assets/wallpapers");
    candidates.emplace_back("/usr/local/share/lunar-de/assets/wallpapers");
    candidates.emplace_back("assets/wallpapers");
    candidates.emplace_back("/home/lunar/Lunar_DE/assets/wallpapers");

    for (const auto& cand : candidates) {
        if (!cand.empty() && fs::exists(cand, ec) && fs::is_directory(cand, ec)) {
            return canonical_or_abs(cand);
        }
    }
    return {};
}

ImageBuffer cover_scale_rgb(const std::vector<uint8_t>& src_rgb, uint32_t src_w, uint32_t src_h,
                            uint32_t comps, uint16_t target_w, uint16_t target_h) {
    ImageBuffer result;
    if (src_w == 0 || src_h == 0 || comps < 3 || target_w == 0 || target_h == 0) return result;
    if (src_rgb.size() < static_cast<size_t>(src_w) * src_h * comps) return result;

    result.width = target_w;
    result.height = target_h;
    result.pixels.resize(static_cast<size_t>(target_w) * target_h);

    // Direct 1:1 copy fast path
    if (src_w == target_w && src_h == target_h) {
        const size_t n = static_cast<size_t>(target_w) * target_h;
        for (size_t i = 0; i < n; ++i) {
            const size_t si = i * comps;
            result.pixels[i] = (static_cast<uint32_t>(src_rgb[si]) << 16) |
                               (static_cast<uint32_t>(src_rgb[si + 1]) << 8) |
                               static_cast<uint32_t>(src_rgb[si + 2]);
        }
        return result;
    }

    const double scale_x = static_cast<double>(target_w) / static_cast<double>(src_w);
    const double scale_y = static_cast<double>(target_h) / static_cast<double>(src_h);
    const double scale = std::max(scale_x, scale_y);
    const double crop_w = static_cast<double>(target_w) / scale;
    const double crop_h = static_cast<double>(target_h) / scale;
    const double off_x = (static_cast<double>(src_w) - crop_w) * 0.5;
    const double off_y = (static_cast<double>(src_h) - crop_h) * 0.5;

    if (scale < 0.999) {
        // Separable exact area/box-filter downsampling for alias-free 2K/4K -> target scaling
        struct Span {
            int i0 = 0;
            int i1 = 0;
        };
        std::vector<Span> h_spans(target_w);
        std::vector<float> h_left_w(target_w);
        std::vector<float> h_right_w(target_w);
        std::vector<float> h_inv_w(target_w);

        for (uint16_t x = 0; x < target_w; ++x) {
            const double s0 = std::clamp(off_x + static_cast<double>(x) / scale,
                                         0.0, static_cast<double>(src_w) - 1e-6);
            const double s1 = std::clamp(off_x + static_cast<double>(x + 1) / scale,
                                         s0 + 1e-6, static_cast<double>(src_w));
            const int i0 = std::clamp(static_cast<int>(std::floor(s0)), 0, static_cast<int>(src_w) - 1);
            const int i1 = std::clamp(static_cast<int>(std::ceil(s1)) - 1, i0, static_cast<int>(src_w) - 1);
            h_spans[x] = {i0, i1};
            h_left_w[x] = static_cast<float>((i0 == i1) ? (s1 - s0) : (static_cast<double>(i0 + 1) - s0));
            h_right_w[x] = static_cast<float>(s1 - static_cast<double>(i1));
            h_inv_w[x] = static_cast<float>(1.0 / (s1 - s0));
        }

        const int sy_min = std::clamp(static_cast<int>(std::floor(off_y)), 0, static_cast<int>(src_h) - 1);
        const int sy_max = std::clamp(
            static_cast<int>(std::ceil(off_y + static_cast<double>(target_h) / scale)) - 1,
            sy_min, static_cast<int>(src_h) - 1);
        const int sym_rows = sy_max - sy_min + 1;

        // Pass 1: horizontal box integration over only the cropped vertical band [sy_min..sy_max]
        std::vector<float> horiz(static_cast<size_t>(sym_rows) * target_w * 3);
        for (int sy = sy_min; sy <= sy_max; ++sy) {
            const uint8_t* src_row = src_rgb.data() + static_cast<size_t>(sy) * src_w * comps;
            float* dst_row = horiz.data() + static_cast<size_t>(sy - sy_min) * target_w * 3;
            for (uint16_t x = 0; x < target_w; ++x) {
                const int i0 = h_spans[x].i0;
                const int i1 = h_spans[x].i1;
                const float lw = h_left_w[x];
                float acc_r = src_row[static_cast<size_t>(i0) * comps] * lw;
                float acc_g = src_row[static_cast<size_t>(i0) * comps + 1] * lw;
                float acc_b = src_row[static_cast<size_t>(i0) * comps + 2] * lw;
                for (int sx = i0 + 1; sx < i1; ++sx) {
                    const size_t idx = static_cast<size_t>(sx) * comps;
                    acc_r += src_row[idx];
                    acc_g += src_row[idx + 1];
                    acc_b += src_row[idx + 2];
                }
                if (i1 > i0) {
                    const size_t idx = static_cast<size_t>(i1) * comps;
                    const float rw = h_right_w[x];
                    acc_r += src_row[idx] * rw;
                    acc_g += src_row[idx + 1] * rw;
                    acc_b += src_row[idx + 2] * rw;
                }
                const float inv = h_inv_w[x];
                const size_t o = static_cast<size_t>(x) * 3;
                dst_row[o] = acc_r * inv;
                dst_row[o + 1] = acc_g * inv;
                dst_row[o + 2] = acc_b * inv;
            }
        }

        // Pass 2: vertical box integration ([sy_min..sy_max] -> target_h)
        std::vector<float> row_r(target_w);
        std::vector<float> row_g(target_w);
        std::vector<float> row_b(target_w);
        for (uint16_t y = 0; y < target_h; ++y) {
            const double t0 = std::clamp(off_y + static_cast<double>(y) / scale,
                                         0.0, static_cast<double>(src_h) - 1e-6);
            const double t1 = std::clamp(off_y + static_cast<double>(y + 1) / scale,
                                         t0 + 1e-6, static_cast<double>(src_h));
            const int j0 = std::clamp(static_cast<int>(std::floor(t0)), sy_min, sy_max);
            const int j1 = std::clamp(static_cast<int>(std::ceil(t1)) - 1, j0, sy_max);
            const float inv = static_cast<float>(1.0 / (t1 - t0));

            std::fill(row_r.begin(), row_r.end(), 0.0f);
            std::fill(row_g.begin(), row_g.end(), 0.0f);
            std::fill(row_b.begin(), row_b.end(), 0.0f);

            for (int sy = j0; sy <= j1; ++sy) {
                float w = 1.0f;
                if (j0 == j1) {
                    w = static_cast<float>(t1 - t0);
                } else if (sy == j0) {
                    w = static_cast<float>(static_cast<double>(j0 + 1) - t0);
                } else if (sy == j1) {
                    w = static_cast<float>(t1 - static_cast<double>(j1));
                }
                const float* hrow = horiz.data() + static_cast<size_t>(sy - sy_min) * target_w * 3;
                for (uint16_t x = 0; x < target_w; ++x) {
                    const size_t o = static_cast<size_t>(x) * 3;
                    row_r[x] += hrow[o] * w;
                    row_g[x] += hrow[o + 1] * w;
                    row_b[x] += hrow[o + 2] * w;
                }
            }

            uint32_t* out_row = result.pixels.data() + static_cast<size_t>(y) * target_w;
            for (uint16_t x = 0; x < target_w; ++x) {
                const uint32_t r = static_cast<uint32_t>(std::clamp(static_cast<int>(row_r[x] * inv + 0.5f), 0, 255));
                const uint32_t g = static_cast<uint32_t>(std::clamp(static_cast<int>(row_g[x] * inv + 0.5f), 0, 255));
                const uint32_t b = static_cast<uint32_t>(std::clamp(static_cast<int>(row_b[x] * inv + 0.5f), 0, 255));
                out_row[x] = (r << 16) | (g << 8) | b;
            }
        }
        return result;
    }

    // Catmull-Rom bicubic interpolation when upscaling or ~1:1 aspect-adjusting
    auto catmull_weights = [](double t, double w[4]) {
        const double t2 = t * t;
        const double t3 = t2 * t;
        w[0] = -0.5 * t + t2 - 0.5 * t3;
        w[1] = 1.0 - 2.5 * t2 + 1.5 * t3;
        w[2] = 0.5 * t + 2.0 * t2 - 1.5 * t3;
        w[3] = -0.5 * t2 + 0.5 * t3;
    };

    std::vector<int> xs0(target_w), xs1(target_w), xs2(target_w), xs3(target_w);
    std::vector<double> wx0(target_w), wx1(target_w), wx2(target_w), wx3(target_w);
    const int max_x = static_cast<int>(src_w) - 1;
    const int max_y = static_cast<int>(src_h) - 1;
    for (uint16_t x = 0; x < target_w; ++x) {
        const double sx = std::clamp(off_x + (x + 0.5) / scale - 0.5, 0.0, static_cast<double>(max_x));
        const int ix = static_cast<int>(std::floor(sx));
        double wx[4];
        catmull_weights(sx - ix, wx);
        xs0[x] = std::clamp(ix - 1, 0, max_x);
        xs1[x] = std::clamp(ix, 0, max_x);
        xs2[x] = std::clamp(ix + 1, 0, max_x);
        xs3[x] = std::clamp(ix + 2, 0, max_x);
        wx0[x] = wx[0];
        wx1[x] = wx[1];
        wx2[x] = wx[2];
        wx3[x] = wx[3];
    }

    for (uint16_t y = 0; y < target_h; ++y) {
        const double sy = std::clamp(off_y + (y + 0.5) / scale - 0.5, 0.0, static_cast<double>(max_y));
        const int iy = static_cast<int>(std::floor(sy));
        double wy[4];
        catmull_weights(sy - iy, wy);
        const int ys[4] = {
            std::clamp(iy - 1, 0, max_y),
            std::clamp(iy, 0, max_y),
            std::clamp(iy + 1, 0, max_y),
            std::clamp(iy + 2, 0, max_y),
        };
        const uint8_t* rows[4] = {
            src_rgb.data() + static_cast<size_t>(ys[0]) * src_w * comps,
            src_rgb.data() + static_cast<size_t>(ys[1]) * src_w * comps,
            src_rgb.data() + static_cast<size_t>(ys[2]) * src_w * comps,
            src_rgb.data() + static_cast<size_t>(ys[3]) * src_w * comps,
        };
        uint32_t* out_row = result.pixels.data() + static_cast<size_t>(y) * target_w;

        for (uint16_t x = 0; x < target_w; ++x) {
            const size_t ox0 = static_cast<size_t>(xs0[x]) * comps;
            const size_t ox1 = static_cast<size_t>(xs1[x]) * comps;
            const size_t ox2 = static_cast<size_t>(xs2[x]) * comps;
            const size_t ox3 = static_cast<size_t>(xs3[x]) * comps;
            const double kx0 = wx0[x], kx1 = wx1[x], kx2 = wx2[x], kx3 = wx3[x];

            double acc_r = 0.0, acc_g = 0.0, acc_b = 0.0;
            for (int k = 0; k < 4; ++k) {
                const uint8_t* rptr = rows[k];
                const double w_row = wy[k];
                acc_r += w_row * (rptr[ox0] * kx0 + rptr[ox1] * kx1 + rptr[ox2] * kx2 + rptr[ox3] * kx3);
                acc_g += w_row * (rptr[ox0 + 1] * kx0 + rptr[ox1 + 1] * kx1 + rptr[ox2 + 1] * kx2 + rptr[ox3 + 1] * kx3);
                acc_b += w_row * (rptr[ox0 + 2] * kx0 + rptr[ox1 + 2] * kx1 + rptr[ox2 + 2] * kx2 + rptr[ox3 + 2] * kx3);
            }
            const uint32_t r = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(acc_r)), 0, 255));
            const uint32_t g = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(acc_g)), 0, 255));
            const uint32_t b = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(acc_b)), 0, 255));
            out_row[x] = (r << 16) | (g << 8) | b;
        }
    }

    return result;
}

namespace {

bool decode_png_rgb_into(FILE* fp, std::vector<uint8_t>& rgb, std::vector<png_bytep>& rows,
                         uint32_t& out_w, uint32_t& out_h) {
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
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    if ((color_type & PNG_COLOR_MASK_ALPHA) || png_get_valid(png, info, PNG_INFO_tRNS)) {
        png_set_strip_alpha(png);
    }

    png_read_update_info(png, info);
    if (src_w == 0 || src_h == 0 || src_w > 8192 || src_h > 8192) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    rgb.resize(static_cast<size_t>(src_w) * src_h * 3);
    rows.resize(src_h);
    for (png_uint_32 y = 0; y < src_h; ++y) {
        rows[y] = rgb.data() + static_cast<size_t>(y) * src_w * 3;
    }
    png_read_image(png, rows.data());
    png_destroy_read_struct(&png, &info, nullptr);
    out_w = src_w;
    out_h = src_h;
    return true;
}

} // namespace

ImageBuffer load_png_cover_scaled(const std::string& path, uint16_t target_w, uint16_t target_h) {
    ImageBuffer result;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return result;

    std::vector<uint8_t> rgb;
    std::vector<png_bytep> rows;
    uint32_t src_w = 0, src_h = 0;
    const bool ok = decode_png_rgb_into(fp, rgb, rows, src_w, src_h);
    std::fclose(fp);
    if (!ok) return result;

    return cover_scale_rgb(rgb, src_w, src_h, 3, target_w, target_h);
}

struct XcbShmFns {
    bool loaded = false;
    bool ok = false;
    using QueryVerFn = xcb_void_cookie_t (*)(xcb_connection_t*);
    using QueryVerReplyFn = void* (*)(xcb_connection_t*, xcb_void_cookie_t, xcb_generic_error_t**);
    using AttachCheckedFn = xcb_void_cookie_t (*)(xcb_connection_t*, uint32_t, uint32_t, uint8_t);
    using DetachFn = xcb_void_cookie_t (*)(xcb_connection_t*, uint32_t);
    using PutImageFn = xcb_void_cookie_t (*)(xcb_connection_t*, xcb_drawable_t, xcb_gcontext_t,
                                             uint16_t, uint16_t, uint16_t, uint16_t,
                                             uint16_t, uint16_t, int16_t, int16_t,
                                             uint8_t, uint8_t, uint8_t, uint32_t, uint32_t);
    QueryVerFn query_version = nullptr;
    QueryVerReplyFn query_version_reply = nullptr;
    AttachCheckedFn attach_checked = nullptr;
    DetachFn detach = nullptr;
    PutImageFn put_image = nullptr;
};

const XcbShmFns& get_xcb_shm_fns() {
    static XcbShmFns fns = []() {
        XcbShmFns s;
        s.loaded = true;
        void* handle = dlopen("libxcb-shm.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!handle) return s;
        s.query_version = reinterpret_cast<XcbShmFns::QueryVerFn>(dlsym(handle, "xcb_shm_query_version"));
        s.query_version_reply = reinterpret_cast<XcbShmFns::QueryVerReplyFn>(dlsym(handle, "xcb_shm_query_version_reply"));
        s.attach_checked = reinterpret_cast<XcbShmFns::AttachCheckedFn>(dlsym(handle, "xcb_shm_attach_checked"));
        s.detach = reinterpret_cast<XcbShmFns::DetachFn>(dlsym(handle, "xcb_shm_detach"));
        s.put_image = reinterpret_cast<XcbShmFns::PutImageFn>(dlsym(handle, "xcb_shm_put_image"));
        s.ok = s.query_version && s.query_version_reply && s.attach_checked && s.detach && s.put_image;
        return s;
    }();
    return fns;
}

} // namespace

namespace {
fs::path get_wallpaper_config_file() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME")) {
        if (*xdg) return fs::path(xdg) / "lunar-de" / "wallpaper";
    }
    if (const char* home = std::getenv("HOME")) {
        if (*home) return fs::path(home) / ".config" / "lunar-de" / "wallpaper";
    }
    return {};
}
} // namespace

bool is_wallpaper_cycle_enabled() {
    std::error_code ec;
    const fs::path cfg = get_wallpaper_config_file();
    if (cfg.empty() || !fs::exists(cfg, ec)) return false;
    std::ifstream in(cfg);
    std::string saved;
    if (!std::getline(in, saved)) return false;
    while (!saved.empty() && (saved.back() == '\n' || saved.back() == '\r')) {
        saved.pop_back();
    }
    return saved == kWallpaperCycleToken;
}

bool write_cycle_active_wallpaper(const std::string& path) {
    std::ofstream out(kCycleActiveFile, std::ios::trunc);
    if (!out.is_open()) return false;
    out << normalize_wallpaper_path(path) << '\n';
    out.flush();
    return !out.fail();
}

std::string resolve_wallpaper_path() {
    std::error_code ec;
    auto resolve_saved_entry = [&ec](const std::string& raw) -> std::string {
        if (raw.empty()) return {};
        if (fs::exists(raw, ec)) {
            return canonical_or_abs(fs::path(raw)).string();
        }
        const fs::path raw_p(raw);
        for (const char* ext : {".png", ".jpg", ".jpeg"}) {
            fs::path alt = raw_p;
            alt.replace_extension(ext);
            if (fs::exists(alt, ec)) {
                return canonical_or_abs(alt).string();
            }
        }
        const fs::path bundled_dir = find_bundled_wallpapers_dir();
        if (!bundled_dir.empty()) {
            const fs::path fname = raw_p.filename();
            const std::string stem = raw_p.stem().string();
            const std::array<fs::path, 3> cands = {{
                bundled_dir / fname,
                bundled_dir / (stem + ".png"),
                bundled_dir / (stem + ".jpg"),
            }};
            for (const fs::path& bundled : cands) {
                if (!bundled.filename().empty() && fs::exists(bundled, ec)) {
                    return canonical_or_abs(bundled).string();
                }
            }
        }
        return {};
    };

    const fs::path cfg = get_wallpaper_config_file();
    if (!cfg.empty() && fs::exists(cfg, ec)) {
        std::ifstream in(cfg);
        std::string saved;
        if (std::getline(in, saved)) {
            while (!saved.empty() && (saved.back() == '\n' || saved.back() == '\r')) {
                saved.pop_back();
            }
            if (saved == kWallpaperCycleToken) {
                std::ifstream cin(kCycleActiveFile);
                std::string active;
                if (std::getline(cin, active)) {
                    while (!active.empty() && (active.back() == '\n' || active.back() == '\r')) {
                        active.pop_back();
                    }
                    const std::string resolved_active = resolve_saved_entry(active);
                    if (!resolved_active.empty()) {
                        return resolved_active;
                    }
                }
            } else {
                const std::string resolved_saved = resolve_saved_entry(saved);
                if (!resolved_saved.empty()) {
                    return resolved_saved;
                }
            }
        }
    }

    if (const char* env_wp = std::getenv("LUNAR_WALLPAPER")) {
        if (*env_wp && fs::exists(env_wp, ec)) {
            return canonical_or_abs(fs::path(env_wp)).string();
        }
    }

    const char* candidates[] = {
        "/usr/share/backgrounds/Dolomites-by-Wirestock.jpg",
        "/usr/share/backgrounds/Zorin.jpg",
        "/usr/share/backgrounds/Snowy-Mountains-by-Luke-Peterson.jpg",
    };
    for (const char* p : candidates) {
        if (fs::exists(p, ec)) return p;
    }

    const fs::path bundled_dir = find_bundled_wallpapers_dir();
    if (!bundled_dir.empty()) {
        for (const char* def_name : {"01_lunar_eclipse.png", "01_lunar_eclipse.jpg"}) {
            const fs::path bundled = bundled_dir / def_name;
            if (fs::exists(bundled, ec)) return canonical_or_abs(bundled).string();
        }
    }
    return {};
}

bool save_wallpaper_path(const std::string& path) {
    const fs::path cfg = get_wallpaper_config_file();
    if (cfg.empty()) return false;
    std::error_code ec;
    fs::create_directories(cfg.parent_path(), ec);
    std::ofstream out(cfg, std::ios::trunc);
    if (!out.is_open()) return false;
    out << normalize_wallpaper_path(path) << '\n';
    out.flush();
    out.close();
    return !out.fail();
}

namespace {

std::string extract_json_string_field(const std::string& json, const char* key) {
    if (!key || !*key) return {};
    const std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    while (pos != std::string::npos) {
        size_t p = pos + needle.size();
        while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
        if (p < json.size() && json[p] == ':') {
            ++p;
            while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
            if (p < json.size() && json[p] == '"') {
                ++p;
                std::string val;
                while (p < json.size()) {
                    char c = json[p++];
                    if (c == '\\' && p < json.size()) {
                        char esc = json[p++];
                        if (esc == 'n') val.push_back('\n');
                        else if (esc == 'r') val.push_back('\r');
                        else if (esc == 't') val.push_back('\t');
                        else val.push_back(esc);
                    } else if (c == '"') {
                        return val;
                    } else {
                        val.push_back(c);
                    }
                }
            }
        }
        pos = json.find(needle, pos + needle.size());
    }
    return {};
}

std::string live_display_tag() {
    const char* env = std::getenv("DISPLAY");
    std::string disp = (env && *env) ? env : ":0";
    const size_t colon = disp.find(':');
    if (colon != std::string::npos) disp = disp.substr(colon + 1);
    const size_t dot = disp.find('.');
    if (dot != std::string::npos) disp.erase(dot);
    std::string clean;
    for (unsigned char c : disp) {
        if (std::isalnum(c) || c == '-' || c == '_') {
            clean.push_back(static_cast<char>(c));
        }
    }
    return clean.empty() ? std::string("0") : clean;
}

std::vector<fs::path> find_live_wallpaper_dirs() {
    std::error_code ec;
    std::vector<fs::path> raw;
    const std::string self_exe = resolve_self_exe_path("");
    if (!self_exe.empty()) {
        const fs::path exe_dir = fs::path(self_exe).parent_path();
        raw.push_back(exe_dir.parent_path() / "share" / "lunar-de" / "assets" / "live-wallpapers");
        raw.push_back(exe_dir.parent_path() / "assets" / "live-wallpapers");
        raw.push_back(exe_dir / "assets" / "live-wallpapers");
    }
    raw.emplace_back("/usr/share/lunar-de/assets/live-wallpapers");
    raw.emplace_back("/usr/local/share/lunar-de/assets/live-wallpapers");
    raw.emplace_back("/home/lunar/Lunar_DE/assets/live-wallpapers");
    if (const char* xdg_cfg = std::getenv("XDG_CONFIG_HOME"); xdg_cfg && *xdg_cfg) {
        raw.push_back(fs::path(xdg_cfg) / "lunar-de" / "live-wallpapers");
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        raw.push_back(fs::path(home) / ".config" / "lunar-de" / "live-wallpapers");
    }
    if (const char* xdg_data = std::getenv("XDG_DATA_HOME"); xdg_data && *xdg_data) {
        raw.push_back(fs::path(xdg_data) / "lunar-de" / "live-wallpapers");
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        raw.push_back(fs::path(home) / ".local" / "share" / "lunar-de" / "live-wallpapers");
    }

    std::vector<fs::path> out;
    for (const auto& c : raw) {
        if (c.empty() || !fs::exists(c, ec) || !fs::is_directory(c, ec)) continue;
        const fs::path norm = canonical_or_abs(c);
        bool dup = false;
        for (const auto& prev : out) {
            if (prev == norm) { dup = true; break; }
        }
        if (!dup) out.push_back(norm);
    }
    return out;
}

bool has_ci_ext(const fs::path& p, const std::initializer_list<const char*>& exts) {
    std::string ext = p.extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char* e : exts) {
        if (ext == e) return true;
    }
    return false;
}

} // namespace

std::vector<WallpaperEntry> collect_wallpapers() {
    std::vector<WallpaperEntry> entries;
    std::error_code ec;

    auto is_supported_img = [](const fs::path& p) {
        std::error_code sz_ec;
        if (fs::file_size(p, sz_ec) <= 32 || sz_ec) return false;
        std::string ext = p.extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return ext == ".jpg" || ext == ".jpeg" || ext == ".png";
    };

    // 0. Live Wallpapers (bundled + user custom)
    {
        const auto live_dirs = find_live_wallpaper_dirs();
        std::vector<WallpaperEntry> live_entries;
        std::vector<std::string> seen_live_ids;
        for (const auto& ldir : live_dirs) {
            std::vector<fs::path> sub_paths;
            for (const auto& entry : fs::directory_iterator(ldir, ec)) {
                if (ec) break;
                const std::string fname = entry.path().filename().string();
                if (!fname.empty() && fname[0] == '.') continue;
                sub_paths.push_back(entry.path());
            }
            std::sort(sub_paths.begin(), sub_paths.end());
            for (const auto& ep : sub_paths) {
                if (fs::is_directory(ep, ec)) {
                    std::string wid = ep.filename().string();
                    std::string title = format_wallpaper_label(ep);
                    std::string thumb_name = "preview.png";
                    const fs::path mf = ep / "manifest.json";
                    if (fs::exists(mf, ec)) {
                        std::ifstream min(mf);
                        std::string mraw((std::istreambuf_iterator<char>(min)),
                                         std::istreambuf_iterator<char>());
                        const std::string mid = extract_json_string_field(mraw, "id");
                        const std::string mt = extract_json_string_field(mraw, "title");
                        const std::string mth = extract_json_string_field(mraw, "thumbnail");
                        if (!mid.empty()) wid = mid;
                        if (!mt.empty()) title = mt;
                        if (!mth.empty()) thumb_name = mth;
                    }
                    if (std::find(seen_live_ids.begin(), seen_live_ids.end(), wid) != seen_live_ids.end()) {
                        continue;
                    }
                    const fs::path thumb_p = ep / thumb_name;
                    const std::string thumb_str =
                        fs::exists(thumb_p, ec) ? canonical_or_abs(thumb_p).string() : std::string{};
                    seen_live_ids.push_back(wid);
                    live_entries.push_back(WallpaperEntry{
                        title, thumb_str, "Live (40+)", true, wid
                    });
                } else if (fs::is_regular_file(ep, ec) &&
                           has_ci_ext(ep, {".html", ".htm", ".mp4", ".webm", ".mkv", ".mov",
                                           ".avi", ".m4v", ".ogv", ".gif", ".m3u", ".m3u8", ".mpv"})) {
                    const std::string wid = "custom_" + ep.stem().string();
                    if (std::find(seen_live_ids.begin(), seen_live_ids.end(), wid) != seen_live_ids.end()) {
                        continue;
                    }
                    fs::path thumb_p = ep;
                    thumb_p.replace_extension(".png");
                    const std::string thumb_str =
                        fs::exists(thumb_p, ec) ? canonical_or_abs(thumb_p).string() : std::string{};
                    seen_live_ids.push_back(wid);
                    live_entries.push_back(WallpaperEntry{
                        format_wallpaper_label(ep), thumb_str, "Live (40+)", true, wid
                    });
                }
            }
        }
        if (!live_entries.empty()) {
            entries.push_back(WallpaperEntry{
                "Stop Live Wallpaper", "", "Live (40+)", true, "__STOP_LIVE__"
            });
            for (auto& le : live_entries) {
                entries.push_back(std::move(le));
            }
        }
    }

    // 1. 48 Free Bundled Lunar Wallpapers + Cycle All option
    const fs::path bundled_dir = find_bundled_wallpapers_dir();
    if (!bundled_dir.empty() && fs::exists(bundled_dir, ec)) {
        std::vector<fs::path> paths;
        for (const auto& entry : fs::directory_iterator(bundled_dir, ec)) {
            if (entry.is_regular_file(ec) && is_supported_img(entry.path())) {
                paths.push_back(canonical_or_abs(entry.path()));
            }
        }
        std::sort(paths.begin(), paths.end());
        for (const auto& p : paths) {
            entries.push_back({format_wallpaper_label(p), p.string(), "48 Free", false, {}});
        }
        entries.push_back({"Cycle All (15s)", kWallpaperCycleToken, "48 Free", false, {}});
    }

    // 2. Zorin OS System Wallpapers
    const fs::path sys_dir("/usr/share/backgrounds");
    if (fs::exists(sys_dir, ec)) {
        std::vector<fs::path> paths;
        for (const auto& entry : fs::directory_iterator(sys_dir, ec)) {
            if (entry.is_regular_file(ec) && is_supported_img(entry.path())) {
                paths.push_back(canonical_or_abs(entry.path()));
            }
        }
        std::sort(paths.begin(), paths.end());
        for (const auto& p : paths) {
            entries.push_back({format_wallpaper_label(p), p.string(), "Zorin OS", false, {}});
        }
    }

    // 3. Custom User Backgrounds (~/Pictures and ~/.config/lunar-de/wallpapers)
    if (const char* home = std::getenv("HOME")) {
        const std::vector<fs::path> custom_dirs = {
            fs::path(home) / "Pictures",
            fs::path(home) / "Pictures" / "Wallpapers",
            fs::path(home) / ".config" / "lunar-de" / "wallpapers",
        };
        for (const auto& cdir : custom_dirs) {
            if (!fs::exists(cdir, ec)) continue;
            for (const auto& entry : fs::directory_iterator(cdir, ec)) {
                if (entry.is_regular_file(ec) && is_supported_img(entry.path())) {
                    entries.push_back({format_wallpaper_label(entry.path()),
                                       canonical_or_abs(entry.path()).string(), "Custom", false, {}});
                }
            }
        }
    }

    return entries;
}

namespace {

std::vector<fs::path> live_wallpaper_runtime_dirs() {
    std::vector<fs::path> dirs;
    std::error_code ec;
    if (const char* lt = std::getenv("LUNAR_LIVE_TMP_DIR"); lt && *lt && fs::is_directory(lt, ec)) {
        dirs.emplace_back(lt);
    }
    if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && *rt && fs::is_directory(rt, ec)) {
        fs::path p(rt);
        if (std::find(dirs.begin(), dirs.end(), p) == dirs.end()) dirs.push_back(std::move(p));
    }
    fs::path uid_tmp("/tmp/lunar-de-" + std::to_string(static_cast<unsigned long>(getuid())));
    if (fs::is_directory(uid_tmp, ec) && std::find(dirs.begin(), dirs.end(), uid_tmp) == dirs.end()) {
        dirs.push_back(std::move(uid_tmp));
    }
    dirs.emplace_back("/tmp");
    return dirs;
}

bool is_live_pid_running(pid_t pid) {
    if (pid <= 1) return false;
    if (::kill(pid, 0) != 0) return false;
    std::ifstream st("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (std::getline(st, line)) {
        const size_t rp = line.rfind(')');
        if (rp != std::string::npos && rp + 2 < line.size()) {
            const char state = line[rp + 2];
            if (state == 'Z' || state == 'X') return false;
        }
    }
    return true;
}

} // namespace

ActiveLiveWallpaper read_active_live_wallpaper() {
    ActiveLiveWallpaper res;
    const std::string tag = live_display_tag();
    fs::path st_file;
    for (const auto& dir : live_wallpaper_runtime_dirs()) {
        const fs::path pid_file = dir / ("lunar-live-wallpaper-" + tag + ".pid");
        std::ifstream pin(pid_file);
        long pid_val = 0;
        if (!(pin >> pid_val) || !is_live_pid_running(static_cast<pid_t>(pid_val))) continue;
        const fs::path cand_json = dir / ("lunar-live-wallpaper-" + tag + ".json");
        std::error_code ec;
        if (fs::is_regular_file(cand_json, ec)) {
            st_file = cand_json;
            break;
        }
    }
    if (st_file.empty()) return res;

    std::ifstream jin(st_file);
    if (!jin.is_open()) return res;
    std::string raw((std::istreambuf_iterator<char>(jin)), std::istreambuf_iterator<char>());
    if (raw.empty()) return res;

    res.active = true;
    res.id = extract_json_string_field(raw, "id");
    res.title = extract_json_string_field(raw, "title");
    res.thumbnail = extract_json_string_field(raw, "thumbnail");
    res.path = extract_json_string_field(raw, "path");

    std::error_code ec;
    if (res.thumbnail.empty() || !fs::exists(res.thumbnail, ec)) {
        res.thumbnail.clear();
        if (!res.path.empty()) {
            const fs::path pp(res.path);
            const fs::path side = pp.parent_path() / "preview.png";
            if (fs::exists(side, ec)) {
                res.thumbnail = canonical_or_abs(side).string();
            } else {
                fs::path same_stem = pp;
                same_stem.replace_extension(".png");
                if (fs::exists(same_stem, ec)) {
                    res.thumbnail = canonical_or_abs(same_stem).string();
                }
            }
        }
        if (res.thumbnail.empty() && !res.id.empty()) {
            for (const auto& dir : find_live_wallpaper_dirs()) {
                const fs::path cand = dir / res.id / "preview.png";
                if (fs::exists(cand, ec)) {
                    res.thumbnail = canonical_or_abs(cand).string();
                    break;
                }
            }
        }
    }
    return res;
}

namespace {
struct SafeJpegErrorMgr {
    jpeg_error_mgr pub;
    jmp_buf env;
};

void safe_jpeg_error_exit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<SafeJpegErrorMgr*>(cinfo->err);
    longjmp(err->env, 1);
}
} // namespace

namespace {

bool decode_jpeg_raw_into(FILE* fp, uint16_t target_w, uint16_t target_h,
                          std::vector<uint8_t>& src_buf, uint32_t& out_w, uint32_t& out_h,
                          uint32_t& out_comps) {
    jpeg_decompress_struct cinfo{};
    SafeJpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = safe_jpeg_error_exit;

    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    cinfo.out_color_space = JCS_RGB;
    uint32_t scale_denom = 1;
    while (scale_denom < 8 &&
           (cinfo.image_width / (scale_denom * 2)) >= target_w &&
           (cinfo.image_height / (scale_denom * 2)) >= target_h) {
        scale_denom *= 2;
    }
    cinfo.scale_num = 1;
    cinfo.scale_denom = scale_denom;

    jpeg_start_decompress(&cinfo);
    const uint32_t src_w = cinfo.output_width;
    const uint32_t src_h = cinfo.output_height;
    const uint32_t comps = cinfo.output_components;

    if (src_w == 0 || src_h == 0 || src_w > 16384 || src_h > 16384 ||
        static_cast<uint64_t>(src_w) * src_h > 64000000ULL || (comps != 3 && comps != 1)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    src_buf.resize(static_cast<size_t>(src_w) * src_h * comps);
    while (cinfo.output_scanline < src_h) {
        uint8_t* row_ptr = src_buf.data() + static_cast<size_t>(cinfo.output_scanline) * src_w * comps;
        jpeg_read_scanlines(&cinfo, &row_ptr, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    out_w = src_w;
    out_h = src_h;
    out_comps = comps;
    return true;
}

} // namespace

ImageBuffer load_jpeg_cover_scaled(const std::string& path, uint16_t target_w, uint16_t target_h) {
    ImageBuffer result;
    if (path.empty() || target_w == 0 || target_h == 0) return result;

    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return result;

    std::vector<uint8_t> src_buf;
    uint32_t src_w = 0, src_h = 0, comps = 0;
    const bool ok = decode_jpeg_raw_into(fp, target_w, target_h, src_buf, src_w, src_h, comps);
    std::fclose(fp);
    if (!ok) return result;

    if (comps == 1) {
        std::vector<uint8_t> rgb(static_cast<size_t>(src_w) * src_h * 3);
        const size_t n = static_cast<size_t>(src_w) * src_h;
        for (size_t i = 0; i < n; ++i) {
            const uint8_t v = src_buf[i];
            rgb[i * 3] = v;
            rgb[i * 3 + 1] = v;
            rgb[i * 3 + 2] = v;
        }
        return cover_scale_rgb(rgb, src_w, src_h, 3, target_w, target_h);
    }

    return cover_scale_rgb(src_buf, src_w, src_h, comps, target_w, target_h);
}

ImageBuffer load_image_cover_scaled(const std::string& path, uint16_t target_w, uint16_t target_h) {
    if (path.empty() || target_w == 0 || target_h == 0) return {};

    fs::path cache_path;
    const bool use_cache = (target_w >= 64 && target_h >= 36);
    if (use_cache) {
        cache_path = wp_cache_path_for(path, target_w, target_h);
        if (!cache_path.empty()) {
            if (FILE* rf = std::fopen(cache_path.c_str(), "rb")) {
                uint32_t magic = 0;
                uint16_t cw = 0, ch = 0;
                const size_t expected_px = static_cast<size_t>(target_w) * target_h;
                if (std::fread(&magic, sizeof(magic), 1, rf) == 1 &&
                    std::fread(&cw, sizeof(cw), 1, rf) == 1 &&
                    std::fread(&ch, sizeof(ch), 1, rf) == 1 &&
                    magic == kWpCacheMagic && cw == target_w && ch == target_h) {
                    ImageBuffer cached;
                    cached.width = cw;
                    cached.height = ch;
                    cached.pixels.resize(expected_px);
                    if (std::fread(cached.pixels.data(), sizeof(uint32_t), expected_px, rf) == expected_px) {
                        std::fclose(rf);
                        return cached;
                    }
                }
                std::fclose(rf);
            }
        }
    }

    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return {};
    uint8_t magic[4]{};
    const size_t n = std::fread(magic, 1, sizeof(magic), fp);
    std::fclose(fp);

    ImageBuffer out = (n >= 4 && magic[0] == 0x89 && magic[1] == 0x50 && magic[2] == 0x4E && magic[3] == 0x47)
                          ? load_png_cover_scaled(path, target_w, target_h)
                          : load_jpeg_cover_scaled(path, target_w, target_h);

    if (use_cache && !cache_path.empty() &&
        out.width == target_w && out.height == target_h &&
        out.pixels.size() == static_cast<size_t>(target_w) * target_h) {
        std::error_code ec;
        const fs::path dir = cache_path.parent_path();
        fs::create_directories(dir, ec);
        const uint64_t seq = g_cache_tmp_seq.fetch_add(1, std::memory_order_relaxed);
        const fs::path tmp = cache_path.string() + ".tmp." + std::to_string(getpid()) + "." + std::to_string(seq);
        if (FILE* wf = std::fopen(tmp.c_str(), "wb")) {
            const uint32_t hdr_magic = kWpCacheMagic;
            const uint16_t w = out.width;
            const uint16_t h = out.height;
            const size_t n_px = out.pixels.size();
            const bool ok =
                std::fwrite(&hdr_magic, sizeof(hdr_magic), 1, wf) == 1 &&
                std::fwrite(&w, sizeof(w), 1, wf) == 1 &&
                std::fwrite(&h, sizeof(h), 1, wf) == 1 &&
                std::fwrite(out.pixels.data(), sizeof(uint32_t), n_px, wf) == n_px;
            std::fclose(wf);
            if (ok) {
                std::rename(tmp.c_str(), cache_path.c_str());
                prune_wp_cache_if_needed(dir);
            } else {
                fs::remove(tmp, ec);
            }
        }
    }
    return out;
}

ImageBuffer load_image_cover_strip(const std::string& path, uint16_t mon_w, uint16_t mon_h,
                                   int strip_x, int strip_y, uint16_t strip_w, uint16_t strip_h) {
    if (path.empty() || mon_w == 0 || mon_h == 0 || strip_w == 0 || strip_h == 0) return {};
    const int sx0 = std::clamp<int>(strip_x, 0, mon_w);
    const int sy0 = std::clamp<int>(strip_y, 0, mon_h);
    const int sw = std::min<int>(strip_w, mon_w - sx0);
    const int sh = std::min<int>(strip_h, mon_h - sy0);
    if (sw <= 0 || sh <= 0) return {};

    if (mon_w >= 64 && mon_h >= 36) {
        const fs::path cache_path = wp_cache_path_for(path, mon_w, mon_h);
        if (!cache_path.empty()) {
            if (FILE* rf = std::fopen(cache_path.c_str(), "rb")) {
                uint32_t magic = 0;
                uint16_t cw = 0, ch = 0;
                if (std::fread(&magic, sizeof(magic), 1, rf) == 1 &&
                    std::fread(&cw, sizeof(cw), 1, rf) == 1 &&
                    std::fread(&ch, sizeof(ch), 1, rf) == 1 &&
                    magic == kWpCacheMagic && cw == mon_w && ch == mon_h) {
                    ImageBuffer strip;
                    strip.width = static_cast<uint16_t>(sw);
                    strip.height = static_cast<uint16_t>(sh);
                    strip.pixels.resize(static_cast<size_t>(sw) * sh);
                    bool read_ok = true;
                    constexpr off_t kHdrBytes = 8;
                    if (sx0 == 0 && sw == mon_w) {
                        const off_t off = kHdrBytes + static_cast<off_t>(sy0) * mon_w * sizeof(uint32_t);
                        read_ok = (fseeko(rf, off, SEEK_SET) == 0) &&
                                  (std::fread(strip.pixels.data(), sizeof(uint32_t),
                                              static_cast<size_t>(sw) * sh, rf) ==
                                   static_cast<size_t>(sw) * sh);
                    } else {
                        for (int r = 0; r < sh; ++r) {
                            const off_t off = kHdrBytes +
                                (static_cast<off_t>(sy0 + r) * mon_w + sx0) * sizeof(uint32_t);
                            if (fseeko(rf, off, SEEK_SET) != 0 ||
                                std::fread(strip.pixels.data() + static_cast<size_t>(r) * sw,
                                           sizeof(uint32_t), static_cast<size_t>(sw), rf) !=
                                    static_cast<size_t>(sw)) {
                                read_ok = false;
                                break;
                            }
                        }
                    }
                    if (read_ok) {
                        std::fclose(rf);
                        return strip;
                    }
                }
                std::fclose(rf);
            }
        }
    }

    ImageBuffer full = load_image_cover_scaled(path, mon_w, mon_h);
    if (full.pixels.size() < static_cast<size_t>(mon_w) * mon_h) return {};
    ImageBuffer strip;
    strip.width = static_cast<uint16_t>(sw);
    strip.height = static_cast<uint16_t>(sh);
    strip.pixels.resize(static_cast<size_t>(sw) * sh);
    for (int r = 0; r < sh; ++r) {
        std::copy_n(full.pixels.data() + static_cast<size_t>(sy0 + r) * mon_w + sx0,
                    sw, strip.pixels.data() + static_cast<size_t>(r) * sw);
    }
    return strip;
}

bool upload_pixels_to_drawable(xcb_connection_t* conn, const xcb_screen_t* screen,
                               xcb_drawable_t drawable, xcb_gcontext_t gc,
                               uint16_t width, uint16_t height,
                               const std::vector<uint32_t>& pixels) {
    if (!conn || !screen || drawable == XCB_NONE || gc == XCB_NONE ||
        width == 0 || height == 0 ||
        pixels.size() < static_cast<size_t>(width) * height) {
        return false;
    }

    const uint16_t rows_per_chunk =
        static_cast<uint16_t>(std::max<size_t>(1, 65536 / (static_cast<size_t>(width) * 4)));

    for (uint16_t y = 0; y < height; y = static_cast<uint16_t>(y + rows_per_chunk)) {
        const uint16_t h = static_cast<uint16_t>(std::min<int>(rows_per_chunk, height - y));
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(
            pixels.data() + static_cast<size_t>(y) * width);
        const uint32_t byte_len = static_cast<uint32_t>(width) * h * 4;
        xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, drawable, gc,
                      width, h, 0, static_cast<int16_t>(y), 0, screen->root_depth,
                      byte_len, ptr);
    }
    return true;
}

bool upload_pixels_to_pixmap(xcb_connection_t* conn, const xcb_screen_t* screen,
                             xcb_pixmap_t pixmap, uint16_t width, uint16_t height,
                             const std::vector<uint32_t>& pixels) {
    if (!conn || !screen || pixmap == XCB_PIXMAP_NONE ||
        pixels.size() < static_cast<size_t>(width) * height) {
        return false;
    }

    xcb_gcontext_t gc = xcb_generate_id(conn);
    xcb_create_gc(conn, gc, pixmap, 0, nullptr);
    const bool ok = upload_pixels_to_drawable(conn, screen, pixmap, gc, width, height, pixels);
    xcb_free_gc(conn, gc);
    return ok;
}

ShmBlitter::~ShmBlitter() {
    release(nullptr);
}

void ShmBlitter::wait_slot(xcb_connection_t* conn, int slot) {
    if (slot < 0 || slot > 1 || !slot_pending_[slot] || !conn) return;
    slot_pending_[slot] = false;
    UniqueMalloc<xcb_get_input_focus_reply_t> sync(
        xcb_get_input_focus_reply(conn, slot_cookie_[slot], nullptr));
    (void)sync;
}

void ShmBlitter::release(xcb_connection_t* conn) {
    xcb_connection_t* use_conn = conn ? conn : bound_conn_;
    const XcbShmFns& fns = get_xcb_shm_fns();
    if (attached_ && use_conn && !xcb_connection_has_error(use_conn) && fns.ok) {
        wait_slot(use_conn, 0);
        wait_slot(use_conn, 1);
        fns.detach(use_conn, shmseg_);
    }
    attached_ = false;
    slot_pending_[0] = false;
    slot_pending_[1] = false;
    if (shm_addr_ && shm_addr_ != reinterpret_cast<void*>(-1)) {
        shmdt(shm_addr_);
    }
    shm_addr_ = nullptr;
    shmseg_ = 0;
    slot_cap_ = 0;
    slot_ = 0;
    bound_conn_ = nullptr;
}

bool ShmBlitter::ensure_segment(xcb_connection_t* conn, size_t needed_bytes) {
    if (shm_unavailable_ || !conn || needed_bytes == 0) return false;
    const XcbShmFns& fns = get_xcb_shm_fns();
    if (!fns.ok) {
        shm_unavailable_ = true;
        return false;
    }

    if (attached_ && bound_conn_ == conn && needed_bytes <= slot_cap_) {
        return true;
    }

    if (bound_conn_ == nullptr) {
        auto vcookie = fns.query_version(conn);
        UniqueMalloc<void> vreply(fns.query_version_reply(conn, vcookie, nullptr));
        if (!vreply) {
            shm_unavailable_ = true;
            return false;
        }
    }

    release(conn);

    const size_t slot_cap = std::max<size_t>(needed_bytes, 65536);
    const size_t alloc_bytes = slot_cap * 2;
    const int shmid = shmget(IPC_PRIVATE, alloc_bytes, IPC_CREAT | 0600);
    if (shmid < 0) {
        shm_unavailable_ = true;
        return false;
    }

    void* addr = shmat(shmid, nullptr, 0);
    if (addr == reinterpret_cast<void*>(-1) || !addr) {
        shmctl(shmid, IPC_RMID, nullptr);
        shm_unavailable_ = true;
        return false;
    }

    const uint32_t seg = xcb_generate_id(conn);
    auto attach_cookie = fns.attach_checked(conn, seg, static_cast<uint32_t>(shmid), 0);
    UniqueMalloc<xcb_generic_error_t> err(xcb_request_check(conn, attach_cookie));
    // Safe to mark for destruction after X server has processed attach request
    shmctl(shmid, IPC_RMID, nullptr);

    if (err) {
        shmdt(addr);
        shm_unavailable_ = true;
        return false;
    }

    bound_conn_ = conn;
    shmseg_ = seg;
    shm_addr_ = addr;
    slot_cap_ = slot_cap;
    slot_ = 0;
    slot_pending_[0] = false;
    slot_pending_[1] = false;
    attached_ = true;
    return true;
}

bool ShmBlitter::upload(xcb_connection_t* conn, const xcb_screen_t* screen,
                        xcb_drawable_t drawable, xcb_gcontext_t gc,
                        uint16_t width, uint16_t height,
                        const std::vector<uint32_t>& pixels) {
    return upload_subrect(conn, screen, drawable, gc,
                          width, height, 0, 0, 0, 0, width, height, pixels, 0);
}

bool ShmBlitter::upload_subrect(xcb_connection_t* conn, const xcb_screen_t* screen,
                                xcb_drawable_t drawable, xcb_gcontext_t gc,
                                uint16_t src_total_w, uint16_t src_total_h,
                                int16_t dst_x, int16_t dst_y,
                                uint16_t src_x, uint16_t src_y,
                                uint16_t rw, uint16_t rh,
                                const std::vector<uint32_t>& pixels,
                                uint8_t depth_override) {
    if (!conn || !screen || drawable == XCB_NONE || gc == XCB_NONE ||
        src_total_w == 0 || src_total_h == 0 || rw == 0 || rh == 0 ||
        static_cast<size_t>(src_x) + rw > src_total_w ||
        static_cast<size_t>(src_y) + rh > src_total_h ||
        pixels.size() < static_cast<size_t>(src_total_w) * src_total_h) {
        return false;
    }

    const uint8_t use_depth = (depth_override != 0) ? depth_override : screen->root_depth;
    const size_t bytes = static_cast<size_t>(rw) * rh * 4;
    if (use_depth >= 24 && ensure_segment(conn, bytes)) {
        wait_slot(conn, slot_);
        const size_t slot_off = static_cast<size_t>(slot_) * slot_cap_;
        uint8_t* dst = static_cast<uint8_t*>(shm_addr_) + slot_off;
        if (src_x == 0 && rw == src_total_w) {
            std::memcpy(dst, pixels.data() + static_cast<size_t>(src_y) * src_total_w, bytes);
        } else {
            const size_t row_bytes = static_cast<size_t>(rw) * 4;
            for (uint16_t row = 0; row < rh; ++row) {
                std::memcpy(dst + static_cast<size_t>(row) * row_bytes,
                            pixels.data() + static_cast<size_t>(src_y + row) * src_total_w + src_x,
                            row_bytes);
            }
        }
        const XcbShmFns& fns = get_xcb_shm_fns();
        fns.put_image(conn, drawable, gc,
                      rw, rh, 0, 0, rw, rh,
                      dst_x, dst_y, use_depth, XCB_IMAGE_FORMAT_Z_PIXMAP,
                      0, shmseg_, static_cast<uint32_t>(slot_off));
        slot_cookie_[slot_] = xcb_get_input_focus(conn);
        slot_pending_[slot_] = true;
        slot_ = 1 - slot_;
        return true;
    }

    const uint16_t rows_per_chunk =
        static_cast<uint16_t>(std::max<size_t>(1, 65536 / (static_cast<size_t>(rw) * 4)));
    if (src_x == 0 && rw == src_total_w) {
        for (uint16_t y = 0; y < rh; y = static_cast<uint16_t>(y + rows_per_chunk)) {
            const uint16_t h = static_cast<uint16_t>(std::min<int>(rows_per_chunk, rh - y));
            const uint8_t* ptr = reinterpret_cast<const uint8_t*>(
                pixels.data() + static_cast<size_t>(src_y + y) * src_total_w);
            const uint32_t byte_len = static_cast<uint32_t>(rw) * h * 4;
            xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, drawable, gc,
                          rw, h, dst_x, static_cast<int16_t>(dst_y + y), 0, use_depth,
                          byte_len, ptr);
        }
    } else {
        std::vector<uint32_t> row_buf(static_cast<size_t>(rw) * rows_per_chunk);
        for (uint16_t y = 0; y < rh; y = static_cast<uint16_t>(y + rows_per_chunk)) {
            const uint16_t h = static_cast<uint16_t>(std::min<int>(rows_per_chunk, rh - y));
            for (uint16_t r = 0; r < h; ++r) {
                std::copy_n(pixels.data() + static_cast<size_t>(src_y + y + r) * src_total_w + src_x,
                            rw, row_buf.data() + static_cast<size_t>(r) * rw);
            }
            const uint32_t byte_len = static_cast<uint32_t>(rw) * h * 4;
            xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, drawable, gc,
                          rw, h, dst_x, static_cast<int16_t>(dst_y + y), 0, use_depth,
                          byte_len, reinterpret_cast<const uint8_t*>(row_buf.data()));
        }
    }
    return true;
}

struct CachedGlyph {
    int advance_px_26_6 = 0;
    int left = 0;
    int top = 0;
    uint16_t w = 0;
    uint16_t h = 0;
    std::vector<uint8_t> cov;
};

struct FontRenderer::Impl {
    FT_Library lib = nullptr;
    FT_Face face = nullptr;
    int current_px_size = 0;
    mutable std::unordered_map<uint64_t, CachedGlyph> cache;

    const CachedGlyph* get_glyph(uint32_t cp, int px_size) {
        if (!face || px_size <= 0) return nullptr;
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(px_size)) << 32) | cp;
        auto it = cache.find(key);
        if (it != cache.end()) return &it->second;

        if (cache.size() > 4096) {
            cache.clear();
        }
        if (current_px_size != px_size) {
            FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px_size));
            current_px_size = px_size;
        }
        if (FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) return nullptr;

        FT_GlyphSlot g = face->glyph;
        CachedGlyph cg;
        cg.advance_px_26_6 = static_cast<int>(g->advance.x);
        cg.left = g->bitmap_left;
        cg.top = g->bitmap_top;
        cg.w = static_cast<uint16_t>(g->bitmap.width);
        cg.h = static_cast<uint16_t>(g->bitmap.rows);
        if (cg.w > 0 && cg.h > 0 && g->bitmap.buffer) {
            const int pitch = g->bitmap.pitch;
            const int abs_pitch = std::abs(pitch);
            if (g->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY && abs_pitch >= static_cast<int>(cg.w)) {
                cg.cov.resize(static_cast<size_t>(cg.w) * cg.h);
                for (uint16_t row = 0; row < cg.h; ++row) {
                    const uint8_t* src_row = (pitch >= 0)
                        ? (g->bitmap.buffer + static_cast<size_t>(row) * static_cast<size_t>(abs_pitch))
                        : (g->bitmap.buffer + static_cast<size_t>(cg.h - 1 - row) * static_cast<size_t>(abs_pitch));
                    std::memcpy(cg.cov.data() + static_cast<size_t>(row) * cg.w, src_row, cg.w);
                }
            } else if (g->bitmap.pixel_mode == FT_PIXEL_MODE_MONO &&
                       abs_pitch >= static_cast<int>((cg.w + 7u) / 8u)) {
                cg.cov.resize(static_cast<size_t>(cg.w) * cg.h, 0);
                for (uint16_t row = 0; row < cg.h; ++row) {
                    const uint8_t* src_row = (pitch >= 0)
                        ? (g->bitmap.buffer + static_cast<size_t>(row) * static_cast<size_t>(abs_pitch))
                        : (g->bitmap.buffer + static_cast<size_t>(cg.h - 1 - row) * static_cast<size_t>(abs_pitch));
                    uint8_t* dst_row = cg.cov.data() + static_cast<size_t>(row) * cg.w;
                    for (uint16_t col = 0; col < cg.w; ++col) {
                        dst_row[col] = (src_row[col >> 3] & (0x80u >> (col & 7u))) ? 255u : 0u;
                    }
                }
            } else {
                cg.w = 0;
                cg.h = 0;
            }
        }
        auto [ins_it, ok] = cache.emplace(key, std::move(cg));
        (void)ok;
        return &ins_it->second;
    }
};

FontRenderer::~FontRenderer() {
    if (impl_) {
        if (impl_->face) FT_Done_Face(impl_->face);
        if (impl_->lib) FT_Done_FreeType(impl_->lib);
        delete impl_;
        impl_ = nullptr;
    }
}

bool FontRenderer::init(bool bold) {
    const std::string path = resolve_font_path(bold);
    if (path.empty()) return false;

    impl_ = new Impl();
    if (FT_Init_FreeType(&impl_->lib) != 0) {
        delete impl_;
        impl_ = nullptr;
        return false;
    }
    if (FT_New_Face(impl_->lib, path.c_str(), 0, &impl_->face) != 0) {
        FT_Done_FreeType(impl_->lib);
        delete impl_;
        impl_ = nullptr;
        return false;
    }
    return true;
}

int FontRenderer::measure_text(const std::string& utf8, int px_size) const {
    if (!impl_ || !impl_->face || utf8.empty()) return 0;
    int width_26_6 = 0;
    size_t i = 0;
    while (i < utf8.size()) {
        const uint32_t cp = next_utf8_codepoint(utf8, i);
        if (const CachedGlyph* cg = impl_->get_glyph(cp, px_size)) {
            width_26_6 += cg->advance_px_26_6;
        }
    }
    return (width_26_6 + 32) >> 6;
}

std::string FontRenderer::ellipsize_text(const std::string& utf8, int px_size, int max_px) const {
    if (!impl_ || !impl_->face || utf8.empty() || max_px <= 0) return utf8;
    const int full_w = measure_text(utf8, px_size);
    if (full_w <= max_px) return utf8;

    const int dots_w = measure_text("...", px_size);
    const int budget_26_6 = std::max(0, (max_px - dots_w)) << 6;
    int width_26_6 = 0;
    size_t i = 0;
    size_t last_fit_byte = 0;
    while (i < utf8.size()) {
        const size_t prev_i = i;
        const uint32_t cp = next_utf8_codepoint(utf8, i);
        const CachedGlyph* cg = impl_->get_glyph(cp, px_size);
        const int adv = cg ? cg->advance_px_26_6 : 0;
        if (width_26_6 + adv > budget_26_6 && prev_i > 0) {
            break;
        }
        width_26_6 += adv;
        last_fit_byte = i;
    }
    std::string prefix = utf8.substr(0, last_fit_byte);
    while (!prefix.empty() && prefix.back() == ' ') {
        prefix.pop_back();
    }
    return prefix + "...";
}

std::vector<std::string> FontRenderer::wrap_text_lines(const std::string& utf8, int px_size,
                                                     int max_px, int max_lines) const {
    std::vector<std::string> lines;
    if (utf8.empty() || max_lines <= 0) return lines;

    // Normalize line breaks into paragraphs (strip \r, split on \n)
    std::vector<std::string> paragraphs;
    size_t pstart = 0;
    while (pstart <= utf8.size()) {
        size_t nl = utf8.find('\n', pstart);
        std::string para = (nl == std::string::npos)
            ? utf8.substr(pstart)
            : utf8.substr(pstart, nl - pstart);
        para.erase(std::remove(para.begin(), para.end(), '\r'), para.end());
        paragraphs.push_back(std::move(para));
        if (nl == std::string::npos) break;
        pstart = nl + 1;
    }

    if (max_lines == 1) {
        std::string flat;
        for (const auto& p : paragraphs) {
            if (!p.empty()) {
                if (!flat.empty()) flat.push_back(' ');
                flat += p;
            }
        }
        if (!flat.empty()) lines.push_back(ellipsize_text(flat, px_size, max_px));
        return lines;
    }

    for (size_t pi = 0; pi < paragraphs.size() && static_cast<int>(lines.size()) < max_lines; ++pi) {
        const std::string& para = paragraphs[pi];
        std::vector<std::string> words;
        size_t pos = 0;
        while (pos < para.size()) {
            while (pos < para.size() && (para[pos] == ' ' || para[pos] == '\t')) ++pos;
            if (pos >= para.size()) break;
            const size_t start = pos;
            while (pos < para.size() && para[pos] != ' ' && para[pos] != '\t') ++pos;
            words.push_back(para.substr(start, pos - start));
        }
        if (words.empty()) continue;

        std::string cur;
        size_t wi = 0;
        while (wi < words.size() && static_cast<int>(lines.size()) < max_lines - 1) {
            const std::string cand = cur.empty() ? words[wi] : (cur + " " + words[wi]);
            if (measure_text(cand, px_size) <= max_px) {
                cur = cand;
                ++wi;
            } else if (cur.empty()) {
                lines.push_back(ellipsize_text(words[wi], px_size, max_px));
                ++wi;
            } else {
                lines.push_back(cur);
                cur.clear();
            }
        }
        if (!cur.empty() && static_cast<int>(lines.size()) < max_lines - 1) {
            lines.push_back(cur);
            cur.clear();
        }
        if (wi < words.size() && static_cast<int>(lines.size()) == max_lines - 1) {
            std::string rem = cur;
            for (size_t j = wi; j < words.size(); ++j) {
                if (!rem.empty()) rem.push_back(' ');
                rem += words[j];
            }
            for (size_t pj = pi + 1; pj < paragraphs.size(); ++pj) {
                if (!paragraphs[pj].empty()) {
                    if (!rem.empty()) rem.push_back(' ');
                    rem += paragraphs[pj];
                }
            }
            if (!rem.empty()) {
                lines.push_back(ellipsize_text(rem, px_size, max_px));
            }
            break;
        }
    }
    return lines;
}

void FontRenderer::draw_text(ImageBuffer& target, int x, int baseline_y, const std::string& utf8,
                             int px_size, uint32_t rgb) const {
    if (!impl_ || !impl_->face || utf8.empty() || target.pixels.empty()) return;

    const uint32_t sr = (rgb >> 16) & 0xFF;
    const uint32_t sg = (rgb >> 8) & 0xFF;
    const uint32_t sb = rgb & 0xFF;
    const int tw = static_cast<int>(target.width);
    const int th = static_cast<int>(target.height);

    int pen_x = x << 6;
    size_t i = 0;
    while (i < utf8.size()) {
        const uint32_t cp = next_utf8_codepoint(utf8, i);
        const CachedGlyph* cg = impl_->get_glyph(cp, px_size);
        if (!cg) continue;

        const int gx = (pen_x >> 6) + cg->left;
        const int gy = baseline_y - cg->top;
        pen_x += cg->advance_px_26_6;

        if (cg->w == 0 || cg->h == 0) continue;
        const int rx0 = std::max(0, gx);
        const int ry0 = std::max(0, gy);
        const int rx1 = std::min(tw, gx + static_cast<int>(cg->w));
        const int ry1 = std::min(th, gy + static_cast<int>(cg->h));
        if (rx0 >= rx1 || ry0 >= ry1) continue;

        for (int py = ry0; py < ry1; ++py) {
            const uint8_t* cov_row = cg->cov.data() + static_cast<size_t>(py - gy) * cg->w;
            uint32_t* dst_row = target.pixels.data() + static_cast<size_t>(py) * tw;
            for (int px = rx0; px < rx1; ++px) {
                const uint32_t cov = cov_row[px - gx];
                if (cov == 0) continue;
                if (cov == 255) {
                    dst_row[px] = rgb & 0x00FFFFFF;
                    continue;
                }
                const uint32_t dst = dst_row[px];
                const uint32_t inv = 255u - cov;
                const uint32_t r = (sr * cov + ((dst >> 16) & 0xFF) * inv + 128u) >> 8;
                const uint32_t g = (sg * cov + ((dst >> 8) & 0xFF) * inv + 128u) >> 8;
                const uint32_t b = (sb * cov + (dst & 0xFF) * inv + 128u) >> 8;
                dst_row[px] = (r << 16) | (g << 8) | b;
            }
        }
    }
}

void blend_pixel(ImageBuffer& buf, int x, int y, uint32_t rgb, float alpha) {
    if (x < 0 || y < 0 || x >= buf.width || y >= buf.height || alpha <= 0.0f) return;
    const uint32_t a256 = static_cast<uint32_t>(std::min(1.0f, alpha) * 256.0f + 0.5f);
    if (a256 == 0) return;
    const size_t idx = static_cast<size_t>(y) * buf.width + static_cast<size_t>(x);
    if (a256 >= 256) {
        buf.pixels[idx] = rgb & 0x00FFFFFF;
        return;
    }

    const uint32_t dst = buf.pixels[idx];
    const uint32_t inv = 256u - a256;
    const uint32_t sr = (rgb >> 16) & 0xFF;
    const uint32_t sg = (rgb >> 8) & 0xFF;
    const uint32_t sb = rgb & 0xFF;

    const uint32_t r = (sr * a256 + ((dst >> 16) & 0xFF) * inv + 128u) >> 8;
    const uint32_t g = (sg * a256 + ((dst >> 8) & 0xFF) * inv + 128u) >> 8;
    const uint32_t b = (sb * a256 + (dst & 0xFF) * inv + 128u) >> 8;
    buf.pixels[idx] = (r << 16) | (g << 8) | b;
}

void fill_rect_alpha(ImageBuffer& buf, int x, int y, int w, int h, uint32_t rgb, float alpha) {
    if (alpha <= 0.0f || buf.pixels.empty()) return;
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min<int>(buf.width, x + w);
    const int y1 = std::min<int>(buf.height, y + h);
    if (x0 >= x1 || y0 >= y1) return;

    const uint32_t a256 = static_cast<uint32_t>(std::min(1.0f, alpha) * 256.0f + 0.5f);
    if (a256 == 0) return;
    const uint32_t solid = rgb & 0x00FFFFFF;

    if (a256 >= 256) {
        for (int py = y0; py < y1; ++py) {
            std::fill_n(buf.pixels.data() + static_cast<size_t>(py) * buf.width + x0,
                        x1 - x0, solid);
        }
        return;
    }

    const uint32_t inv = 256u - a256;
    const uint32_t sr_a = ((rgb >> 16) & 0xFF) * a256;
    const uint32_t sg_a = ((rgb >> 8) & 0xFF) * a256;
    const uint32_t sb_a = (rgb & 0xFF) * a256;
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = buf.pixels.data() + static_cast<size_t>(py) * buf.width;
        for (int px = x0; px < x1; ++px) {
            const uint32_t dst = row[px];
            const uint32_t r = (sr_a + ((dst >> 16) & 0xFF) * inv + 128u) >> 8;
            const uint32_t g = (sg_a + ((dst >> 8) & 0xFF) * inv + 128u) >> 8;
            const uint32_t b = (sb_a + (dst & 0xFF) * inv + 128u) >> 8;
            row[px] = (r << 16) | (g << 8) | b;
        }
    }
}

void fill_rounded_rect_aa(ImageBuffer& buf, float x, float y, float w, float h,
                          float radius, uint32_t rgb, float alpha) {
    if (w <= 0.0f || h <= 0.0f || alpha <= 0.0f || buf.pixels.empty()) return;
    alpha = std::min(1.0f, alpha);
    const float r = std::max(0.0f, std::min({radius, w * 0.5f, h * 0.5f}));
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float hx = w * 0.5f - r;
    const float hy = h * 0.5f - r;

    const int x0 = std::max(0, static_cast<int>(std::floor(x - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(y - 1.0f)));
    const int x1 = std::min<int>(buf.width, static_cast<int>(std::ceil(x + w + 1.0f)));
    const int y1 = std::min<int>(buf.height, static_cast<int>(std::ceil(y + h + 1.0f)));
    if (x0 >= x1 || y0 >= y1) return;

    const int ix0 = std::clamp(static_cast<int>(std::ceil(x + 0.5f)), x0, x1);
    const int ix1 = std::clamp(static_cast<int>(std::floor(x + w - 0.5f)), ix0, x1);
    const int iy0 = std::clamp(static_cast<int>(std::ceil(y + 0.5f)), y0, y1);
    const int iy1 = std::clamp(static_cast<int>(std::floor(y + h - 0.5f)), iy0, y1);
    const int cx0 = std::clamp(static_cast<int>(std::ceil(x + r + 0.5f)), ix0, ix1);
    const int cx1 = std::clamp(static_cast<int>(std::floor(x + w - r - 0.5f)), cx0, ix1);
    const int cy0 = std::clamp(static_cast<int>(std::ceil(y + r + 0.5f)), iy0, iy1);
    const int cy1 = std::clamp(static_cast<int>(std::floor(y + h - r - 0.5f)), cy0, iy1);

    const uint32_t a256 = static_cast<uint32_t>(alpha * 256.0f + 0.5f);
    const uint32_t solid = rgb & 0x00FFFFFF;
    const uint32_t inv = 256u - std::min<uint32_t>(256u, a256);
    const uint32_t sr_a = ((rgb >> 16) & 0xFF) * std::min<uint32_t>(256u, a256);
    const uint32_t sg_a = ((rgb >> 8) & 0xFF) * std::min<uint32_t>(256u, a256);
    const uint32_t sb_a = (rgb & 0xFF) * std::min<uint32_t>(256u, a256);

    auto fill_solid_span = [&](uint32_t* row, int sx, int ex) {
        if (sx >= ex) return;
        if (a256 >= 256u) {
            std::fill_n(row + sx, ex - sx, solid);
        } else {
            for (int px = sx; px < ex; ++px) {
                const uint32_t dst = row[px];
                const uint32_t r_o = (sr_a + ((dst >> 16) & 0xFF) * inv + 128u) >> 8;
                const uint32_t g_o = (sg_a + ((dst >> 8) & 0xFF) * inv + 128u) >> 8;
                const uint32_t b_o = (sb_a + (dst & 0xFF) * inv + 128u) >> 8;
                row[px] = (r_o << 16) | (g_o << 8) | b_o;
            }
        }
    };

    auto eval_sdf_span = [&](uint32_t* row, float ady, int sx, int ex) {
        const float dy = std::max(0.0f, ady - hy);
        const float dy2 = dy * dy;
        for (int px = sx; px < ex; ++px) {
            const float dx = std::max(0.0f, std::fabs((px + 0.5f) - cx) - hx);
            const float dist = std::sqrt(dx * dx + dy2) - r;
            const float cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
            if (cov > 0.0f) {
                const uint32_t ca = static_cast<uint32_t>(alpha * cov * 256.0f + 0.5f);
                if (ca >= 256u) {
                    row[px] = solid;
                } else if (ca > 0u) {
                    const uint32_t dst = row[px];
                    const uint32_t cinv = 256u - ca;
                    const uint32_t r_o = (((rgb >> 16) & 0xFF) * ca + ((dst >> 16) & 0xFF) * cinv + 128u) >> 8;
                    const uint32_t g_o = (((rgb >> 8) & 0xFF) * ca + ((dst >> 8) & 0xFF) * cinv + 128u) >> 8;
                    const uint32_t b_o = ((rgb & 0xFF) * ca + (dst & 0xFF) * cinv + 128u) >> 8;
                    row[px] = (r_o << 16) | (g_o << 8) | b_o;
                }
            }
        }
    };

    for (int py = y0; py < y1; ++py) {
        uint32_t* row = buf.pixels.data() + static_cast<size_t>(py) * buf.width;
        const float ady = std::fabs((py + 0.5f) - cy);
        if (py >= cy0 && py < cy1) {
            eval_sdf_span(row, ady, x0, ix0);
            fill_solid_span(row, ix0, ix1);
            eval_sdf_span(row, ady, ix1, x1);
        } else if (py >= iy0 && py < iy1) {
            eval_sdf_span(row, ady, x0, cx0);
            fill_solid_span(row, cx0, cx1);
            eval_sdf_span(row, ady, cx1, x1);
        } else {
            eval_sdf_span(row, ady, x0, x1);
        }
    }
}

void stroke_rounded_rect_aa(ImageBuffer& buf, float x, float y, float w, float h,
                            float radius, float thickness, uint32_t rgb, float alpha) {
    if (w <= 0.0f || h <= 0.0f || thickness <= 0.0f || alpha <= 0.0f || buf.pixels.empty()) return;
    alpha = std::min(1.0f, alpha);
    const float r = std::max(0.0f, std::min({radius, w * 0.5f, h * 0.5f}));
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float hx = w * 0.5f - r;
    const float hy = h * 0.5f - r;
    const float half_t = thickness * 0.5f;

    const int x0 = std::max(0, static_cast<int>(std::floor(x - half_t - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(y - half_t - 1.0f)));
    const int x1 = std::min<int>(buf.width, static_cast<int>(std::ceil(x + w + half_t + 1.0f)));
    const int y1 = std::min<int>(buf.height, static_cast<int>(std::ceil(y + h + half_t + 1.0f)));
    if (x0 >= x1 || y0 >= y1) return;

    // Safe hollow interior skip bounds (both band-wise and corner-wise)
    const int hole_iy0 = std::clamp(static_cast<int>(std::ceil(y + half_t + 1.2f)), y0, y1);
    const int hole_iy1 = std::clamp(static_cast<int>(std::floor(y + h - half_t - 1.2f)), hole_iy0, y1);
    const int hole_cy0 = std::clamp(static_cast<int>(std::ceil(y + r + half_t + 1.2f)), y0, y1);
    const int hole_cy1 = std::clamp(static_cast<int>(std::floor(y + h - r - half_t - 1.2f)), hole_cy0, y1);
    const int hole_ix0 = std::clamp(static_cast<int>(std::ceil(x + half_t + 1.2f)), x0, x1);
    const int hole_ix1 = std::clamp(static_cast<int>(std::floor(x + w - half_t - 1.2f)), hole_ix0, x1);
    const int hole_cx0 = std::clamp(static_cast<int>(std::ceil(x + r + half_t + 1.2f)), x0, x1);
    const int hole_cx1 = std::clamp(static_cast<int>(std::floor(x + w - r - half_t - 1.2f)), hole_cx0, x1);

    for (int py = y0; py < y1; ++py) {
        const float py_d = std::fabs((py + 0.5f) - cy) - hy;
        int skip_x0 = 0;
        int skip_x1 = 0;
        if (py >= hole_cy0 && py < hole_cy1) {
            skip_x0 = hole_ix0;
            skip_x1 = hole_ix1;
        } else if (py >= hole_iy0 && py < hole_iy1) {
            skip_x0 = hole_cx0;
            skip_x1 = hole_cx1;
        }

        auto eval_range = [&](int sx, int ex) {
            for (int px = sx; px < ex; ++px) {
                const float px_d = std::fabs((px + 0.5f) - cx) - hx;
                const float out_dx = std::max(0.0f, px_d);
                const float out_dy = std::max(0.0f, py_d);
                const float out_d = std::sqrt(out_dx * out_dx + out_dy * out_dy);
                const float in_d = std::min(0.0f, std::max(px_d, py_d));
                const float sdf = out_d + in_d - r;
                const float d = std::fabs(sdf) - half_t;
                const float cov = std::clamp(0.5f - d, 0.0f, 1.0f);
                if (cov > 0.0f) {
                    blend_pixel(buf, px, py, rgb, alpha * cov);
                }
            }
        };

        if (skip_x1 > skip_x0) {
            eval_range(x0, skip_x0);
            eval_range(skip_x1, x1);
        } else {
            eval_range(x0, x1);
        }
    }
}

void fill_circle_aa(ImageBuffer& buf, float cx, float cy, float r, uint32_t rgb, float alpha) {
    if (alpha <= 0.0f || r <= 0.0f || buf.pixels.empty()) return;
    alpha = std::min(1.0f, alpha);
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - 1.0f)));
    const int x1 = std::min<int>(buf.width, static_cast<int>(std::ceil(cx + r + 1.0f)));
    const int y1 = std::min<int>(buf.height, static_cast<int>(std::ceil(cy + r + 1.0f)));
    if (x0 >= x1 || y0 >= y1) return;

    const float r_in = std::max(0.0f, r - 0.5f);
    const float r_out = r + 0.5f;
    const float r_in2 = (r > 0.5f) ? (r_in * r_in) : -1.0f;
    const float r_out2 = r_out * r_out;

    const uint32_t a256 = static_cast<uint32_t>(alpha * 256.0f + 0.5f);
    if (a256 == 0) return;
    const uint32_t solid = rgb & 0x00FFFFFFu;
    const uint32_t sr = (rgb >> 16) & 0xFFu;
    const uint32_t sg = (rgb >> 8) & 0xFFu;
    const uint32_t sb = rgb & 0xFFu;
    const uint32_t sr_a = sr * std::min<uint32_t>(256u, a256);
    const uint32_t sg_a = sg * std::min<uint32_t>(256u, a256);
    const uint32_t sb_a = sb * std::min<uint32_t>(256u, a256);
    const uint32_t inv_a = 256u - std::min<uint32_t>(256u, a256);

    for (int py = y0; py < y1; ++py) {
        const float dy = (py + 0.5f) - cy;
        const float dy2 = dy * dy;
        uint32_t* row = buf.pixels.data() + static_cast<size_t>(py) * buf.width;
        for (int px = x0; px < x1; ++px) {
            const float dx = (px + 0.5f) - cx;
            const float d2 = dx * dx + dy2;
            if (d2 >= r_out2) continue;
            if (d2 <= r_in2) {
                if (a256 >= 256u) {
                    row[px] = solid;
                } else {
                    const uint32_t dst = row[px];
                    const uint32_t r_o = (sr_a + ((dst >> 16) & 0xFFu) * inv_a + 128u) >> 8;
                    const uint32_t g_o = (sg_a + ((dst >> 8) & 0xFFu) * inv_a + 128u) >> 8;
                    const uint32_t b_o = (sb_a + (dst & 0xFFu) * inv_a + 128u) >> 8;
                    row[px] = (r_o << 16) | (g_o << 8) | b_o;
                }
                continue;
            }
            const float cov = std::clamp(0.5f - (std::sqrt(d2) - r), 0.0f, 1.0f);
            if (cov <= 0.0f) continue;
            const uint32_t ca = static_cast<uint32_t>(alpha * cov * 256.0f + 0.5f);
            if (ca >= 256u) {
                row[px] = solid;
            } else if (ca > 0u) {
                const uint32_t dst = row[px];
                const uint32_t cinv = 256u - ca;
                const uint32_t r_o = (sr * ca + ((dst >> 16) & 0xFFu) * cinv + 128u) >> 8;
                const uint32_t g_o = (sg * ca + ((dst >> 8) & 0xFFu) * cinv + 128u) >> 8;
                const uint32_t b_o = (sb * ca + (dst & 0xFFu) * cinv + 128u) >> 8;
                row[px] = (r_o << 16) | (g_o << 8) | b_o;
            }
        }
    }
}

void stroke_circle_aa(ImageBuffer& buf, float cx, float cy, float r, float thickness,
                      uint32_t rgb, float alpha) {
    const float half_t = thickness * 0.5f;
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - half_t - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - half_t - 1.0f)));
    const int x1 = std::min<int>(buf.width, static_cast<int>(std::ceil(cx + r + half_t + 1.0f)));
    const int y1 = std::min<int>(buf.height, static_cast<int>(std::ceil(cy + r + half_t + 1.0f)));

    for (int py = y0; py < y1; ++py) {
        const float dy = (py + 0.5f) - cy;
        for (int px = x0; px < x1; ++px) {
            const float dx = (px + 0.5f) - cx;
            const float d = std::fabs(std::sqrt(dx * dx + dy * dy) - r) - half_t;
            const float cov = std::clamp(0.5f - d, 0.0f, 1.0f);
            if (cov > 0.0f) {
                blend_pixel(buf, px, py, rgb, alpha * cov);
            }
        }
    }
}

void draw_line_aa(ImageBuffer& buf, float x0, float y0, float x1, float y1,
                  float thickness, uint32_t rgb, float alpha) {
    const float half_t = thickness * 0.5f;
    const int min_x = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - half_t - 1.0f)));
    const int min_y = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - half_t - 1.0f)));
    const int max_x = std::min<int>(buf.width, static_cast<int>(std::ceil(std::max(x0, x1) + half_t + 1.0f)));
    const int max_y = std::min<int>(buf.height, static_cast<int>(std::ceil(std::max(y0, y1) + half_t + 1.0f)));

    const float vx = x1 - x0;
    const float vy = y1 - y0;
    const float len2 = vx * vx + vy * vy;

    for (int py = min_y; py < max_y; ++py) {
        const float wy = (py + 0.5f) - y0;
        for (int px = min_x; px < max_x; ++px) {
            const float wx = (px + 0.5f) - x0;
            const float t = (len2 > 1e-5f) ? std::clamp((wx * vx + wy * vy) / len2, 0.0f, 1.0f) : 0.0f;
            const float dx = wx - t * vx;
            const float dy = wy - t * vy;
            const float dist = std::sqrt(dx * dx + dy * dy) - half_t;
            const float cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
            if (cov > 0.0f) {
                blend_pixel(buf, px, py, rgb, alpha * cov);
            }
        }
    }
}

void draw_arc_aa(ImageBuffer& buf, float cx, float cy, float r,
                 float start_deg, float end_deg, float thickness,
                 uint32_t rgb, float alpha) {
    constexpr float kDegToRad = 3.14159265f / 180.0f;
    const float half_t = thickness * 0.5f;
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - half_t - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - half_t - 1.0f)));
    const int x1 = std::min<int>(buf.width, static_cast<int>(std::ceil(cx + r + half_t + 1.0f)));
    const int y1 = std::min<int>(buf.height, static_cast<int>(std::ceil(cy + r + half_t + 1.0f)));

    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float dx = (px + 0.5f) - cx;
            const float dy = (py + 0.5f) - cy;
            const float d = std::fabs(std::sqrt(dx * dx + dy * dy) - r) - half_t;
            const float cov = std::clamp(0.5f - d, 0.0f, 1.0f);
            if (cov <= 0.0f) continue;

            float deg = std::atan2(dy, dx) / kDegToRad;
            while (deg < start_deg) deg += 360.0f;
            if (deg >= start_deg && deg <= end_deg) {
                blend_pixel(buf, px, py, rgb, alpha * cov);
            }
        }
    }
}

void blit_rounded_image(ImageBuffer& dst, const ImageBuffer& src, int dst_x, int dst_y,
                        float radius) {
    if (src.width == 0 || src.height == 0 ||
        src.pixels.size() < static_cast<size_t>(src.width) * src.height ||
        dst.pixels.empty()) {
        return;
    }

    const int sw = static_cast<int>(src.width);
    const int sh = static_cast<int>(src.height);
    const int x0 = std::max(0, dst_x);
    const int y0 = std::max(0, dst_y);
    const int x1 = std::min<int>(dst.width, dst_x + sw);
    const int y1 = std::min<int>(dst.height, dst_y + sh);
    if (x0 >= x1 || y0 >= y1) return;

    const float r = std::max(0.0f, std::min({radius, sw * 0.5f, sh * 0.5f}));
    const int ri = static_cast<int>(std::ceil(r + 0.5f));
    const float hcw = sw * 0.5f;
    const float hch = sh * 0.5f;
    const float hx = hcw - r;
    const float hy = hch - r;

    for (int dy = y0; dy < y1; ++dy) {
        const int py = dy - dst_y;
        const uint32_t* srow = src.pixels.data() + static_cast<size_t>(py) * sw;
        uint32_t* drow = dst.pixels.data() + static_cast<size_t>(dy) * dst.width;

        if (r <= 0.0f || (py >= ri && py < sh - ri)) {
            std::copy_n(srow + (x0 - dst_x), x1 - x0, drow + x0);
            continue;
        }

        const int mid_x0 = std::max(x0, dst_x + ri);
        const int mid_x1 = std::min(x1, dst_x + sw - ri);
        const float fdy = std::max(0.0f, std::fabs((py + 0.5f) - hch) - hy);
        const float fdy2 = fdy * fdy;

        auto blend_corner_px = [&](int dx) {
            const int px = dx - dst_x;
            const float fdx = std::max(0.0f, std::fabs((px + 0.5f) - hcw) - hx);
            const float dist = std::sqrt(fdx * fdx + fdy2) - r;
            if (dist > 0.5f) return;
            const uint32_t sc = srow[px];
            if (dist <= -0.5f) {
                drow[dx] = sc;
                return;
            }
            const uint32_t cov = static_cast<uint32_t>(std::clamp(0.5f - dist, 0.0f, 1.0f) * 256.0f + 0.5f);
            const uint32_t inv = 256u - cov;
            const uint32_t dc = drow[dx];
            const uint32_t r_o = (((sc >> 16) & 0xFF) * cov + ((dc >> 16) & 0xFF) * inv + 128u) >> 8;
            const uint32_t g_o = (((sc >> 8) & 0xFF) * cov + ((dc >> 8) & 0xFF) * inv + 128u) >> 8;
            const uint32_t b_o = ((sc & 0xFF) * cov + (dc & 0xFF) * inv + 128u) >> 8;
            drow[dx] = (r_o << 16) | (g_o << 8) | b_o;
        };

        for (int dx = x0; dx < std::min(x1, mid_x0); ++dx) blend_corner_px(dx);
        if (mid_x1 > mid_x0) {
            std::copy_n(srow + (mid_x0 - dst_x), mid_x1 - mid_x0, drow + mid_x0);
        }
        for (int dx = std::max(x0, mid_x1); dx < x1; ++dx) blend_corner_px(dx);
    }
}

ImageBuffer make_blurred_backdrop(const std::string& wp_path, uint16_t width, uint16_t height,
                                  uint32_t tint_rgb, float tint_alpha) {
    ImageBuffer out;
    out.width = width;
    out.height = height;
    out.pixels.resize(static_cast<size_t>(width) * height, tint_rgb & 0x00FFFFFF);
    if (width == 0 || height == 0) return out;

    const uint16_t sw = static_cast<uint16_t>(std::max<int>(64, width / 8));
    const uint16_t sh = static_cast<uint16_t>(std::max<int>(36, height / 8));
    ImageBuffer small = load_image_cover_scaled(wp_path, sw, sh);

    if (small.pixels.size() == static_cast<size_t>(sw) * sh) {
        // 3-pass separable box blur (radius = 3) at downsampled resolution
        std::vector<uint32_t> tmp(static_cast<size_t>(sw) * sh);
        constexpr int kRad = 3;
        constexpr int kSpan = 2 * kRad + 1;
        for (int pass = 0; pass < 3; ++pass) {
            for (int y = 0; y < sh; ++y) {
                const uint32_t* srow = small.pixels.data() + static_cast<size_t>(y) * sw;
                uint32_t* drow = tmp.data() + static_cast<size_t>(y) * sw;
                for (int x = 0; x < sw; ++x) {
                    uint32_t rs = 0, gs = 0, bs = 0;
                    for (int k = -kRad; k <= kRad; ++k) {
                        const int sx = std::clamp(x + k, 0, sw - 1);
                        const uint32_t p = srow[sx];
                        rs += (p >> 16) & 0xFF;
                        gs += (p >> 8) & 0xFF;
                        bs += p & 0xFF;
                    }
                    drow[x] = ((rs / kSpan) << 16) | ((gs / kSpan) << 8) | (bs / kSpan);
                }
            }
            for (int y = 0; y < sh; ++y) {
                uint32_t* drow = small.pixels.data() + static_cast<size_t>(y) * sw;
                for (int x = 0; x < sw; ++x) {
                    uint32_t rs = 0, gs = 0, bs = 0;
                    for (int k = -kRad; k <= kRad; ++k) {
                        const int sy = std::clamp(y + k, 0, sh - 1);
                        const uint32_t p = tmp[static_cast<size_t>(sy) * sw + x];
                        rs += (p >> 16) & 0xFF;
                        gs += (p >> 8) & 0xFF;
                        bs += p & 0xFF;
                    }
                    drow[x] = ((rs / kSpan) << 16) | ((gs / kSpan) << 8) | (bs / kSpan);
                }
            }
        }

        const int ta_fp = static_cast<int>(std::clamp(tint_alpha, 0.0f, 1.0f) * 256.0f + 0.5f);
        const int inv_fp = 256 - ta_fp;
        const int tr_a = static_cast<int>((tint_rgb >> 16) & 0xFF) * ta_fp;
        const int tg_a = static_cast<int>((tint_rgb >> 8) & 0xFF) * ta_fp;
        const int tb_a = static_cast<int>(tint_rgb & 0xFF) * ta_fp;
        const float cx = width * 0.5f;
        const float cy = height * 0.5f;
        const float inv_r2 = 1.0f / std::max(1.0f, cx * cx + cy * cy);

        std::vector<int> x0s(width), x1s(width), wx_fp(width), inv_wx_fp(width);
        std::vector<float> vx2(width);
        for (uint16_t x = 0; x < width; ++x) {
            const float fx = std::clamp(((x + 0.5f) * sw) / width - 0.5f, 0.0f, static_cast<float>(sw - 1));
            const int x0 = static_cast<int>(fx);
            const int x1 = std::min(x0 + 1, sw - 1);
            const int wxf = static_cast<int>((fx - x0) * 256.0f + 0.5f);
            x0s[x] = x0;
            x1s[x] = x1;
            wx_fp[x] = wxf;
            inv_wx_fp[x] = 256 - wxf;
            const float vx = static_cast<float>(x) - cx;
            vx2[x] = vx * vx;
        }

        for (uint16_t y = 0; y < height; ++y) {
            const float fy = std::clamp(((y + 0.5f) * sh) / height - 0.5f, 0.0f, static_cast<float>(sh - 1));
            const int y0 = static_cast<int>(fy);
            const int y1 = std::min(y0 + 1, sh - 1);
            const int wyf = static_cast<int>((fy - y0) * 256.0f + 0.5f);
            const int inv_wyf = 256 - wyf;
            const float vy = static_cast<float>(y) - cy;
            const float vy2 = vy * vy;
            uint32_t* drow = out.pixels.data() + static_cast<size_t>(y) * width;
            const uint32_t* srow0 = small.pixels.data() + static_cast<size_t>(y0) * sw;
            const uint32_t* srow1 = small.pixels.data() + static_cast<size_t>(y1) * sw;

            for (uint16_t x = 0; x < width; ++x) {
                const int x0 = x0s[x];
                const int x1 = x1s[x];
                const int wxf = wx_fp[x];
                const int iwxf = inv_wx_fp[x];

                const int w00 = iwxf * inv_wyf;
                const int w10 = wxf * inv_wyf;
                const int w01 = iwxf * wyf;
                const int w11 = wxf * wyf;

                const uint32_t p00 = srow0[x0];
                const uint32_t p10 = srow0[x1];
                const uint32_t p01 = srow1[x0];
                const uint32_t p11 = srow1[x1];

                const int sr = (((p00 >> 16) & 0xFFu) * w00 + ((p10 >> 16) & 0xFFu) * w10 +
                                ((p01 >> 16) & 0xFFu) * w01 + ((p11 >> 16) & 0xFFu) * w11) >> 16;
                const int sg = (((p00 >> 8) & 0xFFu) * w00 + ((p10 >> 8) & 0xFFu) * w10 +
                                ((p01 >> 8) & 0xFFu) * w01 + ((p11 >> 8) & 0xFFu) * w11) >> 16;
                const int sb = ((p00 & 0xFFu) * w00 + (p10 & 0xFFu) * w10 +
                                (p01 & 0xFFu) * w01 + (p11 & 0xFFu) * w11) >> 16;

                const int tr_m = (sr * inv_fp + tr_a) >> 8;
                const int tg_m = (sg * inv_fp + tg_a) >> 8;
                const int tb_m = (sb * inv_fp + tb_a) >> 8;

                const float d2 = (vx2[x] + vy2) * inv_r2;
                const int vig_fp = 256 - static_cast<int>(61.44f * (d2 >= 1.0f ? 1.0f : d2));

                const uint32_t r = static_cast<uint32_t>(std::clamp((tr_m * vig_fp) >> 8, 0, 255));
                const uint32_t g = static_cast<uint32_t>(std::clamp((tg_m * vig_fp) >> 8, 0, 255));
                const uint32_t b = static_cast<uint32_t>(std::clamp((tb_m * vig_fp) >> 8, 0, 255));
                drow[x] = (r << 16) | (g << 8) | b;
            }
        }
        return out;
    }

    // Fallback subtle dark radial/vertical gradient if wallpaper unavailable
    for (uint16_t y = 0; y < height; ++y) {
        const float t = static_cast<float>(y) / std::max<uint16_t>(1, height - 1);
        const uint32_t r = static_cast<uint32_t>(14 + 10 * (1.0f - t));
        const uint32_t g = static_cast<uint32_t>(19 + 14 * (1.0f - t));
        const uint32_t b = static_cast<uint32_t>(32 + 18 * (1.0f - t));
        std::fill_n(out.pixels.data() + static_cast<size_t>(y) * width, width,
                    (r << 16) | (g << 8) | b);
    }
    return out;
}

} // namespace lunar
