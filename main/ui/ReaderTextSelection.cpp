#include "ui/ReaderTextSelection.h"

#include "activities/Activity.h"
#include "activities/ReaderTranslationActivity.h"
#include "ui/AppStatusBar.h"
#include "ui/Clipboard.h"
#include "ui/SystemFont.h"
#include "ui/UiLocale.h"
#include "utils/CooperativeYield.h"

#include <esp_heap_caps.h>
#include <algorithm>
#include <cstdlib>
#include <limits>

namespace ui {
namespace {
constexpr int HANDLE_SIZE = 16;
constexpr int TOOLBAR_HEIGHT = 56;
constexpr int DRAG_SLOP = 8;

bool word_character(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '\'';
}
}

bool ReaderTextSelection::Rect::contains(int px, int py) const
{
    return px >= x && px < x + w && py >= y && py < y + h;
}

void ReaderTextSelection::Rect::include(Rect other)
{
    if (w <= 0 || h <= 0) { *this = other; return; }
    const int right = std::max(x + w, other.x + other.w);
    const int bottom = std::max(y + h, other.y + other.h);
    x = std::min(x, other.x);
    y = std::min(y, other.y);
    w = right - x;
    h = bottom - y;
}

bool ReaderTextSelection::Position::operator<(const Position &other) const
{
    return line < other.line || (line == other.line && index < other.index);
}

bool ReaderTextSelection::Position::operator==(const Position &other) const
{
    return line == other.line && index == other.index;
}

void ReaderTextSelection::FreePixels::operator()(lgfx::rgb565_t *pixels) const
{
    heap_caps_free(pixels);
}

void ReaderTextSelection::add_line(std::string text,
    const std::vector<inline_style::Span> &styles, int x, int y, int cross_extent,
    int justify_extent, bool vertical, bool soft_wrap)
{
    if (text.empty()) return;
    auto stops = reader_text_renderer().textStops(text, styles, justify_extent, vertical);
    if (stops.size() < 2 || stops.back().offset <= 0) return;
    for (size_t i = 1; i < stops.size(); ++i)
        stops[i].offset = std::max(stops[i].offset, stops[i - 1].offset);
    _lines.push_back({std::move(text), std::move(stops), x, y, cross_extent, vertical, soft_wrap});
}

ReaderTextSelection::Rect ReaderTextSelection::line_rect(const Line &line) const
{
    const int width = line.stops.back().offset;
    return {line.x, line.y, line.vertical ? line.cross_extent : width,
                            line.vertical ? width : line.cross_extent};
}

ReaderTextSelection::Position ReaderTextSelection::hit(int x, int y) const
{
    size_t best = 0;
    int best_distance = std::numeric_limits<int>::max();
    for (size_t i = 0; i < _lines.size(); ++i) {
        const auto area = line_rect(_lines[i]);
        const int dx = x - std::clamp(x, area.x, area.x + area.w - 1);
        const int dy = y - std::clamp(y, area.y, area.y + area.h - 1);
        const int distance = dx * dx + dy * dy;
        if (distance < best_distance) {
            best = i;
            best_distance = distance;
        }
    }
    const auto &line = _lines[best];
    const int axis = line.vertical ? y - line.y : x - line.x;
    size_t index = 0;
    while (index + 2 < line.stops.size() && line.stops[index + 1].offset <= axis) ++index;
    return {best, index};
}

bool ReaderTextSelection::begin(int x, int y, bool include_copy_page)
{
    if (_lines.empty()) return false;
    const auto pos = hit(x, y);
    const auto &line = _lines[pos.line];
    auto area = line_rect(line);
    if (line.vertical) { area.y -= 6; area.h += 12; }
    else { area.x -= 6; area.w += 12; }
    if (!area.contains(x, y)) { _lines.clear(); return false; }

    size_t first = pos.index;
    size_t last = pos.index + 1;
    if (word_character(line.text[line.stops[first].byte])) {
        while (first > 0 && word_character(line.text[line.stops[first - 1].byte])) --first;
        while (last + 1 < line.stops.size() && word_character(line.text[line.stops[last].byte])) ++last;
    }
    _first = _anchor_first = {pos.line, first};
    _last = _anchor_last = {pos.line, last};
    _active = _dirty = true;
    _copy_page = include_copy_page;
    _copy_failed = false;
    const auto contact = touch_input_contact();
    _contact = contact.sequence;
    _press_x = x;
    _press_y = y;
    _moved = false;
    _drag = contact.down ? Drag::Initial : Drag::None;
    if (contact.down) touch_input_claim_contact();
    poll();
    return true;
}

ReaderTextSelection::Rect ReaderTextSelection::handle(Position position, bool last) const
{
    const auto &line = _lines[position.line];
    const int a = line.stops[position.index].offset;
    const int x = line.vertical ? line.x - HANDLE_SIZE : line.x + a - (last ? 0 : HANDLE_SIZE);
    const int y = line.vertical ? line.y + a - (last ? 0 : HANDLE_SIZE) : line.y + line.cross_extent - 3;
    return {std::clamp(x, 0, std::max(0, static_cast<int>(M5.Display.width()) - HANDLE_SIZE)),
            std::clamp(y, 0, std::max(0, static_cast<int>(M5.Display.height()) - HANDLE_SIZE)), HANDLE_SIZE, HANDLE_SIZE};
}

ReaderTextSelection::Rect ReaderTextSelection::toolbar() const
{
    const int width = std::min(toolbar_buttons() * 146, static_cast<int>(M5.Display.width()) - 28);
    return {(M5.Display.width() - width) / 2, M5.Display.height() - TOOLBAR_HEIGHT - 5,
            width, TOOLBAR_HEIGHT};
}

void ReaderTextSelection::update_drag(const TouchContact &contact)
{
    if (!_moved && std::max(std::abs(contact.x - _press_x), std::abs(contact.y - _press_y)) < DRAG_SLOP)
        return;
    _moved = true;
    const auto pos = hit(contact.x, contact.y);
    const Position after{pos.line, pos.index + 1};
    Position first = _first, last = _last;
    if (_drag == Drag::Initial) {
        first = std::min(_anchor_first, pos);
        last = std::max(_anchor_last, after);
    } else if (_drag == Drag::First && pos < last) {
        first = pos;
    } else if (_drag == Drag::Last && first < after) {
        last = after;
    }
    if (!(first == _first && last == _last)) {
        _first = first;
        _last = last;
        _dirty = true;
        _copy_failed = false;
    }
}

void ReaderTextSelection::poll()
{
    if (!_active) return;
    const auto contact = touch_input_contact();
    if (contact.down && contact.sequence != _contact) {
        _contact = contact.sequence;
        auto near_handle = [&](Position pos, bool last) {
            auto area = handle(pos, last);
            area.x -= 12; area.y -= 12; area.w += 24; area.h += 24;
            return area.contains(contact.start_x, contact.start_y);
        };
        _drag = toolbar().contains(contact.start_x, contact.start_y) ? Drag::None :
            near_handle(_first, false) ? Drag::First :
            near_handle(_last, true) ? Drag::Last : Drag::None;
        if (_drag != Drag::None) touch_input_claim_contact();
        _press_x = contact.start_x;
        _press_y = contact.start_y;
        _moved = false;
    }
    if (_drag != Drag::None) {
        update_drag(contact);
        if (!contact.down) _drag = Drag::None;
    }
    if (_dirty && !M5.Display.displayBusy()) paint();
}

bool ReaderTextSelection::handle_touch(const TouchEvent &event)
{
    if (!_active) return false;
    if (event.type == TouchEventType::Back) dismiss();
    else if (event.type == TouchEventType::Tap) {
        const auto bar = toolbar();
        const int buttons = toolbar_buttons();
        const int button = bar.contains(event.x, event.y) ? (event.x - bar.x) * buttons / bar.w : -1;
        if (button == 0) copy_selection();
        else if (button == 1) translate_selection();
        else if (_copy_page && button == 2) copy_selection(true);
        else dismiss();
    }
    return true;
}

bool ReaderTextSelection::handle_key(int key)
{
    if (!_active) return false;
    if (key == APP_KEY_OK) copy_selection();
    else if (key == APP_KEY_BACK) dismiss();
    return true;
}

std::string ReaderTextSelection::selected_text(bool whole_page) const
{
    const Position first = whole_page ? Position{0, 0} : _first;
    const Position last = whole_page ? Position{_lines.size() - 1, _lines.back().stops.size() - 1} : _last;
    std::string result;
    for (size_t i = first.line; i <= last.line; ++i) {
        const auto &line = _lines[i];
        const size_t start = i == first.line ? line.stops[first.index].byte : 0;
        const size_t end = i == last.line ? line.stops[last.index].byte : line.text.size();
        if (start == end) continue;
        const bool wrapped = i > first.line && _lines[i - 1].soft_wrap;
        if (!result.empty()) {
            if (!wrapped) result.push_back('\n');
            else if (word_character(result.back()) && word_character(line.text[start]))
                result.push_back(' ');
        }
        if (end - start > clipboard::max_bytes || result.size() > clipboard::max_bytes - (end - start)) {
            return {};
        }
        result.append(line.text, start, end - start);
    }
    return result;
}

void ReaderTextSelection::copy_selection(bool whole_page)
{
    const auto result = selected_text(whole_page);
    if (!result.empty() && clipboard::copy(result)) dismiss();
    else _copy_failed = _dirty = true;
}

void ReaderTextSelection::translate_selection()
{
    auto result = selected_text(false);
    if (result.empty()) {
        _copy_failed = _dirty = true;
        return;
    }
    dismiss(false);
    std::vector<std::string> sections;
    sections.push_back(std::move(result));
    launch_reader_translation(std::move(sections));
}

bool ReaderTextSelection::save_patch(Rect area, Rect &dirty)
{
    const int x = std::max(0, area.x);
    const int y = std::max(0, area.y);
    const int right = std::min(static_cast<int>(M5.Display.width()), area.x + area.w);
    const int bottom = std::min(static_cast<int>(M5.Display.height()), area.y + area.h);
    if (right <= x || bottom <= y) return false;
    area = {x, y, right - x, bottom - y};
    Patch patch{area, std::unique_ptr<lgfx::rgb565_t, FreePixels>(static_cast<lgfx::rgb565_t *>(
        heap_caps_malloc(size_t(area.w) * area.h * sizeof(lgfx::rgb565_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)))};
    if (!patch.pixels) return false;
    M5.Display.readRect(area.x, area.y, area.w, area.h, patch.pixels.get());
    _patches.push_back(std::move(patch));
    dirty.include(area);
    return true;
}

void ReaderTextSelection::restore_patches(Rect &dirty)
{
    for (auto it = _patches.rbegin(); it != _patches.rend(); ++it) {
        const auto area = it->area;
        M5.Display.pushImage(area.x, area.y, area.w, area.h, it->pixels.get());
        dirty.include(area);
    }
    _patches.clear();
}

void ReaderTextSelection::paint()
{
    Rect dirty;
    const auto mode = M5.Display.getEpdMode();
    M5.Display.startWrite();
    M5.Display.setEpdMode(epd_mode_t::epd_text);
    restore_patches(dirty);
    if (_active) {
        CooperativeYield cooperative;
        for (size_t i = _first.line; i <= _last.line; ++i) {
            cooperative.ifDue();
            const auto &line = _lines[i];
            const int start = i == _first.line ? line.stops[_first.index].offset : 0;
            const int end = i == _last.line ? line.stops[_last.index].offset : line.stops.back().offset;
            const int length = std::max(0, end - start);
            const Rect mark = line.vertical ? Rect{line.x, line.y + start, 4, length} :
                Rect{line.x + start, line.y + line.cross_extent - 4, length, 4};
            if (save_patch(mark, dirty)) M5.Display.fillRect(mark.x, mark.y, mark.w, mark.h, TFT_BLACK);
        }
        for (const auto &grip : {handle(_first, false), handle(_last, true)}) {
            if (save_patch(grip, dirty))
                M5.Display.fillCircle(grip.x + HANDLE_SIZE / 2, grip.y + HANDLE_SIZE / 2,
                                      HANDLE_SIZE / 2 - 1, TFT_BLACK);
        }

        const auto bar = toolbar();
        if (save_patch(bar, dirty)) {
            M5.Display.fillRect(bar.x, bar.y, bar.w, bar.h, TFT_WHITE);
            M5.Display.drawRect(bar.x, bar.y, bar.w, bar.h, TFT_BLACK);
            using ui_locale::TextId;
            const int buttons = toolbar_buttons();
            const int px = std::min(28, system_font::pixel_size());
            for (int i = 0; i < buttons; ++i) {
                if (i) M5.Display.drawFastVLine(bar.x + i * bar.w / buttons, bar.y, bar.h, TFT_BLACK);
                const TextId label = i == 0 ? (_copy_failed ? TextId::TextTooLong : TextId::ClipboardCopySelection)
                    : i == 1 ? TextId::AiTranslate
                    : i == buttons - 1 ? TextId::Cancel : TextId::ClipboardCopyPage;
                const auto text = app_status_bar::fit(ui_locale::text(label), bar.w / buttons - 16, px);
                const int x = bar.x + (2 * i + 1) * bar.w / (2 * buttons) - system_font::measure(text, px) / 2;
                system_font::draw_left_sized(M5.Display, text, x,
                    system_font::centered_y(text, bar.y + bar.h / 2, px), px, TFT_BLACK);
            }
        }
    }
    if (dirty.w > 0) M5.Display.display(dirty.x, dirty.y, dirty.w, dirty.h);
    M5.Display.endWrite();
    M5.Display.setEpdMode(mode);
    _dirty = false;
}

void ReaderTextSelection::dismiss(bool refresh)
{
    if (!_active) { _lines.clear(); return; }
    _active = false;
    _drag = Drag::None;
    if (!_patches.empty()) {
        M5.Display.waitDisplay();
        if (refresh) paint();
        else {
            Rect dirty;
            restore_patches(dirty);
        }
    }
    _lines.clear();
    _dirty = false;
}

}  // namespace ui
