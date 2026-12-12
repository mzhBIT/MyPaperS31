#include "ui/SystemFont.h"
#include "ui/EmbeddedFont.h"
#include "renderer/TextRenderer.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <strings.h>
#include <nvs.h>
#include <esp_timer.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <new>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace {
constexpr const char *NVS_NS = "system_font";
bool initialized = false;
int size_px = system_font::default_size;
std::string selected_path = embedded_font::path;
uint32_t revision = 0;
SemaphoreHandle_t mutex = nullptr;
struct Lock {
    Lock() {
        if (!mutex) mutex = xSemaphoreCreateRecursiveMutex();
        if (mutex) xSemaphoreTakeRecursive(mutex, portMAX_DELAY);
    }
    ~Lock() { if (mutex) xSemaphoreGiveRecursive(mutex); }
};
// Independent FreeType caches: no reader/prefetch state is borrowed.
struct Bank {
    uint32_t last_used = 0;
    int px = 0;
    uint32_t revision = UINT32_MAX;
    TextRenderer primary, builtin, fallback;
    bool primary_ok = false, builtin_ok = false, fallback_ok = false;
    int64_t retry_faces_at = 0;
    int64_t retry_fallback_at = 0;
    void clear() {
        primary.end(); builtin.end(); fallback.end();
        px = 0; revision = UINT32_MAX; last_used = 0;
        primary_ok = builtin_ok = fallback_ok = false;
        retry_faces_at = retry_fallback_at = 0;
    }
};
// Twelve banks retain the normal working set; at most 24 SD faces leave
// eight FAT handles for other I/O.
constexpr size_t bank_count = 12;
#if CONFIG_IDF_TARGET_ESP32S31
constexpr size_t hot_bank_count = 2;
std::array<Bank, hot_bank_count> hot_banks;
std::array<Bank, bank_count - hot_bank_count> *external_banks = nullptr;
int64_t retry_external_banks_at = 0;

void ensure_external_banks()
{
    if (external_banks || esp_timer_get_time() < retry_external_banks_at) return;
    void *memory = heap_caps_malloc(sizeof(*external_banks), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory) external_banks = new (memory) std::array<Bank, bank_count - hot_bank_count>{};
    else retry_external_banks_at = esp_timer_get_time() + 2000000;
}
Bank *bank_at(size_t i)
{
    if (i < hot_bank_count) return &hot_banks[i];
    return external_banks ? &(*external_banks)[i - hot_bank_count] : nullptr;
}
#else
std::array<Bank, bank_count> banks;
Bank *bank_at(size_t i) { return &banks[i]; }
#endif
uint32_t bank_tick = 0;
constexpr size_t UI_GLYPH_POOL_BUDGET = 768 * 1024;
constexpr int UI_GLYPH_POOL_INITIAL = 8 * 1024;
constexpr int64_t FONT_OPEN_RETRY_US = 2 * 1000 * 1000;
size_t pool_bytes() {
    size_t total=0;
    for (size_t i = 0; i < bank_count; ++i) {
        const auto *b = bank_at(i);
        if (!b) continue;
        total += b->primary.stats().glyph_pool_capacity + b->builtin.stats().glyph_pool_capacity +
                 b->fallback.stats().glyph_pool_capacity;
    }
    return total;
}
bool make_pool_room(void *owner, size_t extra) {
    while (pool_bytes()+extra > UI_GLYPH_POOL_BUDGET) {
        Bank *oldest=nullptr;
        for (size_t i = 0; i < bank_count; ++i) {
            auto *b = bank_at(i);
            if (!b || b == owner || !b->px) continue;
            if (!oldest || b->last_used < oldest->last_used) oldest = b;
        }
        if (!oldest) return false;
        oldest->clear(); // Also releases FreeType data and shared file references.
    }
    return true;
}
bool font_file(const std::string &path) {
    const char *ext = strrchr(path.c_str(), '.');
    struct stat st = {};
    return path.compare(0, 14, "/sdcard/fonts/") == 0 &&
        path.find("/../") == std::string::npos && ext &&
        (!strcasecmp(ext, ".ttf") || !strcasecmp(ext, ".otf")) &&
        !stat(path.c_str(), &st) && S_ISREG(st.st_mode) && st.st_size > 0;
}
std::vector<std::string> scan_fonts() {
    std::vector<std::string> fonts{embedded_font::path};
    DIR *dir = opendir("/sdcard/fonts");
    if (dir) {
        while (auto *entry = readdir(dir)) {
            std::string path = std::string("/sdcard/fonts/") + entry->d_name;
            if (font_file(path)) fonts.push_back(std::move(path));
        }
        closedir(dir);
    }
    std::sort(fonts.begin() + 1, fonts.end());
    return fonts;
}
void initialize() {
    if (initialized) return;
    initialized = true;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    int32_t size = size_px;
    if (nvs_get_i32(h, "size", &size) == ESP_OK && size >= system_font::min_size && size <= system_font::max_size)
        size_px = size;
    char path[256] = {};
    size_t length = sizeof(path);
    if (nvs_get_str(h, "path", path, &length) == ESP_OK && path[0]) selected_path = path;
    nvs_close(h);
}
ReaderTextStyle style(const std::string &path, int px, Bank *owner=nullptr, bool secondary=false) {
    ReaderTextStyle result;
    result.font_path = path.c_str();
    result.font_size = px;
    result.line_spacing = 0;
    result.glyph_cache_limit = secondary ? 96 : px==size_px ? 256 : 128;
    result.advance_cache_limit = secondary ? 128 : px==size_px ? 512 : 256;
    // The normal UI size gets the larger working set; auxiliary sizes and
    // fallback fonts start small and grow only after rendering real glyphs.
    result.glyph_pool_bytes = secondary ? 32*1024 : px==size_px ? 128*1024 :
        std::clamp(px*px*48, 16*1024, 64*1024);
    result.glyph_pool_initial_bytes = UI_GLYPH_POOL_INITIAL;
    result.allow_glyph_pool_growth = owner ? make_pool_room : nullptr;
    result.glyph_pool_owner = owner;
    result.font_stream_windows = 4; // 64 KiB UI stream cache.
    result.share_font_stream = true; // One file/cache per font, across sizes.
    result.retry_glyph_load_failures = true;
    return result;
}
void discard_failed_streams(Bank &b) {
    const auto retry_at = esp_timer_get_time() + FONT_OPEN_RETRY_US;
    if (b.primary_ok && b.primary.fontStreamFailed()) {
        b.primary.end();
        b.primary_ok = false;
        b.retry_faces_at = retry_at;
        ESP_LOGW("SYSTEM_FONT", "SD font unavailable at %d px; falling back to embedded UI font", b.px);
    }
    if (b.fallback_ok && b.fallback.fontStreamFailed()) {
        b.fallback.end();
        b.fallback_ok = false;
        b.retry_fallback_at = retry_at;
    }
}
void open_ui_faces(Bank &b) {
    const bool use_builtin = embedded_font::matches(selected_path.c_str());
    if (!b.primary_ok && (use_builtin || font_file(selected_path)) &&
        make_pool_room(&b, UI_GLYPH_POOL_INITIAL)) {
        b.primary_ok = b.primary.begin(style(use_builtin ? embedded_font::path : selected_path, b.px, &b));
        if (!b.primary_ok) b.primary.end();
    }
    if (!use_builtin && !b.builtin_ok && make_pool_room(&b, UI_GLYPH_POOL_INITIAL)) {
        b.builtin_ok = b.builtin.begin(style(embedded_font::path, b.px, &b, true));
        if (!b.builtin_ok) b.builtin.end();
    }
    b.retry_faces_at = b.primary_ok && (use_builtin || b.builtin_ok)
        ? 0 : esp_timer_get_time() + FONT_OPEN_RETRY_US;
}
Bank &bank(int px) {
    initialize();
    px = px > 0 ? std::max(8, std::min(system_font::max_size * 2, px)) : size_px;
    size_t first = 0, end = bank_count;
#if CONFIG_IDF_TARGET_ESP32S31
    // Keep the configured size and the common compact label size in SRAM.
    const int compact_px = size_px == 24 ? system_font::default_size : 24;
    if (px == size_px) end = 1;
    else if (px == compact_px) { first = 1; end = hot_bank_count; }
    else {
        ensure_external_banks();
        first = external_banks ? hot_bank_count : 1;
        end = external_banks ? bank_count : hot_bank_count;
    }
#endif
    Bank *slot = nullptr;
    for (size_t i = first; i < end; ++i) {
        auto *b = bank_at(i);
        if (b->px == px && b->revision == revision) {
            b->last_used = ++bank_tick;
            discard_failed_streams(*b);
            if (b->retry_faces_at && esp_timer_get_time() >= b->retry_faces_at) open_ui_faces(*b);
            return *b;
        }
        if (b->px == 0 || b->revision != revision) {
            if (!slot || slot->px != 0) slot = b;
        } else if (!slot || (slot->px && slot->revision == revision && b->last_used < slot->last_used)) {
            slot = b;
        }
    }
    // Release all faces, including a previously used SD fallback. Resetting
    // only primary left an unused fallback's file descriptor pinned.
    slot->clear();
    slot->px = px;
    slot->last_used = ++bank_tick;
    slot->revision = revision;
    open_ui_faces(*slot);
    return *slot;
}
TextRenderer *face_for(Bank &b, uint32_t cp) {
    discard_failed_streams(b);
    if (b.primary_ok) {
        const bool found = b.primary.hasGlyph(cp);
        if (found && !b.primary.fontStreamFailed()) return &b.primary;
        discard_failed_streams(b);
    }
    if (b.builtin_ok && b.builtin.hasGlyph(cp)) return &b.builtin;
    // The UI subset cannot cover arbitrary filenames/messages. Open one
    // complete SD font lazily and use it only for missing codepoints.
    if (!b.fallback_ok && esp_timer_get_time() >= b.retry_fallback_at) {
        auto fonts = scan_fonts();
        auto preferred = std::find(fonts.begin(), fonts.end(), "/sdcard/fonts/pingxianzhensong.ttf");
        if (preferred == fonts.end()) preferred = std::find(fonts.begin(), fonts.end(), "/sdcard/fonts/Hei.ttf");
        if (preferred != fonts.end()) std::iter_swap(fonts.begin() + 1, preferred);
        for (size_t i = 1; i < fonts.size(); ++i) {
            if (fonts[i] != selected_path && make_pool_room(&b, UI_GLYPH_POOL_INITIAL) &&
                b.fallback.begin(style(fonts[i], b.px, &b, true))) {
                b.fallback_ok = true;
                break;
            }
        }
        if (!b.fallback_ok) {
            b.fallback.end();
            b.retry_fallback_at = esp_timer_get_time() + FONT_OPEN_RETRY_US;
        }
    }
    if (b.fallback_ok) {
        const bool found = b.fallback.hasGlyph(cp);
        if (found && !b.fallback.fontStreamFailed()) return &b.fallback;
        discard_failed_streams(b);
    }
    return b.primary_ok ? &b.primary : b.builtin_ok ? &b.builtin : nullptr;
}

int measure_glyph(Bank &b, uint32_t cp) {
    auto *face = face_for(b, cp);
    if (!face) return b.px;
    const int width = face->measureCodepoint(cp);
    if (!face->fontStreamFailed()) return width;
    face = face_for(b, cp);
    return face ? face->measureCodepoint(cp) : b.px;
}

bool glyph_extents(Bank &b, uint32_t cp, int &above, int &below) {
    auto *face = face_for(b, cp);
    if (!face) return false;
    const bool found = face->glyphInkExtents(cp, above, below);
    if (!face->fontStreamFailed()) return found;
    face = face_for(b, cp);
    return face && face->glyphInkExtents(cp, above, below);
}
size_t next(const std::string &text, size_t pos, uint32_t &cp) {
    const unsigned char lead = text[pos++];
    cp = lead;
    const int count = lead < 128 ? 0 : lead >= 0xC2 && lead <= 0xDF ? 1 :
        lead >= 0xE0 && lead <= 0xEF ? 2 : lead >= 0xF0 && lead <= 0xF4 ? 3 : -1;
    if (count < 0) { cp = '?'; return pos; }
    if (count) cp &= (1u << (6 - count)) - 1;
    for (int i = 0; i < count; ++i) {
        if (pos >= text.size() || (static_cast<unsigned char>(text[pos]) & 0xC0) != 0x80) { cp = '?'; return pos; }
        cp = (cp << 6) | (static_cast<unsigned char>(text[pos++]) & 0x3F);
    }
    return pos;
}
void draw(lgfx::LGFXBase &gfx, const std::string &text, int x, int y, int px, uint16_t color,
          uint16_t background = TFT_WHITE) {
    auto &b = bank(px);
    TextRenderer *base = b.primary_ok ? &b.primary : b.builtin_ok ? &b.builtin : nullptr;
    if (!base) return;
    const int baseline = base->baseline();
    for (size_t pos = 0; pos < text.size();) {
        const size_t start = pos;
        uint32_t cp;
        pos = next(text, pos, cp);
        if (cp == '\r' || cp == '\n') continue;
        const auto glyph = text.substr(start, pos - start);
        for (int attempt = 0; attempt < 2; ++attempt) {
            auto *face = face_for(b, cp);
            if (!face) { x += b.px; break; }
            const int width = face->measureCodepoint(cp);
            if (face->fontStreamFailed() && attempt == 0) continue;
            face->setTextBackground(background);
            face->drawUtf8Line(gfx, glyph, x, y + baseline - face->baseline(), color);
            face->setTextBackground(TFT_WHITE);
            if (face->fontStreamFailed() && attempt == 0) continue;
            x += width;
            break;
        }
    }
}
esp_err_t save(const std::string &path, int px) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, "path", path.c_str());
    if (err == ESP_OK) err = nvs_set_i32(h, "size", px);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        selected_path = path; size_px = px; ++revision;
        for (size_t i = 0; i < bank_count; ++i) if (auto *b = bank_at(i)) b->clear();
    }
    return err;
}
}

namespace system_font {
bool begin() { Lock lock; auto &b = bank(0); return b.primary_ok || b.builtin_ok; }
int pixel_size() { Lock lock; initialize(); return size_px; }
std::string font_path() { Lock lock; initialize(); return selected_path; }
uint32_t generation() { Lock lock; initialize(); return revision; }
std::vector<std::string> available_fonts() { Lock lock; return scan_fonts(); }
esp_err_t set_size(int px) {
    Lock lock; initialize();
    if (px < min_size || px > max_size) return ESP_ERR_INVALID_ARG;
    return px == size_px ? ESP_OK : save(selected_path, px);
}
esp_err_t set_font(const std::string &path) {
    Lock lock; initialize();
    if (path == selected_path) return ESP_OK;
    if (path != embedded_font::path && !font_file(path)) return ESP_ERR_INVALID_ARG;
    TextRenderer probe;
    if (!probe.begin(style(path, size_px))) return ESP_FAIL;
    return save(path, size_px);
}
int line_height(int px) {
    Lock lock; auto &b = bank(px);
    return b.primary_ok ? b.primary.lineHeight() : b.builtin_ok ? b.builtin.lineHeight() : b.px;
}
int measure(const std::string &text, int px) {
    Lock lock; auto &b = bank(px); int width = 0;
    for (size_t pos = 0; pos < text.size();) {
        uint32_t cp; pos = next(text, pos, cp);
        if (cp == '\r' || cp == '\n') continue;
        width += measure_glyph(b, cp);
    }
    return width;
}
int baseline(int px) {
    Lock lock;
    auto &b = bank(px);
    auto *face = b.primary_ok ? &b.primary : b.builtin_ok ? &b.builtin : nullptr;
    return face ? face->baseline() : px;
}
std::string ellipsize(const std::string &text, int width, int px) {
    Lock lock;
    if (width <= 0) return "";
    if (measure(text, px) <= width) return text;
    const std::string suffix = "...";
    const int suffix_width = measure(suffix, px);
    if (suffix_width > width) return "";
    std::string out;
    int used = suffix_width;
    for (size_t pos = 0; pos < text.size();) {
        const size_t start = pos; uint32_t cp; pos = next(text, pos, cp);
        const std::string character = text.substr(start, pos - start);
        const int advance = measure(character, px);
        if (used + advance > width) break;
        out += character; used += advance;
    }
    return out + suffix;
}
void draw_left(lgfx::LGFXBase &gfx, const std::string &text, int x, int y, uint16_t color) {
    Lock lock; draw(gfx, text, x, y, 0, color);
}
void draw_center(lgfx::LGFXBase &gfx, const std::string &text, int x, int y, uint16_t color) {
    Lock lock; draw(gfx, text, x - measure(text) / 2, y, 0, color);
}
void draw_right(lgfx::LGFXBase &gfx, const std::string &text, int x, int y, uint16_t color) {
    Lock lock; draw(gfx, text, x - measure(text), y, 0, color);
}
void draw_left_sized(lgfx::LGFXBase &gfx, const std::string &text, int x, int y, int px, uint16_t color) {
    Lock lock; draw(gfx, text, x, y, px, color);
}
void draw_on_background(lgfx::LGFXBase &gfx, const std::string &text, int x, int y, int px,
                        uint16_t color, uint16_t background) {
    Lock lock; draw(gfx, text, x, y, px, color, background);
}
int centered_y(const std::string &text, int cy, int px) {
    Lock lock;
    auto &b = bank(px);
    auto *base = b.primary_ok ? &b.primary : b.builtin_ok ? &b.builtin : nullptr;
    if (!base) return cy - px / 2;
    const int baseline = base->baseline();
    int above = 0, below = 0;
    for (size_t pos = 0; pos < text.size();) {
        uint32_t cp; pos = next(text, pos, cp);
        int a, d;
        if (glyph_extents(b, cp, a, d)) {
            above = std::max(above, a); below = std::max(below, d);
        }
    }
    return cy + (above - below) / 2 - baseline;
}
void draw_right_sized(lgfx::LGFXBase &gfx, const std::string &text, int x, int y, int px, uint16_t color) {
    Lock lock; draw(gfx, text, x - measure(text, px), y, px, color);
}
int ink_height(const std::string &text,int px) {
    Lock lock;
    auto &b=bank(px);
    int above=0,below=0;
    for(size_t pos=0;pos<text.size();) {
        uint32_t cp; pos=next(text,pos,cp);
        int a=0,d=0;
        if(glyph_extents(b,cp,a,d)) {
            above=std::max(above,a); below=std::max(below,d);
        }
    }
    return above+below;
}
}
