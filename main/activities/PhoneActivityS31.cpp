#include "activities/PhoneActivity.h"

#include "activities/ActivityManager.h"
#include "boards/MyPaperS31/StandbyS31.h"
#include "activities/StatusBarActivity.h"
#include "activities/TextInputActivity.h"
#include "audio/S31CallAudio.h"
#include "boards/MyPaperS31/cellular/PhoneCallS31.h"
#include "boards/MyPaperS31/cellular/NotificationsS31.h"
#include "modem/cellular_network.h"
#include "time/time_basis.h"
#include "ui/BottomTabBar.h"
#include "ui/SystemFont.h"
#include "ui/UiIconData.h"
#include "ui/UiLocale.h"
#include "ui/calculator_icons_1bpp.h"
#include "ui/phone_dial_icon_1bpp.h"
#include <esp_timer.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {
namespace phone = mypaper::board::s31::phone;
using ui_locale::TextId;
using ui_locale::text;

constexpr int pad = 24;
constexpr int content_y = app_status_bar::height;
constexpr bottom_tab_bar::Tab<IconBitmap1bpp> phone_tabs[] = {
    {TextId::Dial, &ui_icons::tab_keypad},
    {TextId::PhoneContacts, &ui_icons::tab_contacts},
    {TextId::CallHistory, &ui_icons::tab_history},
};
constexpr int footer_height = 110;
constexpr int min_row_height = 108;
constexpr size_t max_contacts = 100, max_name = 72;
constexpr char keys[] = "123456789*0#";
constexpr int digit_key_count = sizeof(keys) - 1;
constexpr int plus_key = digit_key_count;
constexpr int call_key = plus_key + 1;
constexpr int delete_key = call_key + 1;
constexpr char contacts_path[] = "/sdcard/.reader/s31-contacts.tsv";
constexpr char contacts_backup[] = "/sdcard/.reader/s31-contacts.bak";
constexpr char contacts_work[] = "/sdcard/.reader/s31-contacts.tmp";

enum class View { Dial, Contacts, History, Contact };
enum class Exit { None, Back, Home };

struct Contact { std::string name, number; };

std::string_view mainland_mobile(std::string_view number)
{
    if (number.size() == 14 && number.substr(0, 3) == "+86") number.remove_prefix(3);
    else if (number.size() == 15 && number.substr(0, 4) == "0086") number.remove_prefix(4);
    else if (number.size() == 13 && number.substr(0, 2) == "86") number.remove_prefix(2);
    if (number.size() != 11 || number.front() != '1' ||
        number.find_first_not_of("0123456789") != std::string_view::npos) return {};
    return number;
}

const char *caller_label(const std::vector<Contact> &contacts, const char *number)
{
    const std::string_view raw(number);
    if (raw.empty() || raw == "?") return text(TextId::UnknownCaller);
    const auto mobile = mainland_mobile(raw);
    const char *fallback = number;
    for (const auto &contact : contacts) {
        if (contact.number == raw) return contact.name.c_str();
        if (fallback == number && !mobile.empty() && mainland_mobile(contact.number) == mobile)
            fallback = contact.name.c_str();
    }
    return fallback;
}

bool valid_name(const std::string &name)
{
    return name.size() <= max_name && name.find_first_not_of(' ') != std::string::npos &&
           name.find_first_of("\r\n\t") == std::string::npos;
}

std::vector<Contact> load_contacts()
{
    FILE *file = std::fopen(contacts_path, "rb");
    if (!file && errno == ENOENT) file = std::fopen(contacts_backup, "rb");
    if (!file) return {};
    std::vector<Contact> contacts;
    char line[128];
    while (contacts.size() < max_contacts && std::fgets(line, sizeof(line), file)) {
        std::string row(line);
        row.erase(row.find_last_not_of("\r\n") + 1);
        const size_t tab = row.find('\t');
        if (tab == std::string::npos) continue;
        Contact item{row.substr(0, tab), row.substr(tab + 1)};
        if (valid_name(item.name) && phone::valid_number(item.number)) contacts.push_back(std::move(item));
    }
    std::fclose(file);
    return contacts;
}

bool write_contacts(const std::vector<Contact> &contacts)
{
    mkdir("/sdcard/.reader", 0775);
    FILE *file = std::fopen(contacts_work, "wb");
    if (!file) return false;
    bool written = true;
    for (const auto &contact : contacts) {
        if (std::fprintf(file, "%s\t%s\n", contact.name.c_str(), contact.number.c_str()) < 0) {
            written = false;
            break;
        }
    }
    if (std::fclose(file) != 0) written = false;
    if (written) {
        struct stat info{};
        const bool exists = stat(contacts_path, &info) == 0;
        if (exists) {
            std::remove(contacts_backup);
            if (std::rename(contacts_path, contacts_backup) != 0) written = false;
        } else if (errno != ENOENT) {
            written = false;
        }
        if (written && std::rename(contacts_work, contacts_path) == 0) {
            std::remove(contacts_backup);
            return true;
        }
        if (written && exists) std::rename(contacts_backup, contacts_path);
    }
    std::remove(contacts_work);
    return false;
}

TextId label(phone::Result result)
{
    using R = phone::Result;
    switch (result) {
        case R::None: return TextId::Count;
        case R::Ended: return TextId::CallEnded;
        case R::NeedCellular: return TextId::PhoneSwitchToCellular;
        case R::NeedExternalSim: return TextId::PhoneUseExternalSim;
        case R::NotReady: return TextId::PhoneAtNotReady;
        case R::AudioFailed: return TextId::PhoneAudioRouteFailed;
        case R::DialFailed: return TextId::PhoneDialFailed;
        case R::Busy: return TextId::PhoneLineBusy;
        case R::NoVolte: return TextId::PhoneNoVolte;
        case R::NetworkLost: return TextId::PhoneNetworkLost;
        case R::HangupFailed: return TextId::PhoneHangupFailed;
    }
    return TextId::Count;
}

TextId phase_label(phone::Phase phase)
{
    using P = phone::Phase;
    switch (phase) {
        case P::Preparing: return TextId::PhonePreparing;
        case P::Dialing: return TextId::Dialing;
        case P::Ringing: return TextId::Ringing;
        case P::Incoming: return TextId::IncomingCall;
        case P::Answering: return TextId::Answering;
        case P::Active: return TextId::Connected;
        case P::Ending: return TextId::HangingUp;
        case P::Idle: return TextId::Count;
    }
    return TextId::Count;
}

std::string duration_text(uint32_t seconds)
{
    char duration[24];
    std::snprintf(duration, sizeof(duration), "%02lu:%02lu:%02lu",
                  static_cast<unsigned long>(seconds / 3600),
                  static_cast<unsigned long>(seconds / 60 % 60),
                  static_cast<unsigned long>(seconds % 60));
    return duration;
}

Activity *visible_phone = nullptr;

class PhoneActivityS31 final : public StatusBarActivity {
public:
    explicit PhoneActivityS31(bool auto_open = false) : _auto_open(auto_open) {}
    ~PhoneActivityS31() override { if (visible_phone == this) on_hide(); }
    void on_create() override
    {
        _snapshot = phone::snapshot();
        _contacts = load_contacts();
        if (!_auto_open) {
            mypaper::board::s31::notifications::clear_missed_calls();
            _records = phone::history();
        }
    }
    void on_show() override
    {
        visible_phone = this;
        _dirty = true;
    }
    void on_hide() override
    {
        if (visible_phone == this) visible_phone = nullptr;
        phone::hangup();
    }
    void on_standby_enter() override {}
    void on_standby_resume() override { on_show(); }

    void loop() override
    {
        const auto next = phone::snapshot();
        if (next.phase == phone::Phase::Incoming) _view = View::Dial;
        if (next.revision != _snapshot.revision) {
            if (!_auto_open && next.phase == phone::Phase::Idle) _records = phone::history();
            _message = label(next.result);
            _snapshot = next;
            if (next.result == phone::Result::HangupFailed) _exit = Exit::None;
            _dirty = true;
        } else if (next.tone_revision != _snapshot.tone_revision) {
            _snapshot = next;
            _tone_feedback = std::string(text(next.tone_sent ? TextId::SentTonePrefix : TextId::ToneFailedPrefix)) +
                             next.last_tone;
            _tone_dirty = _keypad_visible;
        }
        if (!connected()) {
            _keypad_visible = _tone_dirty = false;
            _tone_feedback.clear();
            _record_attempted = false;
            _record_start_failed = false;
        } else if (_record_attempted) {
            const auto state = s31_call_audio::recording_state();
            if (_recording != state) {
                _recording = state;
                _dirty = true;
            }
        }
        if (_auto_open && !in_call() && _exit == Exit::None) _exit = Exit::Back;
        if (_exit != Exit::None && !in_call()) {
            auto &manager = ActivityManager::instance();
            if (_exit == Exit::Home) manager.pop_to_root();
            else manager.pop();
            return;
        }
        if (M5.Display.displayBusy() || touch_input_needs_fast_poll()) return;
        if (_dirty) { draw(); return; }
        if (_number_dirty) { draw_number(true); return; }
        if (_tone_dirty) { draw_tone_feedback(true); return; }
        if (connected() && _message == TextId::Count &&
            elapsed() != _shown_elapsed) {
            draw_duration(true);
            return;
        }
        StatusBarActivity::loop();
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (event.type == TouchEventType::Back) return back();
        if (_exit != Exit::None) return true;
        const int w = M5.Display.width();
        if ((event.type == TouchEventType::SwipeUp || event.type == TouchEventType::SwipeDown) &&
            (_view == View::History || _view == View::Contacts)) {
            return turn_list(event.type == TouchEventType::SwipeUp ? 1 : -1);
        }
        if (event.type == TouchEventType::LongPress && _view == View::Dial && !in_call()) {
            const int index = key_index(event.x, event.y);
            if (index >= 0 && index < digit_key_count && keys[index] == '0') {
                append_digit('+');
                return true;
            }
            if (index == delete_key) {
                clear_number();
                return true;
            }
            return false;
        }
        if (event.type != TouchEventType::Tap) return false;
        if (status_bar_touch(event)) return true;
        const int tab = bottom_tab_bar::layout(phone_tabs).tab_at(event.x, event.y);
        if (tab >= 0) {
            if (!in_call()) switch_tab(static_cast<View>(tab));
            return true;
        }
        if (event.y < content_y) return true;
        if (_view == View::Dial) {
            if (in_call()) {
                if (event.y >= footer_y()) {
                    if (_snapshot.phase == phone::Phase::Incoming && event.x < w / 2) {
                        phone::answer();
                    } else if (connected()) {
                        const int button = std::clamp(event.x * 3 / w, 0, 2);
                        if (button == 0) {
                            _keypad_visible = !_keypad_visible;
                            _dirty = true;
                        } else if (button == 1) {
                            toggle_recording();
                        } else phone::hangup();
                    } else phone::hangup();
                } else if (connected() && _keypad_visible) {
                    const int index = key_index(event.x, event.y);
                    if (index >= 0) send_key(keys[index]);
                }
            } else {
                const int index = key_index(event.x, event.y);
                if (index < 0) return true;
                if (index < digit_key_count) append_digit(keys[index]);
                else if (index == call_key) place_call();
                else if (index == plus_key) append_digit('+');
                else if (index == delete_key && !_number.empty()) {
                    _number.pop_back();
                    mark_number();
                }
            }
        } else if (_view == View::Contact) {
            contact_touch(event.x, event.y);
        } else if (event.y >= list_bottom()) {
            if (_view == View::Contacts && _contacts.size() < max_contacts) open_contact(_contacts.size());
        } else {
            const size_t index = _offset + (event.y - content_y) / row_height();
            if (index < _offset + page_size()) {
                if (_view == View::Contacts && index < _contacts.size()) open_contact(index);
                if (_view == View::History && index < _records.size()) fill_number(_records[index].number);
            }
        }
        return true;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) return back();
        if (key != APP_KEY_OK || _view != View::Dial) return false;
        if (_exit != Exit::None) return true;
        if (_snapshot.phase == phone::Phase::Incoming) phone::answer();
        else if (in_call()) phone::hangup();
        else place_call();
        return true;
    }
    bool on_navigation_key(int direction) override
    {
        if (_view != View::Contacts && _view != View::History) return false;
        return turn_list(direction);
    }
    bool on_cover_home_key() override { leave(Exit::Home); return true; }

private:
    View _view = View::Dial;
    Exit _exit = Exit::None;
    phone::Snapshot _snapshot;
    TextId _message = TextId::Count;
    std::vector<Contact> _contacts;
    std::vector<phone::Record> _records;
    std::string _number, _tone_feedback;
    Contact _draft;
    size_t _offset = 0, _contact_index = 0;
    uint32_t _shown_elapsed = 0;
    bool _dirty = true, _number_dirty = false, _confirm_delete = false;
    bool _auto_open;
    bool _keypad_visible = false, _tone_dirty = false;
    bool _record_attempted = false, _record_start_failed = false;
    s31_call_audio::Recording _recording = s31_call_audio::Recording::Idle;

    void toggle_recording()
    {
        using s31_call_audio::Recording;
        const auto state = s31_call_audio::recording_state();
        if (state == Recording::Saving) return;
        if (state == Recording::Starting || state == Recording::Active) {
            s31_call_audio::stop_recording();
        } else {
            _record_start_failed = s31_call_audio::start_recording() != ESP_OK;
        }
        _record_attempted = true;
        _recording = s31_call_audio::recording_state();
        _dirty = true;
    }

    TextId recording_label() const
    {
        using s31_call_audio::Recording;
        if (!_record_attempted) return TextId::CallRecord;
        if (_record_start_failed) return TextId::CallRecordingFailed;
        switch (_recording) {
        case Recording::Starting: return TextId::CallRecordingStarting;
        case Recording::Active: return TextId::CallStopRecording;
        case Recording::Saving: return TextId::CallRecordingSaving;
        case Recording::Failed: return TextId::CallRecordingFailed;
        default: return TextId::CallRecord;
        }
    }

    bool in_call() const { return _snapshot.phase != phone::Phase::Idle; }
    bool connected() const { return _snapshot.phase == phone::Phase::Active; }
    int tabs_top() const { return bottom_tab_bar::layout(phone_tabs).top(); }
    int footer_y() const { return tabs_top() - footer_height; }
    int keypad_top() const { return content_y + (connected() ? 304 : 174); }
    int keypad_rows() const { return in_call() ? 4 : 5; }
    int keypad_bottom() const { return in_call() ? footer_y() : tabs_top(); }
    int list_bottom() const { return _view == View::History ? tabs_top() : footer_y(); }
    int detail_offset() const { return std::max(54, system_font::line_height() + 8); }
    int row_height() const { return std::max(min_row_height, detail_offset() + system_font::line_height() + 4); }
    size_t page_size() const { return size_t(std::max(1, (list_bottom() - content_y) / row_height())); }

    uint32_t elapsed() const
    {
        return _snapshot.connected_us ? (esp_timer_get_time() - _snapshot.connected_us) / 1000000 : 0;
    }

    int key_index(int x, int y) const
    {
        const int w = M5.Display.width();
        const int top = keypad_top(), bottom = keypad_bottom();
        if (x < pad || x >= w - pad || y < top || y >= bottom) return -1;
        // Match the rounded cell boundaries used for drawing the grid.
        const int row = ((y - top + 1) * keypad_rows() - 1) / (bottom - top);
        const int col = ((x - pad + 1) * 3 - 1) / (w - 2 * pad);
        return row * 3 + col;
    }

    bool turn_list(int delta)
    {
        const size_t size = _view == View::History ? _records.size() : _contacts.size();
        if (delta > 0 && _offset + page_size() < size) _offset += page_size();
        else if (delta < 0 && _offset > 0) _offset -= page_size();
        else return false;
        _dirty = true;
        return true;
    }

    void switch_tab(View view)
    {
        _view = view;
        _message = TextId::Count;
        _offset = 0;
        _dirty = true;
    }

    void leave(Exit exit)
    {
        _exit = exit;
        if (in_call()) phone::hangup();
    }

    bool back()
    {
        if (_view == View::Contact) {
            _view = View::Contacts;
            _confirm_delete = false;
            _message = TextId::Count;
            _dirty = true;
        } else leave(Exit::Back);
        return true;
    }

    void place_call()
    {
        if (!phone::valid_number(_number)) {
            _message = TextId::PhoneInvalidNumber;
        } else {
            _message = label(phone::dial(_number));
            const auto next = phone::snapshot();
            if (next.phase != phone::Phase::Idle) _snapshot = next;
        }
        _dirty = true;
    }

    void send_key(char digit)
    {
        const auto result = phone::queue_tone(digit);
        if (result == ESP_OK) return;
        _tone_feedback = result == ESP_ERR_NO_MEM ? text(TextId::ToneQueueFull)
            : std::string(text(TextId::ToneFailedPrefix)) + digit;
        _tone_dirty = true;
    }

    void mark_number()
    {
        if (_message != TextId::Count) _dirty = true;
        _message = TextId::Count;
        _number_dirty = true;
    }
    void append_digit(char digit)
    {
        if (_number.size() < phone::max_number && (digit != '+' || _number.empty())) {
            _number += digit;
            mark_number();
        }
    }
    void clear_number() { _number.clear(); mark_number(); }
    void fill_number(std::string number)
    {
        _number = std::move(number);
        switch_tab(View::Dial);
    }

    void open_contact(size_t index)
    {
        _contact_index = index;
        _draft = index < _contacts.size() ? _contacts[index] : Contact{};
        _view = View::Contact;
        _message = TextId::Count;
        _confirm_delete = false;
        _dirty = true;
    }
    void edit_contact_field(bool name)
    {
        TextInputOptions options;
        options.title = text(name ? TextId::PhoneContactName : TextId::RecipientPhoneNumber);
        options.initial_text = name ? _draft.name : _draft.number;
        options.max_bytes = name ? max_name : phone::max_number;
        options.start_in_chinese = name;
        options.text_refresh = options.unified_status_bar = true;
        options.validate = [name](const std::string &value) -> std::string {
            const bool valid = name ? valid_name(value) : phone::valid_number(value);
            return valid ? "" : text(name ? TextId::FeedNameInvalid : TextId::PhoneInvalidNumber);
        };
        launch_text_input(options, [this, name](const std::string &value) {
            (name ? _draft.name : _draft.number) = value;
            _message = TextId::Count;
        });
    }
    void save_contact(bool remove)
    {
        if (!remove && (!valid_name(_draft.name) || !phone::valid_number(_draft.number))) {
            _message = !valid_name(_draft.name) ? TextId::FeedNameInvalid : TextId::PhoneInvalidNumber;
        } else {
            auto updated = _contacts;
            if (remove) updated.erase(updated.begin() + _contact_index);
            else if (_contact_index == updated.size()) updated.push_back(_draft);
            else updated[_contact_index] = _draft;
            if (write_contacts(updated)) {
                _contacts = std::move(updated);
                if (_offset > 0 && _offset >= _contacts.size()) _offset -= page_size();
                _view = View::Contacts;
                _message = TextId::Count;
            } else _message = TextId::PhoneContactsSaveFailed;
        }
        _confirm_delete = false;
        _dirty = true;
    }
    void contact_touch(int x, int y)
    {
        const int w = M5.Display.width();
        if (_confirm_delete) {
            if (y < footer_y()) return;
            if (x >= w / 2) save_contact(true);
            else { _confirm_delete = false; _dirty = true; }
        } else if (y < content_y + 2 * row_height()) {
            edit_contact_field(y < content_y + row_height());
        } else if (y >= footer_y()) {
            if (_contact_index >= _contacts.size() || (x >= w / 3 && x < 2 * w / 3)) {
                save_contact(false);
            } else if (x < w / 3) {
                fill_number(_contacts[_contact_index].number);
            } else {
                _confirm_delete = _dirty = true;
            }
        }
    }

    void begin()
    {
        M5.Display.startWrite();
        M5.Display.setDither(false);
        M5.Display.setEpdMode(epd_mode_t::epd_text);
    }
    void center(const std::string &value, int x, int y, int width)
    {
        system_font::draw_center(M5.Display, system_font::ellipsize(value, width),
                                 x, y - system_font::line_height() / 2, TFT_BLACK);
    }
    void line(int y)
    {
        M5.Display.drawFastHLine(pad, y, M5.Display.width() - 2 * pad, TFT_BLACK);
    }
    void draw_number(bool partial)
    {
        const int w = M5.Display.width(), y = content_y + (in_call() ? 70 : 12), h = 84;
        if (partial) {
            begin();
            M5.Display.fillRect(pad, y, w - 2 * pad, h, TFT_WHITE);
        }
        const std::string number = in_call() && _snapshot.incoming
            ? caller_label(_contacts, _snapshot.caller)
            : (_number.empty() ? text(TextId::EnterNumber) : _number);
        center(number, w / 2, y + h / 2, w - 2 * pad);
        if (partial) {
            M5.Display.display(pad, y, w - 2 * pad, h);
            M5.Display.endWrite();
        }
        _number_dirty = false;
    }
    void draw_duration(bool partial)
    {
        const int w = M5.Display.width(), y = content_y + 161, h = 68;
        const uint32_t seconds = elapsed();
        if (partial) {
            begin();
            M5.Display.fillRect(pad, y, w - 2 * pad, h, TFT_WHITE);
        }
        center(duration_text(seconds), w / 2, y + h / 2, w - 2 * pad);
        if (partial) {
            M5.Display.display(pad, y, w - 2 * pad, h);
            M5.Display.endWrite();
        }
        _shown_elapsed = seconds;
    }
    void draw_tone_feedback(bool partial)
    {
        const int w = M5.Display.width(), y = content_y + 232, h = 68;
        if (partial) {
            begin();
            M5.Display.fillRect(pad, y, w - 2 * pad, h, TFT_WHITE);
        }
        center(_tone_feedback.empty() ? text(TextId::ServiceOptionHint) : _tone_feedback,
               w / 2, y + h / 2, w - 2 * pad);
        if (partial) {
            M5.Display.display(pad, y, w - 2 * pad, h);
            M5.Display.endWrite();
        }
        _tone_dirty = false;
    }
    void draw_keypad(int w)
    {
        const int top = keypad_top(), height = keypad_bottom() - top;
        const int rows = keypad_rows(), width = w - 2 * pad;
        for (int r = 0; r < rows; ++r) {
            const int y = top + r * height / rows;
            const int cell_h = top + (r + 1) * height / rows - y;
            line(y);
            for (int c = 0; c < 3; ++c) {
                const int x = pad + c * width / 3;
                const int cell_w = pad + (c + 1) * width / 3 - x;
                const int cx = x + cell_w / 2, cy = y + cell_h / 2;
                const int index = r * 3 + c;
                if (index == delete_key) {
                    draw_icon_1bpp(M5.Display, calculator_icons::delete_icon, cx, cy);
                } else if (index == call_key) {
                    draw_icon_1bpp(M5.Display, phone_icons::dial, cx, cy);
                } else {
                    center(std::string(1, index == plus_key ? '+' : keys[index]), cx, cy, cell_w);
                }
                if (c != 0) M5.Display.drawFastVLine(x, y + 10, cell_h - 20, TFT_BLACK);
            }
        }
    }
    void draw_dial(int w)
    {
        const auto status = phase_label(_snapshot.phase);
        if (status != TextId::Count)
            center(text(status), w / 2, content_y + 38, w - 2 * pad);
        draw_number(false);
        if (connected() && _message == TextId::Count) draw_duration(false);
        if (_message != TextId::Count)
            center(text(_message), w / 2, content_y + (in_call() ? 194 : 126), w - 2 * pad);
        const int button_y = footer_y() + 55;
        if (connected()) {
            if (_keypad_visible) {
                draw_tone_feedback(false);
                draw_keypad(w);
            }
            center(text(_keypad_visible ? TextId::HideKeypad : TextId::Keypad), w / 6, button_y, w / 3 - 12);
            center(text(recording_label()), w / 2, button_y, w / 3 - 12);
            center(text(TextId::HangUp), w * 5 / 6, button_y, w / 3 - 12);
        } else if (_snapshot.phase == phone::Phase::Incoming) {
            center(text(TextId::Answer), w / 4, button_y, w / 2 - pad);
            center(text(TextId::Reject), w * 3 / 4, button_y, w / 2 - pad);
        } else if (in_call()) {
            center(text(TextId::HangUp), w / 2, button_y, w - 2 * pad);
        } else {
            draw_keypad(w);
        }
    }
    void list_row(int w, int y, const std::string &title, const std::string &detail,
                  const phone::Record *call = nullptr)
    {
        constexpr int marker_gap = 12, arrow_width = 22;
        const bool missed = call && call->incoming && !call->answered;
        const int marker_width = missed ? system_font::measure("?") : arrow_width;
        const int title_y = y + 4;
        const int width = w - 2 * pad;
        const auto first = system_font::ellipsize(title, width - (call ? marker_gap + marker_width : 0));
        system_font::draw_left(M5.Display, first, pad, title_y);
        if (call) {
            const int px = system_font::pixel_size();
            const int x = pad + system_font::measure(first, px) + marker_gap;
            const int cy = title_y - system_font::centered_y(first, 0, px);
            if (missed) {
                system_font::draw_left_sized(M5.Display, "?", x, system_font::centered_y("?", cy, px), px);
            } else {
                const auto &icon = call->incoming ? ui_icons::incoming_call : ui_icons::outgoing_call;
                draw_icon_1bpp(M5.Display, icon, x + arrow_width / 2, cy);
            }
        }
        system_font::draw_left(M5.Display, system_font::ellipsize(detail, width), pad, y + detail_offset());
        line(y + row_height() - 1);
    }
    void draw_list(int w)
    {
        const bool contacts = _view == View::Contacts;
        const size_t size = contacts ? _contacts.size() : _records.size();
        for (size_t row = 0; row < page_size() && _offset + row < size; ++row) {
            const size_t index = _offset + row;
            const int y = content_y + row * row_height();
            if (contacts) list_row(w, y, _contacts[index].name, _contacts[index].number);
            else {
                const auto &entry = _records[index];
                char when[40]{};
                const bool valid = entry.timestamp >= 1577836800LL &&
                                   time_basis_format_utc(entry.timestamp, when, sizeof(when), nullptr);
                const std::string detail = std::string(valid ? when : text(TextId::TimeUnknown)) +
                    "   " + duration_text(entry.duration);
                list_row(w, y, caller_label(_contacts, entry.number), detail, &entry);
            }
        }
        if (size == 0) center(text(contacts ? TextId::PhoneNoContacts : TextId::NoCallHistory),
                              w / 2, content_y + row_height(), w - 2 * pad);
        if (contacts && _contacts.size() < max_contacts)
            center(text(TextId::PhoneAddContact), w / 2, footer_y() + 55, w - 2 * pad);
    }
    void draw_contact(int w)
    {
        if (_confirm_delete) {
            center(text(TextId::PhoneDeleteContactQuestion), w / 2, content_y + row_height(), w - 2 * pad);
            center(text(TextId::Cancel), w / 4, footer_y() + 55, w / 2 - pad);
            center(text(TextId::Delete), w * 3 / 4, footer_y() + 55, w / 2 - pad);
            return;
        }
        list_row(w, content_y, text(TextId::PhoneContactName), _draft.name);
        list_row(w, content_y + row_height(), text(TextId::RecipientPhoneNumber), _draft.number);
        if (_message != TextId::Count)
            center(text(_message), w / 2, content_y + row_height() * 3, w - 2 * pad);
        center(text(TextId::Save), w / 2, footer_y() + 55, w / 3 - pad);
        if (_contact_index < _contacts.size()) {
            center(text(TextId::Dial), w / 6, footer_y() + 55, w / 3 - pad);
            center(text(TextId::Delete), w * 5 / 6, footer_y() + 55, w / 3 - pad);
        }
    }
    void draw()
    {
        const int w = M5.Display.width();
        begin();
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(text(TextId::Phone));
        const auto selected = _view == View::Contact ? View::Contacts : _view;
        bottom_tab_bar::draw(phone_tabs, int(selected));
        if (_view != View::History && (_view != View::Dial || in_call())) line(footer_y());
        if (_view == View::Dial) draw_dial(w);
        else if (_view == View::Contact) draw_contact(w);
        else draw_list(w);
        M5.Display.display();
        M5.Display.endWrite();
        _dirty = false;
    }
};
} // namespace

void launch_s31_phone()
{
    if (cellular_network_available()) ActivityManager::instance().push(new PhoneActivityS31);
}

bool service_s31_incoming_call()
{
    auto &manager = ActivityManager::instance();
    if (phone::snapshot().phase != phone::Phase::Incoming) return false;
    if (visible_phone) {
        if (!manager.has_overlay()) return false;
        manager.dismiss_overlay(true);
    } else {
        mypaper::board::s31::standby::interrupt_for_call();
        manager.push(new PhoneActivityS31(true));
    }
    return true;
}
