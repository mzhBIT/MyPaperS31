#include "activities/ClockActivity.h"

#include "activities/ActivityManager.h"
#include "activities/StatusBarActivity.h"
#include "clock/PomodoroTimer.h"
#include "clock/CountdownTimer.h"
#include "ui/UiLocale.h"

#if CONFIG_IDF_TARGET_ESP32S31
#include "boards/MyPaperS31/StandbyS31.h"
#endif

#include <esp_timer.h>
#include <algorithm>
#include <array>

namespace {

using ui_locale::TextId;
using ui_locale::text;
using pomodoro::Phase;
using pomodoro::State;
using pomodoro::second_us;

constexpr int header = app_status_bar::height;
constexpr int inset = 48;
constexpr int digit_width = 32;
constexpr int colon_width = 12;
constexpr int digit_height = 48;
constexpr int tab_height = 76;

pomodoro::Timer timer;

struct Rect {
    int x, y, w, h;
    bool contains(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

struct Layout {
    explicit Layout(bool countdown)
        : width(M5.Display.width()), content(M5.Display.height() - header - tab_height),
          dial_cells(countdown ? 8 : 5),
          dial_width(2 * digit_width * (countdown ? 3 : 2) + colon_width * (countdown ? 2 : 1)),
          scale(std::max(1, std::min((width - 2 * inset) / dial_width, content / 260))),
          dial_x((width - dial_width * scale) / 2), dial_y(at(29)) {}

    int width, content, dial_cells, dial_width, scale, dial_x, dial_y;

    int at(int percent) const { return header + content * percent / 100; }

    Rect tab(int index) const {
        const int half = width / 2;
        return {index * half, header + content, index ? width - half : half, tab_height};
    }

    int field_center(int index) const {
        return dial_x + (digit_width + index * (2 * digit_width + colon_width)) * scale;
    }

    Rect adjust(int field, bool increase) const {
        const int height = std::min(62, content * 8 / 100);
        const int y = at(increase ? 19 : 49) - height / 2;
        return {field_center(field) - 42, y, 84, height};
    }

    Rect button(int index) const {
        constexpr int gap = 18;
        const int available = width - 2*inset - gap;
        const int primary = available * 3 / 5;
        const int height = std::min(92, content * 14 / 100);
        return index == 0 ? Rect{inset, at(78), primary, height}
                          : Rect{inset + primary + gap, at(78), available - primary, height};
    }
};

TextId phase_label(Phase phase)
{
    switch (phase) {
        case Phase::Focus: return TextId::PomodoroFocus;
        case Phase::ShortBreak: return TextId::PomodoroShortBreak;
        case Phase::LongBreak: return TextId::PomodoroLongBreak;
    }
    return TextId::PomodoroFocus;
}

void centered(const char *value, int center_x, int center_y, int width, int px,
              uint16_t foreground = TFT_BLACK, uint16_t background = TFT_WHITE)
{
    const auto label = app_status_bar::fit(value, width, px);
    system_font::draw_on_background(M5.Display, label,
        center_x - system_font::measure(label, px) / 2,
        system_font::centered_y(label, center_y, px), px, foreground, background);
}

void centered(TextId id, int center_x, int center_y, int width, int px,
              uint16_t foreground = TFT_BLACK, uint16_t background = TFT_WHITE)
{
    centered(text(id), center_x, center_y, width, px, foreground, background);
}

class ClockActivity final : public StatusBarActivity {
public:
    void on_create() override
    {
        const auto now = esp_timer_get_time();
        timer.update(now);
        const auto current = countdown::snapshot();
        _countdown = current.alerting || current.state == countdown::State::Running ||
                     current.state == countdown::State::Paused;
        draw_page(now);
    }

    void on_show() override
    {
        if (_shown) _dirty = true;
        _shown = true;
    }

    void on_standby_resume() override { _dirty = true; }

    void loop() override
    {
        const auto now = esp_timer_get_time();
        const bool phase_changed = timer.update(now);
        if (!_countdown && phase_changed) _dirty = true;
        const auto current = countdown::snapshot();
        if (_countdown && (current.state != _last_timer_state || current.alerting != _last_alerting))
            _dirty = true;
#if CONFIG_IDF_TARGET_ESP32S31
        // A visible running countdown is active use, like audio playback.
        // Manual standby still goes through the board's normal power path.
        const bool running = _countdown ? current.state == countdown::State::Running : timer.running();
        if (running && now - _last_active >= second_us) {
            mypaper::board::s31::standby::note_user_activity();
            _last_active = now;
        }
#endif
        const int seconds = _countdown ? current.seconds : timer.remaining_seconds(now);
        if (!M5.Display.displayBusy() && !touch_input_needs_fast_poll()) {
            if (_dirty) draw_page(now);
            else if (seconds != _last_seconds) draw_tick(seconds);
        }
        StatusBarActivity::loop();
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (event.type == TouchEventType::Back) return on_key(APP_KEY_BACK);
        if (status_bar_touch(event)) return true;
        const bool tap = event.type == TouchEventType::Tap;
        if (!tap && event.type != TouchEventType::LongPress) return false;
        const Layout layout(_countdown);
        if (tap && layout.tab(0).contains(event.x, event.y)) { select_tab(false); return true; }
        if (tap && layout.tab(1).contains(event.x, event.y)) { select_tab(true); return true; }
        if (_countdown && countdown::snapshot().state == countdown::State::Ready) {
            for (int field = 0; field < 3; ++field) {
                for (const bool increase : {true, false}) {
                    if (!layout.adjust(field, increase).contains(event.x, event.y)) continue;
                    const int step = tap ? 1 : 10;
                    countdown::adjust(static_cast<countdown::Field>(field), increase ? step : -step);
                    _start_failed = false;
                    _dirty = true;
                    return true;
                }
            }
        }
        if (!tap) return false;
        for (int index = 0; index < 2; ++index) {
            if (!layout.button(index).contains(event.x, event.y)) continue;
            _focus = -1;
            activate(index);
            return true;
        }
        return false;
    }

    bool on_key(int key) override
    {
        switch (key) {
            case APP_KEY_BACK:
                ActivityManager::instance().pop();
                return true;
            case APP_KEY_EXTRA:
                select_tab(!_countdown);
                return true;
            case APP_KEY_OK:
                activate(_focus == 1 ? 1 : 0);
                return true;
            case APP_KEY_UP:
                return on_navigation_key(-1);
            case APP_KEY_DOWN:
                return on_navigation_key(1);
            default:
                return false;
        }
    }

    bool on_navigation_key(int direction) override
    {
        _focus = _focus < 0 ? (direction > 0 ? 0 : 1) : 1 - _focus;
        _dirty = true;
        return true;
    }

private:
    bool _shown = false, _dirty = true;
    bool _countdown = false, _last_alerting = false, _start_failed = false;
    countdown::State _last_timer_state = countdown::State::Ready;
    int _focus = -1, _last_seconds = -1;
#if CONFIG_IDF_TARGET_ESP32S31
    int64_t _last_active = -second_us;
#endif
    std::array<char, 8> _digits{};

    void select_tab(bool countdown)
    {
        if (countdown == _countdown) return;
        _countdown = countdown;
        _focus = -1;
        _dirty = true;
    }

    void activate(int index)
    {
        if (_countdown) {
            _start_failed = false;
            if (index == 1) countdown::reset();
            else if (_last_alerting) countdown::silence();
            else _start_failed = !countdown::toggle();
        } else {
            const auto now = esp_timer_get_time();
            if (index == 0) timer.toggle(now);
            else timer.reset(now);
        }
        _dirty = true;
    }

    // Digits have fixed advances. Preserve every cell that did not change.
    Rect draw_digits(const Layout &layout, int seconds, bool full)
    {
        auto &display = M5.Display;
        char value[8];
        const auto write_pair = [](char *out, int number) {
            out[0] = char('0' + number / 10 % 10);
            out[1] = char('0' + number % 10);
        };
        int offset = 0;
        if (_countdown) {
            write_pair(value, seconds / 3600);
            value[2] = ':';
            offset = 3;
        }
        write_pair(value + offset, seconds / 60 % 60);
        value[offset + 2] = ':';
        write_pair(value + offset + 3, seconds % 60);
        const auto style = display.getTextStyle();
        display.setTextSize(layout.scale);
        display.setTextDatum(lgfx::datum_t::top_left);
        display.setTextColor(TFT_BLACK, TFT_WHITE);
        const int height = digit_height * layout.scale;
        const int y = layout.dial_y;
        int x = layout.dial_x;
        Rect changed{0, y, 0, height};
        for (int index = 0; index < layout.dial_cells; ++index) {
            const int width = (value[index] == ':' ? colon_width : digit_width) * layout.scale;
            if (full || _digits[index] != value[index]) {
                display.fillRect(x, y, width, height, TFT_WHITE);
                const char glyph[] = {value[index], '\0'};
                display.drawString(glyph, x, y, &lgfx::fonts::Font7);
                if (!changed.w) changed.x = x;
                changed.w = x + width - changed.x;
                _digits[index] = value[index];
            }
            x += width;
        }
        display.setTextStyle(style);
        _last_seconds = seconds;
        return changed;
    }

    void draw_tick(int seconds)
    {
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        const auto changed = draw_digits(Layout(_countdown), seconds, false);
        if (changed.w) M5.Display.display(changed.x, changed.y, changed.w, changed.h);
        M5.Display.endWrite();
    }

    void draw_pomodoro(const Layout &layout, int64_t now, int px)
    {
        const int mid = layout.width / 2;
        auto &display = M5.Display;
        centered(phase_label(timer.phase()), mid, layout.at(20), layout.width-2*inset, std::min(px+8, 48));
        draw_digits(layout, timer.remaining_seconds(now), true);

        if (const auto completed = timer.completed())
            centered(*completed == Phase::Focus ? TextId::PomodoroFocusDone : TextId::PomodoroBreakDone,
                     mid, layout.at(50), layout.width-2*inset, px);
        else if (timer.state() == State::Paused)
            centered(TextId::Paused, mid, layout.at(50), layout.width-2*inset, px);

        centered(TextId::PomodoroRounds, mid, layout.at(58), layout.width-2*inset, px);
        const int dot_y = layout.at(64);
        constexpr int dot_gap = 44;
        for (int round = 0; round < pomodoro::cycle_size; ++round) {
            const int x = mid + (2*round - pomodoro::cycle_size + 1) * dot_gap / 2;
            if (round < timer.rounds()) display.fillCircle(x, dot_y, 10, TFT_BLACK);
            else {
                display.drawCircle(x, dot_y, 10, TFT_BLACK);
                display.drawCircle(x, dot_y, 9, TFT_BLACK);
            }
        }

    }

    void draw_countdown(const Layout &layout, const countdown::Snapshot &current, int px)
    {
        auto &display = M5.Display;
        draw_digits(layout, current.seconds, true);
        if (current.state == countdown::State::Ready) {
            constexpr TextId fields[] = {TextId::ClockHours, TextId::ClockMinutes, TextId::ClockSeconds};
            for (int field = 0; field < 3; ++field) {
                for (const bool increase : {true, false}) {
                    const auto box = layout.adjust(field, increase);
                    display.drawRoundRect(box.x, box.y, box.w, box.h, 8, TFT_BLACK);
                    centered(increase ? "+" : "-", layout.field_center(field),
                             box.y + box.h / 2, box.w - 12, px);
                }
                centered(fields[field], layout.field_center(field), layout.at(60),
                         2 * digit_width * layout.scale, px);
            }
        } else if (current.state == countdown::State::Paused || current.state == countdown::State::Finished) {
            centered(current.state == countdown::State::Paused ? TextId::Paused : TextId::ClockTimerDone,
                     layout.width / 2, layout.at(53), layout.width - 2 * inset, px);
        }
        if (_start_failed) {
            centered(TextId::ClockTimerUnavailable, layout.width / 2, layout.at(69),
                     layout.width - 2 * inset, px);
        }
    }

    void draw_buttons(const Layout &layout, TextId primary, int px)
    {
        auto &display = M5.Display;
        const TextId labels[] = {primary, TextId::PomodoroReset};
        for (int index = 0; index < 2; ++index) {
            const auto box = layout.button(index);
            const bool filled = index == 0;
            if (filled) display.fillRoundRect(box.x, box.y, box.w, box.h, 12, TFT_BLACK);
            else display.drawRoundRect(box.x, box.y, box.w, box.h, 12, TFT_BLACK);
            centered(labels[index], box.x + box.w/2, box.y + box.h/2, box.w-24, px,
                     filled ? TFT_WHITE : TFT_BLACK, filled ? TFT_BLACK : TFT_WHITE);
            if (_focus == index)
                display.fillRect(box.x + box.w/2 - 18, box.y + box.h + 8, 36, 4, TFT_BLACK);
        }
    }

    void draw_tabs(const Layout &layout, int px)
    {
        auto &display = M5.Display;
        constexpr TextId labels[] = {TextId::ClockPomodoroTab, TextId::ClockTimerTab};
        display.drawFastHLine(0, layout.tab(0).y, layout.width, TFT_BLACK);
        for (int index = 0; index < 2; ++index) {
            const auto box = layout.tab(index);
            const int mid = box.x + box.w / 2;
            centered(labels[index], mid, box.y + box.h / 2, box.w - 24, std::min(px, 42));
            if (index == int(_countdown)) display.fillRect(mid - 26, box.y + box.h - 9, 52, 4, TFT_BLACK);
        }
    }

    void draw_page(int64_t now)
    {
        const Layout layout(_countdown);
        const int px = system_font::pixel_size();
        auto &display = M5.Display;
        display.startWrite();
        display.setEpdMode(epd_mode_t::epd_text);
        display.fillScreen(TFT_WHITE);
        draw_header(text(TextId::Clock));
        TextId primary = TextId::PomodoroStart;
        if (_countdown) {
            const auto current = countdown::snapshot();
            _last_timer_state = current.state;
            _last_alerting = current.alerting;
            draw_countdown(layout, current, px);
            if (current.alerting) primary = TextId::ClockSilence;
            else if (current.state == countdown::State::Running) primary = TextId::PomodoroPause;
            else if (current.state == countdown::State::Paused) primary = TextId::PomodoroResume;
        } else {
            draw_pomodoro(layout, now, px);
            if (timer.running()) primary = TextId::PomodoroPause;
            else if (timer.state() == State::Paused) primary = TextId::PomodoroResume;
        }
        draw_buttons(layout, primary, px);
        draw_tabs(layout, px);
        display.display();
        display.endWrite();
        _dirty = false;
    }
};

} // namespace

void launch_clock() { ActivityManager::instance().push(new ClockActivity()); }
