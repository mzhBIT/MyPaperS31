#pragma once

#include "input/touch_input.h"
#include "renderer/TextRenderer.h"

#include <memory>
#include <string>
#include <vector>

namespace ui {

class ReaderTextSelection {
public:
    bool active() const { return _active; }
    void add_line(std::string text, const std::vector<inline_style::Span> &styles,
                  int x, int y, int cross_extent, int justify_extent, bool vertical, bool soft_wrap);
    bool begin(int x, int y, bool include_copy_page = false);
    void poll();
    bool handle_touch(const TouchEvent &event);
    bool handle_key(int key);
    void dismiss(bool refresh = true);

private:
    struct Rect {
        int x = 0, y = 0, w = 0, h = 0;
        bool contains(int px, int py) const;
        void include(Rect other);
    };
    struct Line {
        std::string text;
        std::vector<TextRenderer::TextStop> stops;
        int x, y, cross_extent;
        bool vertical, soft_wrap;
    };
    struct Position {
        size_t line = 0, index = 0;
        bool operator<(const Position &other) const;
        bool operator==(const Position &other) const;
    };
    struct FreePixels { void operator()(lgfx::rgb565_t *pixels) const; };
    struct Patch {
        Rect area;
        std::unique_ptr<lgfx::rgb565_t, FreePixels> pixels;
    };
    enum class Drag { None, Initial, First, Last };

    std::vector<Line> _lines;
    std::vector<Patch> _patches;
    Position _first, _last, _anchor_first, _anchor_last;
    bool _active = false;
    bool _dirty = false;
    bool _copy_failed = false;
    bool _copy_page = false;
    Drag _drag = Drag::None;
    uint32_t _contact = 0;
    int _press_x = 0, _press_y = 0;
    bool _moved = false;

    Rect line_rect(const Line &line) const;
    Position hit(int x, int y) const;
    Rect handle(Position position, bool last) const;
    Rect toolbar() const;
    void update_drag(const TouchContact &contact);
    int toolbar_buttons() const { return _copy_page ? 4 : 3; }
    std::string selected_text(bool whole_page) const;
    void copy_selection(bool whole_page = false);
    void translate_selection();
    bool save_patch(Rect area, Rect &dirty);
    void restore_patches(Rect &dirty);
    void paint();
};

}  // namespace ui
