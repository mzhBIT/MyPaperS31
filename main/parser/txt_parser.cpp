#include "parser/txt_parser.h"
#include "parser/gbk_decode.h"
#include "reader_font.h"
#include "reader_style.h"
#include "ui/StatusClock.h"
#include "renderer/TextRenderer.h"
#include "renderer/TextLayout.h"
#include "storage/app_paths.h"

#include <M5Unified.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <esp_log.h>
#include <esp_timer.h>
#include <vector>
#include <sys/stat.h>

static const char *TAG = "TXT";
static const uint32_t PROGRESS_MAGIC = 0x54585032; // TXP2
static const uint32_t PROGRESS_VERSION = 1;
static const uint32_t MAX_SAVED_HISTORY = 64;
static const uint32_t TXT_LAYOUT_VERSION = 2;

enum Enc { UTF8, UTF16LE, GBK, LATIN1 };

static bool is_utf8(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < std::min(len, (size_t)4096);) {
        if (data[i] < 0x80) {
            i++;
            continue;
        }
        int elen = 0;
        if ((data[i] & 0xE0) == 0xC0) elen = 2;
        else if ((data[i] & 0xF0) == 0xE0) elen = 3;
        else if ((data[i] & 0xF8) == 0xF0) elen = 4;
        else return false;
        if (i + elen > len) return false;
        for (int j = 1; j < elen; j++) {
            if ((data[i + j] & 0xC0) != 0x80) return false;
        }
        i += elen;
    }
    return true;
}

static bool is_gbk(const uint8_t *data, size_t len)
{
    size_t gbk = 0, ascii = 0, invalid = 0;
    len = std::min(len, (size_t)4096);
    for (size_t i = 0; i < len;) {
        if (data[i] < 0x80) {
            ascii++;
            i++;
            continue;
        }
        if (data[i] >= 0x81 && data[i] <= 0xFE && i + 1 < len &&
            data[i + 1] >= 0x40 && data[i + 1] <= 0xFE && data[i + 1] != 0x7F) {
            gbk++;
            i += 2;
            continue;
        }
        invalid++;
        if (invalid > gbk / 10 + 2) return false;
        i++;
    }
    return gbk > 0 && gbk > ascii / 10;
}

static Enc detect_encoding(const uint8_t *data, size_t len)
{
    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) return UTF8;
    if (len >= 2 && data[0] == 0xFF && data[1] == 0xFE) return UTF16LE;
    if (len >= 2 && data[0] == 0xFE && data[1] == 0xFF) return UTF16LE;
    if (is_utf8(data, len)) return UTF8;
    if (is_gbk(data, len)) return GBK;
    return LATIN1;
}

static std::string cp_to_utf8(uint32_t cp)
{
    std::string out;
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
    return out;
}

static bool read_cp(FILE *fp, Enc enc, uint32_t &cp, uint32_t &start, uint32_t &next)
{
    start = (uint32_t)ftell(fp);
    int c0 = fgetc(fp);
    if (c0 == EOF) return false;

    switch (enc) {
    case LATIN1:
        cp = (uint8_t)c0;
        break;

    case GBK:
        if ((uint8_t)c0 < 0x80) {
            cp = (uint8_t)c0;
        } else {
            int c1 = fgetc(fp);
            cp = (c1 == EOF) ? 0xFFFD : gbk_decode_codepoint((uint8_t)c0, (uint8_t)c1);
        }
        break;

    case UTF16LE: {
        int c1 = fgetc(fp);
        if (c1 == EOF) return false;
        cp = (uint8_t)c0 | ((uint8_t)c1 << 8);
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            int c2 = fgetc(fp);
            int c3 = fgetc(fp);
            if (c2 != EOF && c3 != EOF) {
                uint32_t lo = (uint8_t)c2 | ((uint8_t)c3 << 8);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
            }
        }
        break;
    }

    case UTF8:
    default:
        if ((uint8_t)c0 < 0x80) {
            cp = (uint8_t)c0;
        } else {
            int len = 1;
            if (((uint8_t)c0 & 0xE0) == 0xC0) len = 2;
            else if (((uint8_t)c0 & 0xF0) == 0xE0) len = 3;
            else if (((uint8_t)c0 & 0xF8) == 0xF0) len = 4;
            cp = 0xFFFD;
            uint8_t b[4] = {(uint8_t)c0, 0, 0, 0};
            bool ok = true;
            for (int i = 1; i < len; ++i) {
                int cx = fgetc(fp);
                if (cx == EOF || ((uint8_t)cx & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
                b[i] = (uint8_t)cx;
            }
            if (ok) {
                if (len == 2) cp = ((b[0] & 0x1F) << 6) | (b[1] & 0x3F);
                else if (len == 3) cp = ((b[0] & 0x0F) << 12) | ((b[1] & 0x3F) << 6) | (b[2] & 0x3F);
                else if (len == 4) cp = ((b[0] & 0x07) << 18) | ((b[1] & 0x3F) << 12) | ((b[2] & 0x3F) << 6) | (b[3] & 0x3F);
            }
        }
        break;
    }

    next = (uint32_t)ftell(fp);
    return true;
}

static int display_width()
{
    ReaderStyle style = reader_style_get();
    int width = M5.Display.width() - style.margin_left - style.margin_right;
    return width > 100 ? width : 100;
}

static int lines_per_page()
{
    ReaderStyle style = reader_style_get();
    int lh = reader_text_renderer().lineHeight();
    if (lh <= 0) lh = 48;
    int header_h = style.hide_header ? 0 : status_clock::header_height;
    int usable_h = M5.Display.height() - header_h - style.margin_top - style.margin_bottom;
    int n = usable_h / lh;
    return n > 1 ? n : 1;
}

static uint32_t hash32_bytes(const void *data, size_t len, uint32_t h = 2166136261u)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t hash32_string(const std::string &s, uint32_t h = 2166136261u)
{
    return hash32_bytes(s.data(), s.size(), h);
}

void TxtBook::ensure_progress_root()
{
    app_paths::ensure_dir(app_paths::txt_progress_dir());
}

std::string TxtBook::cache_key(const char *path)
{
    size_t h = 0;
    for (const char *p = path; *p; p++) h = h * 31 + (unsigned char)*p;
    char buf[32];
    snprintf(buf, sizeof(buf), "%08lx", (unsigned long)h);
    return buf;
}

uint32_t TxtBook::layout_signature() const
{
    std::string sig = reader_text_renderer().layoutSignature();
    ReaderStyle style = reader_style_get();
    char buf[128];
    snprintf(buf, sizeof(buf), ";algo=%lu;w=%d;h=%d;dw=%d;lpp=%d;indent=%d;paragraph=%d;header=%d;enc=%d;file=%lu",
             (unsigned long)TXT_LAYOUT_VERSION,
             (int)M5.Display.width(),
             (int)M5.Display.height(),
             display_width(),
             lines_per_page(),
             style.first_line_indent,
             style.paragraph_spacing,
             style.hide_header ? 0 : status_clock::header_height,
             _enc,
             (unsigned long)_file_size);
    sig += buf;
    sig += ";script=" + std::to_string(static_cast<int>(_script_mode));
    sig += ";writing=" + std::to_string(static_cast<int>(_writing_mode));
    if (_script_mode != script_conversion::Mode::Original) {
        sig += ";dict=" + std::to_string(script_conversion::dictionary_signature());
    }
    return hash32_string(sig);
}

bool TxtBook::open(const char *path)
{
    close();

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "open failed: %s", path);
        return false;
    }
    fseek(fp, 0, SEEK_END);
    _file_size = (uint32_t)ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (_file_size == 0) {
        fclose(fp);
        return false;
    }

    const char *bn = strrchr(path, '/');
    if (!bn) bn = strrchr(path, '\\');
    title = bn ? (bn + 1) : path;
    auto dot = title.rfind('.');
    if (dot != std::string::npos) title = title.substr(0, dot);

    uint8_t head[4096];
    size_t head_len = fread(head, 1, sizeof(head), fp);
    Enc enc = detect_encoding(head, head_len);
    _enc = (int)enc;
    if (head_len >= 3 && head[0] == 0xEF && head[1] == 0xBB && head[2] == 0xBF) {
        _content_offset = 3;
    } else if (head_len >= 2 &&
               ((head[0] == 0xFF && head[1] == 0xFE) || (head[0] == 0xFE && head[1] == 0xFF))) {
        _content_offset = 2;
    } else {
        _content_offset = 0;
    }
    fclose(fp);

    _script_mode = script_conversion::book_mode(path);
    _writing_mode = reader_writing_mode::book_mode(path);
    if (!script_conversion::prepare(_script_mode)) _script_mode = script_conversion::Mode::Original;
    refresh_layout_settings();
    _layout_sig = layout_signature();

    ensure_progress_root();
    _path = path;
    _progress_path = std::string(app_paths::txt_progress_dir()) + "/" + cache_key(path) + ".pos";

    const char *enc_names[] = {"UTF-8", "UTF-16LE", "GBK", "Latin1"};
    const char *renderer_name = reader_text_renderer().usingFreeType()
                                    ? "FreeType"
                                    : (reader_text_renderer().usingBinFont() ? "BinFont" : "fallback");
    ESP_LOGI(TAG, "%s: enc=%s size=%lu renderer=%s",
             title.c_str(),
             enc_names[enc],
             (unsigned long)_file_size,
             renderer_name);
    return true;
}

bool TxtBook::refresh_layout_settings()
{
    ReaderTextStyle style;
    style.font_path = reader_font_path();
    ReaderStyle reader_style = reader_style_get();
    style.font_size = reader_style.font_size;
    style.line_spacing = reader_style.line_spacing;
    style.letter_spacing = reader_style.letter_spacing;
    bool ok = reader_text_renderer().begin(style);
    _layout_sig = layout_signature();
    return ok;
}

void TxtBook::close()
{
    title.clear();
    _path.clear();
    _progress_path.clear();
    _file_size = 0;
    _content_offset = 0;
    _layout_sig = 0;
    _enc = 0;
    _script_mode = script_conversion::Mode::Original;
    _writing_mode = reader_writing_mode::Mode::Auto;
}

TxtPage TxtBook::read_page(uint32_t offset)
{
    TxtPage page;
    page.vertical = _writing_mode == reader_writing_mode::Mode::VerticalRl;
    page.start_offset = offset;
    page.next_offset = offset;
    page.eof = true;

    if (_path.empty()) return page;
    if (offset > _file_size) offset = _file_size;
    if (offset < _content_offset) offset = _content_offset;
    page.start_offset = offset;
    page.next_offset = offset;

    FILE *fp = fopen(_path.c_str(), "rb");
    if (!fp) return page;
    bool first_line_of_paragraph = offset <= _content_offset;
    if (!first_line_of_paragraph && _enc == UTF16LE && offset >= _content_offset + 2) {
        if (fseek(fp, (long)offset - 2, SEEK_SET) == 0) {
            int lo = fgetc(fp);
            int hi = fgetc(fp);
            first_line_of_paragraph = lo == '\n' && hi == 0;
        }
    } else if (!first_line_of_paragraph && fseek(fp, (long)offset - 1, SEEK_SET) == 0) {
        first_line_of_paragraph = fgetc(fp) == '\n';
    }
    fseek(fp, offset, SEEK_SET);

    ReaderStyle style = reader_style_get();
    const int max_w = page.vertical
        ? std::max(100, (int)M5.Display.height() -
            (style.hide_header ? 0 : status_clock::header_height) - style.margin_top - style.margin_bottom)
        : std::max(100, display_width());
    int line_h = reader_text_renderer().lineHeight();
    if (line_h <= 0) line_h = 48;
    const int header_h = style.hide_header ? 0 : status_clock::header_height;
    const int max_height = std::max(line_h, page.vertical
        ? (int)M5.Display.width() - style.margin_left - style.margin_right
        : (int)M5.Display.height() - header_h - style.margin_top - style.margin_bottom);
    int fullwidth_advance = page.vertical
        ? reader_text_renderer().verticalCellAdvance()
        : reader_text_renderer().measureFullwidthCellForLayout();
    const int indent_width = std::min(max_w - 1,
                                      fullwidth_advance * style.first_line_indent);
    const int paragraph_gap = line_h * style.paragraph_spacing / 10;
    int used_height = 0;
    int text_line_count = 0;
    page.text.reserve(2048);
    page.lines.reserve((size_t)lines_per_page() * 2);
    auto append_line = [&page, &used_height, &text_line_count](
                           const std::string &value, bool justify,
                           int x_offset, int height) {
        TxtPageLine output;
        output.text_offset = static_cast<uint32_t>(page.text.size());
        output.text_length = static_cast<uint32_t>(value.size());
        output.x_offset = (uint16_t)std::max(0, x_offset);
        output.height = (uint16_t)std::max(1, height);
        output.justify = justify && !value.empty();
        page.text += value;
        page.text += '\n';
        page.lines.push_back(output);
        used_height += output.height;
        ++text_line_count;
    };
    auto append_gap = [&page, &used_height](int height) {
        if (height <= 0) return;
        TxtPageLine output;
        output.text_offset = static_cast<uint32_t>(page.text.size());
        output.text_length = 0;
        output.height = (uint16_t)height;
        page.lines.push_back(output);
        used_height += height;
    };
    int64_t t0 = esp_timer_get_time();
    int64_t script_convert_us = 0;
    size_t script_source_bytes = 0;
    size_t script_display_bytes = 0;
    size_t script_paragraphs = 0;

    struct SourcePoint {
        size_t utf8_offset = 0;
        uint32_t file_offset = 0;
    };
    constexpr size_t MAX_PARAGRAPH_UTF8_BYTES = 12 * 1024;
    bool done = false;
    while (!done && (used_height + line_h <= max_height || page.lines.empty())) {
        const uint32_t paragraph_file_start = static_cast<uint32_t>(ftell(fp));
        std::string paragraph;
        paragraph.reserve(1024);
        std::vector<SourcePoint> source_points;
        source_points.reserve(512);
        bool newline = false;
        bool eof = false;
        uint32_t after_paragraph = paragraph_file_start;

        while (paragraph.size() < MAX_PARAGRAPH_UTF8_BYTES) {
            uint32_t cp = 0, cp_start = 0, cp_next = 0;
            if (!read_cp(fp, (Enc)_enc, cp, cp_start, cp_next)) {
                eof = true;
                after_paragraph = _file_size;
                break;
            }
            after_paragraph = cp_next;
            if (cp == '\r') continue;
            if (cp == '\n') {
                newline = true;
                break;
            }
            source_points.push_back({paragraph.size(), cp_start});
            paragraph += cp_to_utf8(cp);
        }

        const size_t original_paragraph_size = paragraph.size();
        auto original_offset_for = [&](size_t utf8_offset) -> uint32_t {
            if (utf8_offset >= original_paragraph_size) return after_paragraph;
            auto it = std::lower_bound(source_points.begin(), source_points.end(), utf8_offset,
                [](const SourcePoint &point, size_t wanted) { return point.utf8_offset < wanted; });
            return it != source_points.end() ? it->file_offset : after_paragraph;
        };

        script_conversion::Result converted;
        if (_script_mode != script_conversion::Mode::Original && !paragraph.empty()) {
            const int64_t convert_start_us = esp_timer_get_time();
            converted = script_conversion::convert(paragraph, _script_mode);
            script_convert_us += esp_timer_get_time() - convert_start_us;
            script_source_bytes += paragraph.size();
            script_display_bytes += converted.text.size();
            ++script_paragraphs;
            paragraph = std::move(converted.text);
        }
        auto source_offset_for = [&](size_t utf8_offset) -> uint32_t {
            if (_script_mode == script_conversion::Mode::Original || converted.points.empty()) {
                return original_offset_for(utf8_offset);
            }
            return original_offset_for(converted.source_offset(utf8_offset));
        };

        if (paragraph.empty()) {
            if (newline) {
                append_line(std::string(), false, 0, line_h);
                page.next_offset = after_paragraph;
                first_line_of_paragraph = true;
                if (used_height + line_h > max_height) done = true;
                continue;
            }
            page.next_offset = _file_size;
            page.eof = true;
            break;
        }

        const int paragraph_indent = first_line_of_paragraph ? indent_width : 0;
        std::vector<text_layout::Line> wrapped = page.vertical
            ? reader_text_renderer().layoutUtf8VerticalParagraph(paragraph, max_w, paragraph_indent)
            : reader_text_renderer().layoutUtf8Paragraph(paragraph, max_w, paragraph_indent);
        for (size_t i = 0; i < wrapped.size(); ++i) {
            if (!page.lines.empty() && used_height + line_h > max_height) {
                page.next_offset = source_offset_for(wrapped[i].byte_start);
                page.eof = false;
                done = true;
                break;
            }
            append_line(wrapped[i].text, wrapped[i].justify, wrapped[i].x_offset, line_h);
            page.lines.back().soft_wrap = !wrapped[i].paragraph_last && !wrapped[i].hard_break;
            first_line_of_paragraph = false;
            page.next_offset = (i + 1 < wrapped.size())
                             ? source_offset_for(wrapped[i + 1].byte_start)
                             : after_paragraph;
        }
        if (done) break;

        if (newline) {
            first_line_of_paragraph = true;
            if (paragraph_gap > 0 && used_height + paragraph_gap <= max_height) {
                append_gap(paragraph_gap);
            }
        }
        if (eof) {
            page.next_offset = _file_size;
            page.eof = true;
            break;
        }
        if (used_height + line_h > max_height) {
            page.eof = page.next_offset >= _file_size;
            break;
        }
    }

    // The page loop can also finish naturally when the last complete line
    // exactly fills the available height.  In that path no wrapping overflow
    // branch runs, so do not leave the conservative initial eof=true value in
    // place.  The byte offset is the authoritative end-of-book indicator.
    page.eof = page.next_offset >= _file_size;
    fclose(fp);
    int64_t t1 = esp_timer_get_time();
    if (_script_mode != script_conversion::Mode::Original) {
        ESP_LOGI("SCRIPT_CONVERT",
                 "txt mode=%s paragraphs=%u bytes=%u->%u convert=%lld us page_total=%lld us",
                 script_conversion::mode_name(_script_mode),
                 (unsigned)script_paragraphs, (unsigned)script_source_bytes,
                 (unsigned)script_display_bytes, script_convert_us, t1 - t0);
    }
    ESP_LOGI(TAG, "read_page offset=%lu next=%lu lines=%d eof=%d time=%lld ms",
             (unsigned long)page.start_offset,
             (unsigned long)page.next_offset,
             text_line_count,
             page.eof ? 1 : 0,
             (t1 - t0) / 1000);
    return page;
}

uint32_t TxtBook::find_window_start(uint32_t offset, uint32_t back_bytes) const
{
    if (offset <= _content_offset) return _content_offset;
    uint32_t base = offset > back_bytes ? offset - back_bytes : _content_offset;
    if (base < _content_offset) base = _content_offset;
    if (base == _content_offset) return base;

    FILE *fp = fopen(_path.c_str(), "rb");
    if (!fp) return base;

    uint32_t search_limit = std::min<uint32_t>(4096, base - _content_offset);
    uint32_t start = base - search_limit;
    fseek(fp, start, SEEK_SET);

    std::vector<uint8_t> buf(search_limit);
    size_t n = fread(buf.data(), 1, buf.size(), fp);
    fclose(fp);

    for (int i = (int)n - 1; i >= 0; --i) {
        if (buf[i] == '\n') {
            return start + (uint32_t)i + 1;
        }
    }

    if (_enc == UTF8) {
        FILE *afp = fopen(_path.c_str(), "rb");
        if (!afp) return base;
        while (base > _content_offset) {
            fseek(afp, base, SEEK_SET);
            int c = fgetc(afp);
            if (c == EOF || (((uint8_t)c & 0xC0) != 0x80)) break;
            base--;
        }
        fclose(afp);
    } else if (_enc == UTF16LE && ((base - _content_offset) & 1)) {
        base--;
    }
    return base < _content_offset ? _content_offset : base;
}

uint32_t TxtBook::align_page_offset_near(uint32_t offset)
{
    if (offset <= _content_offset) return _content_offset;
    if (offset > _file_size) offset = _file_size;

    uint32_t windows[] = {2048, 8192, 32768, 131072};
    uint32_t best = _content_offset;

    for (uint32_t window : windows) {
        uint32_t cur = find_window_start(offset, window);
        best = cur;
        int guard = 0;

        while (cur < offset && guard++ < 256) {
            TxtPage page = read_page(cur);
            if (page.next_offset == 0 || page.next_offset <= cur) break;
            if (page.next_offset >= offset) return page.start_offset;
            best = page.start_offset;
            cur = page.next_offset;
        }
    }

    return best;
}

uint32_t TxtBook::previous_page_offset(uint32_t offset)
{
    if (_path.empty()) return _content_offset;
    if (offset <= _content_offset) return _content_offset;
    if (offset > _file_size) offset = _file_size;

    int64_t t0 = esp_timer_get_time();
    uint32_t windows[] = {2048, 8192, 32768, 131072};
    uint32_t result = _content_offset;
    int scanned_total = 0;

    for (uint32_t window : windows) {
        uint32_t cur = find_window_start(offset, window);
        uint32_t prev = cur;
        uint32_t prior = cur;
        int scanned = 0;

        while (cur < offset && scanned++ < 256) {
            TxtPage page = read_page(cur);
            scanned_total++;
            if (page.next_offset == 0 || page.next_offset <= cur) break;
            if (page.next_offset >= offset) {
                result = (page.next_offset == offset) ? page.start_offset : prior;
                int64_t t1 = esp_timer_get_time();
                ESP_LOGI(TAG, "previous_page_offset current=%lu prev=%lu window=%lu scanned=%d time=%lld ms",
                         (unsigned long)offset,
                         (unsigned long)result,
                         (unsigned long)window,
                         scanned_total,
                         (t1 - t0) / 1000);
                return result;
            }
            prev = page.start_offset;
            prior = page.start_offset;
            cur = page.next_offset;
        }

        result = prev;
    }

    int64_t t1 = esp_timer_get_time();
    ESP_LOGI(TAG, "previous_page_offset current=%lu prev=%lu window=fallback scanned=%d time=%lld ms",
             (unsigned long)offset,
             (unsigned long)result,
             scanned_total,
             (t1 - t0) / 1000);
    return result;
}

uint32_t TxtBook::seek_percent(uint8_t percent)
{
    if (percent > 100) percent = 100;
    uint32_t rough = (uint32_t)(((uint64_t)_file_size * percent) / 100);
    if (rough < _content_offset) rough = _content_offset;
    uint32_t aligned = align_page_offset_near(rough);
    ESP_LOGI(TAG, "seek_percent percent=%u rough=%lu aligned=%lu",
             percent,
             (unsigned long)rough,
             (unsigned long)aligned);
    return aligned;
}

void TxtBook::save_progress(uint32_t offset, const std::vector<uint32_t> &history)
{
    if (_progress_path.empty()) return;
    FILE *fp = fopen(_progress_path.c_str(), "wb");
    if (!fp) return;

    uint32_t magic = PROGRESS_MAGIC;
    uint32_t version = PROGRESS_VERSION;
    uint32_t layout = _layout_sig;
    uint32_t count = std::min<uint32_t>((uint32_t)history.size(), MAX_SAVED_HISTORY);
    fwrite(&magic, 1, sizeof(magic), fp);
    fwrite(&version, 1, sizeof(version), fp);
    fwrite(&layout, 1, sizeof(layout), fp);
    fwrite(&offset, 1, sizeof(offset), fp);
    fwrite(&count, 1, sizeof(count), fp);
    if (count > 0) {
        const uint32_t start = (uint32_t)history.size() - count;
        fwrite(history.data() + start, sizeof(uint32_t), count, fp);
    }
    fclose(fp);
}

uint32_t TxtBook::load_progress(std::vector<uint32_t> *history)
{
    if (history) history->clear();
    if (_progress_path.empty()) return _content_offset;

    FILE *fp = fopen(_progress_path.c_str(), "rb");
    if (!fp) return _content_offset;

    uint32_t magic = 0;
    if (fread(&magic, 1, sizeof(magic), fp) != sizeof(magic)) {
        fclose(fp);
        return _content_offset;
    }

    if (magic != PROGRESS_MAGIC) {
        uint32_t old_offset = magic;
        fclose(fp);
        if (old_offset > _file_size) return _content_offset;
        return old_offset < _content_offset ? _content_offset : old_offset;
    }

    uint32_t version = 0, saved_layout = 0, offset = _content_offset, count = 0;
    bool ok = fread(&version, 1, sizeof(version), fp) == sizeof(version) &&
              fread(&saved_layout, 1, sizeof(saved_layout), fp) == sizeof(saved_layout) &&
              fread(&offset, 1, sizeof(offset), fp) == sizeof(offset) &&
              fread(&count, 1, sizeof(count), fp) == sizeof(count);

    if (!ok || version != PROGRESS_VERSION) {
        fclose(fp);
        return _content_offset;
    }

    bool layout_ok = saved_layout == _layout_sig;
    count = std::min<uint32_t>(count, MAX_SAVED_HISTORY);
    if (history && layout_ok && count > 0) {
        history->resize(count);
        size_t n = fread(history->data(), sizeof(uint32_t), count, fp);
        if (n != count) history->clear();
    }
    fclose(fp);

    if (!layout_ok && history) history->clear();
    if (offset > _file_size) return _content_offset;
    return offset < _content_offset ? _content_offset : offset;
}

void TxtBook::save_progress_offset(uint32_t offset)
{
    std::vector<uint32_t> empty;
    save_progress(offset, empty);
}

uint32_t TxtBook::load_progress_offset()
{
    return load_progress(nullptr);
}
