#include "activities/SettingActivity.h"
#include "ui/BookshelfPreferences.h"
#include <sdkconfig.h>
#include "activities/SystemFontSettingsActivity.h"
#include "activities/ReaderBackgroundPickerActivity.h"
#include "ui/standby_wallpaper.h"
#include "ui/ListFocus.h"

#include "activities/StatusBarActivity.h"
#include "activities/WeatherActivity.h"
#include "weather/Weather.h"
#include "activities/ActivityManager.h"
#include "activities/EpdDiagnosticActivity.h"
#include "activities/RssReaderActivity.h"
#if CONFIG_IDF_TARGET_ESP32S31
#include "activities/EmulatorActivity.h"
#include "activities/XhsReaderActivity.h"
#endif
#include "activities/TextInputActivity.h"
#include "deepseek/DeepSeekConfig.h"
#include "deepseek/DeepSeekClient.h"
#include "deepseek/ReaderTranslation.h"
#include "frontlight/frontlight.h"
#include "ui/FrontlightControls.h"
#if CONFIG_IDF_TARGET_ESP32S31
#include "ui/ControlCenter.h"
#include "ui/UiIconData.h"
#include "boards/MyPaperS31/BluetoothRadio.h"
#include "boards/MyPaperS31/ChargerState.h"
#include "boards/MyPaperS31/UsbAudioPort.h"
#include "audio/audio_radio.h"
#include <esp_app_desc.h>
#endif
#include "map/AmapConfig.h"
#include "map/MapCache.h"
#include "activities/OfflineMapPickerActivity.h"
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
#include "activities/PhoneRingtonePickerActivity.h"
#include "audio/phone_ringtone.h"
#endif
#include "storage/app_paths.h"
#include "storage/settings_reset.h"
#include <esp_system.h>
#include "time/time_basis.h"
#include "ui/SystemFont.h"
#include "ui/HeaderLayout.h"
#include "ui/UiLocale.h"
#include "ui/VirtualKeyboard.h"
#include "ui/home_preferences.h"
#include "wifi/wifi_setting.h"
#include "modem/cellular_network.h"

#include <M5Unified.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "time/network_time.h"
#if CONFIG_IDF_TARGET_ESP32S31
#include "boards/MyPaperS31/StandbyS31.h"
#endif

#include <algorithm>
#include <atomic>
#include <memory>
#include <new>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

namespace {

constexpr int HEADER_H = app_status_bar::height;
constexpr int PAD = 20;
constexpr int SETTINGS_ROW_H = 110;
#if !CONFIG_IDF_TARGET_ESP32S31
constexpr int SETTINGS_ROW_Y = HEADER_H;
constexpr int SETTINGS_ROW_GAP = 0;
enum SettingItemIndex {
    SETTINGS_LANGUAGE,
    SETTINGS_SYSTEM_FONT,
    SETTINGS_NETWORK,
#if CONFIG_IDF_TARGET_ESP32S31
    SETTINGS_STANDBY_WALLPAPER,
    SETTINGS_AUTO_STANDBY,
#endif
    SETTINGS_FRONTLIGHT,
    SETTINGS_APPS,
    SETTINGS_EPD_DIAGNOSTICS,
#if CONFIG_IDF_TARGET_ESP32S31
    SETTINGS_LABORATORY,
#endif
    SETTINGS_RSS_CACHE,
    SETTINGS_DATE_TIME,
    SETTINGS_HOME_ICON_FRAMES,
    SETTINGS_RESTORE_DEFAULTS,
    SETTINGS_ITEM_COUNT,
};
constexpr int SETTINGS_VISIBLE_ROWS = 9;
#endif

constexpr int SCAN_TOP = HEADER_H;
constexpr int SCAN_ROW_H = 92;
constexpr int SCAN_FOOTER_Y = 1102;
constexpr int SCAN_FOOTER_H = 82;

const char *TAG = "SETTINGS";

struct AccessPoint {
    std::string ssid;
    int rssi = -127;
    int channel = 0;
    bool secured = true;
};

class WifiSettingsActivity final : public StatusBarActivity {
public:
    ~WifiSettingsActivity() override
    {
        shutdown_wifi();
    }

    void on_create() override
    {
        scan_networks(true);
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            go_back();
            return true;
        }

        if (_view == View::Scan) return scan_touch(event);
        if (_view == View::Keyboard) return keyboard_touch(event);
        if (_view == View::Result && event.type == TouchEventType::Tap) {
            if (_result_success) ActivityManager::instance().pop();
            else {
                _view = View::Keyboard;
                _keyboard_message = ui_locale::text(ui_locale::TextId::CheckPasswordHint);
                draw_keyboard();
            }
            return true;
        }
        return false;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            go_back();
            return true;
        }
        if (_view == View::Scan) {
            if (_aps.empty()) {
                if (key == APP_KEY_OK) scan_networks(false);
                return true;
            }
            if (key == APP_KEY_UP) move_scan_focus(-1);
            else if (key == APP_KEY_DOWN) move_scan_focus(1);
            else if (key == APP_KEY_OK) select_access_point(_focus);
            else if (key == APP_KEY_EXTRA) scan_networks(false);
            return true;
        }
        if (_view == View::Keyboard) {
            if (key == APP_KEY_OK) connect_selected();
            else if (key == APP_KEY_EXTRA && _keyboard.erase_last()) refresh_keyboard_input();
            return true;
        }
        if (_view == View::Result && key == APP_KEY_OK) {
            if (_result_success) ActivityManager::instance().pop();
            else {
                _view = View::Keyboard;
                draw_keyboard();
            }
            return true;
        }
        return false;
    }

private:
    enum class View { Scan, Keyboard, Result };

    View _view = View::Scan;
    std::vector<AccessPoint> _aps;
    int _focus = 0;
    int _scroll = 0;
    int _selected = -1;
    bool _wifi_active = false;
    bool _result_success = false;
    ui::VirtualKeyboard _keyboard{WIFI_SETTING_PASSWORD_MAX_LEN};
    std::string _scan_message;
    std::string _keyboard_message;
    std::string _result_message;
    std::string _saved_ssid;

    void go_back()
    {
        if (_view == View::Keyboard || _view == View::Result) {
            _view = View::Scan;
            draw_scan();
        } else {
            ActivityManager::instance().pop();
        }
    }

    void load_saved_ssid()
    {
        char ssid[WIFI_SETTING_SSID_MAX_LEN + 1] = {};
        char password[WIFI_SETTING_PASSWORD_MAX_LEN + 1] = {};
        _saved_ssid.clear();
        if (wifi_setting_load_credentials(ssid, sizeof(ssid), password, sizeof(password))) {
            _saved_ssid = ssid;
        }
    }

    void shutdown_wifi()
    {
        if (!_wifi_active) return;
        esp_err_t ret = wifi_setting_release();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi shutdown after settings operation failed: %s",
                     esp_err_to_name(ret));
        }
        _wifi_active = false;
    }

    void draw_waiting(const char *message, bool quality)
    {
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::WifiSettings));
        system_font::draw_center(M5.Display, message, M5.Display.width() / 2,
                                 M5.Display.height() / 2 - system_font::line_height(),
                                 TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
        M5.Display.waitDisplay();
    }

    void scan_networks(bool first_draw)
    {
        _view = View::Scan;
        _scan_message.clear();
        draw_waiting(ui_locale::text(ui_locale::TextId::ScanningWifi), first_draw);

        wifi_setting_ap_t records[24] = {};
        size_t count = 0;
        _wifi_active = true;
        esp_err_t ret = wifi_setting_scan(records, 24, &count);
        shutdown_wifi();

        _aps.clear();
        if (ret == ESP_OK) {
            for (size_t i = 0; i < count; ++i) {
                auto existing = std::find_if(_aps.begin(), _aps.end(), [&](const AccessPoint &ap) {
                    return ap.ssid == records[i].ssid;
                });
                AccessPoint candidate{records[i].ssid, records[i].rssi,
                                      records[i].channel, records[i].secured};
                if (existing == _aps.end()) _aps.push_back(candidate);
                else if (candidate.rssi > existing->rssi) *existing = candidate;
            }
            std::sort(_aps.begin(), _aps.end(), [](const AccessPoint &a, const AccessPoint &b) {
                return a.rssi > b.rssi;
            });
            if (_aps.empty()) _scan_message = ui_locale::text(ui_locale::TextId::NoVisibleWifi);
        } else {
            _scan_message = std::string(ui_locale::text(ui_locale::TextId::ScanFailed)) + esp_err_to_name(ret);
        }
        _focus = 0;
        _scroll = 0;
        load_saved_ssid();
        draw_scan();
    }

    int visible_scan_rows() const
    {
        return std::max(1, (SCAN_FOOTER_Y - SCAN_TOP) / SCAN_ROW_H);
    }

    void draw_scan()
    {
        int width = M5.Display.width();
        int rows = visible_scan_rows();
        int max_scroll = std::max(0, static_cast<int>(_aps.size()) - rows);
        _scroll = std::max(0, std::min(_scroll, max_scroll));

        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::WifiSettings));

        if (_aps.empty()) {
            system_font::draw_center(M5.Display,
                                     _scan_message.empty() ? ui_locale::text(ui_locale::TextId::NoWifiNetworks) : _scan_message,
                                     width / 2, 260, TFT_BLACK);
        }

        for (int row = 0; row < rows; ++row) {
            int index = _scroll + row;
            if (index >= static_cast<int>(_aps.size())) break;
            int y = SCAN_TOP + row * SCAN_ROW_H;
            bool selected = index == _focus;
            constexpr uint16_t foreground = TFT_BLACK;
            list_focus::draw(M5.Display, PAD, y, SCAN_ROW_H, selected);
            M5.Display.drawFastHLine(PAD, y + SCAN_ROW_H - 1, width - PAD * 2, TFT_BLACK);
            system_font::draw_left(M5.Display,
                                   system_font::ellipsize(_aps[index].ssid, width - 250),
                                   PAD + list_focus::text_inset(), y + 5, foreground);
            char details[72] = {};
            const std::string saved = _aps[index].ssid == _saved_ssid
                                          ? std::string("  ") + ui_locale::text(ui_locale::TextId::Saved)
                                          : std::string();
            snprintf(details, sizeof(details), "%d dBm  CH %d  %s%s",
                     _aps[index].rssi, _aps[index].channel,
                     _aps[index].secured ? ui_locale::text(ui_locale::TextId::Locked)
                                         : ui_locale::text(ui_locale::TextId::OpenNetwork),
                     saved.c_str());
            system_font::draw_left(M5.Display, details, PAD + list_focus::text_inset(), y + 45, foreground);
        }

        M5.Display.fillRoundRect(PAD, SCAN_FOOTER_Y,
                                 width - PAD * 2, SCAN_FOOTER_H, 8, TFT_WHITE);
        M5.Display.drawRoundRect(PAD, SCAN_FOOTER_Y,
                                 width - PAD * 2, SCAN_FOOTER_H, 8, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::Rescan), width / 2,
                                 SCAN_FOOTER_Y +
                                     std::max(0, (SCAN_FOOTER_H - system_font::line_height()) / 2),
                                 TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
    }

    void move_scan_focus(int delta)
    {
        if (_aps.empty()) return;
        int rows = visible_scan_rows();
        _focus = std::max(0, std::min(static_cast<int>(_aps.size()) - 1, _focus + delta));
        if (_focus < _scroll) _scroll = _focus;
        if (_focus >= _scroll + rows) _scroll = _focus - rows + 1;
        draw_scan();
    }

    bool scan_touch(const TouchEvent &event)
    {
        if (event.type == TouchEventType::SwipeUp) {
            move_scan_focus(visible_scan_rows());
            return true;
        }
        if (event.type == TouchEventType::SwipeDown) {
            move_scan_focus(-visible_scan_rows());
            return true;
        }
        if (event.type != TouchEventType::Tap) return false;
        if (event.y >= SCAN_FOOTER_Y) {
            scan_networks(false);
            return true;
        }
        if (event.y < SCAN_TOP) return false;
        int index = _scroll + (event.y - SCAN_TOP) / SCAN_ROW_H;
        if (index >= 0 && index < static_cast<int>(_aps.size())) {
            select_access_point(index);
            return true;
        }
        return false;
    }

    void select_access_point(int index)
    {
        if (index < 0 || index >= static_cast<int>(_aps.size())) return;
        _selected = index;
        _focus = index;
        _keyboard.reset();
        _keyboard.set_secret(true);
        _keyboard.set_placeholder(ui_locale::text(ui_locale::TextId::Password));
        _keyboard.set_submit_label(ui_locale::text(ui_locale::TextId::ConnectAndSave));
        _keyboard_message = _aps[index].secured
                                ? ui_locale::text(ui_locale::TextId::EnterNetworkPassword)
                                : ui_locale::text(ui_locale::TextId::OpenNetworkNoPassword);
        _view = View::Keyboard;
        draw_keyboard();
    }

    void draw_keyboard()
    {
        if (_selected < 0 || _selected >= static_cast<int>(_aps.size())) return;
        int width = M5.Display.width();
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::WifiPassword));
        system_font::draw_center(M5.Display,
                                 system_font::ellipsize(_aps[_selected].ssid, width - PAD * 2),
                                 width / 2, 104, TFT_BLACK);
        _keyboard.draw(M5.Display);
        system_font::draw_center(M5.Display, _keyboard_message, width / 2, 982, TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
    }

    void refresh_keyboard_input()
    {
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        _keyboard.draw_input(M5.Display);
        M5.Display.display();
        M5.Display.endWrite();
    }

    bool keyboard_touch(const TouchEvent &event)
    {
        if (event.type != TouchEventType::Tap) return false;
        switch (_keyboard.handle_tap(event.x, event.y, M5.Display.width())) {
            case ui::VirtualKeyboardAction::InputChanged:
                refresh_keyboard_input();
                return true;
            case ui::VirtualKeyboardAction::CursorMoved:
                refresh_keyboard_input();
                return true;
            case ui::VirtualKeyboardAction::LayoutChanged:
                draw_keyboard();
                return true;
            case ui::VirtualKeyboardAction::LanguageChanged:
                return true;
            case ui::VirtualKeyboardAction::Submit:
                connect_selected();
                return true;
            case ui::VirtualKeyboardAction::LimitReached:
                _keyboard_message = ui_locale::text(ui_locale::TextId::PasswordLengthHint);
                draw_keyboard();
                return true;
            case ui::VirtualKeyboardAction::None:
                break;
        }
        return false;
    }

    void connect_selected()
    {
        if (_selected < 0 || _selected >= static_cast<int>(_aps.size())) return;
        const AccessPoint &ap = _aps[_selected];
        if (ap.secured && _keyboard.empty()) {
            _keyboard_message = ui_locale::text(ui_locale::TextId::PasswordRequired);
            draw_keyboard();
            return;
        }

        draw_waiting(ui_locale::text(ui_locale::TextId::VerifyingWifi), false);
        _wifi_active = true;
        esp_err_t connect_ret = wifi_setting_connect(ap.ssid.c_str(), _keyboard.text().c_str(),
                                                     CONFIG_WIFI_SETTING_CONNECT_TIMEOUT_MS);
        esp_err_t save_ret = ESP_OK;
        if (connect_ret == ESP_OK) {
            save_ret = wifi_setting_save_credentials(ap.ssid.c_str(),
                                                      _keyboard.text().c_str());
        }
        shutdown_wifi();

        _result_success = connect_ret == ESP_OK && save_ret == ESP_OK;
        if (_result_success) {
            _result_message = ui_locale::text(ui_locale::TextId::ConnectedAndSaved);
            load_saved_ssid();
        } else if (connect_ret != ESP_OK) {
            _result_message = std::string(ui_locale::text(ui_locale::TextId::ConnectionFailed)) + esp_err_to_name(connect_ret);
        } else {
            _result_message = std::string(ui_locale::text(ui_locale::TextId::NvsSaveFailed)) + esp_err_to_name(save_ret);
        }
        _view = View::Result;
        draw_result();
    }

    void draw_result()
    {
        int width = M5.Display.width();
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::WifiSettings));
        system_font::draw_center(M5.Display, _result_success ? ui_locale::text(ui_locale::TextId::WifiReady)
                                                       : ui_locale::text(ui_locale::TextId::WifiError),
                                 width / 2, 300, TFT_BLACK);
        if (_selected >= 0 && _selected < static_cast<int>(_aps.size())) {
            system_font::draw_center(M5.Display,
                                     system_font::ellipsize(_aps[_selected].ssid, width - PAD * 2),
                                     width / 2, 390, TFT_BLACK);
        }
        system_font::draw_center(M5.Display,
                                 system_font::ellipsize(_result_message, width - PAD * 2),
                                 width / 2, 480, TFT_BLACK);

        const char *action = _result_success ? ui_locale::text(ui_locale::TextId::Done)
                                             : ui_locale::text(ui_locale::TextId::RetryPassword);
        M5.Display.fillRoundRect(80, 650, width - 160, 90, 9, TFT_BLACK);
        system_font::draw_center(M5.Display, action, width / 2,
                                 650 + std::max(0, (90 - system_font::line_height()) / 2),
                                 TFT_WHITE);
        M5.Display.display();
        M5.Display.endWrite();
    }
};

const char *ai_provider_title(AiProvider provider)
{
    using ui_locale::TextId;
    switch (provider) {
    case AiProvider::Tencent: return ui_locale::text(TextId::AiTencent);
    case AiProvider::Alibaba: return ui_locale::text(TextId::AiAlibaba);
    default: return ui_locale::text(TextId::DeepSeek);
    }
}

class AiSettingsActivity final : public StatusBarActivity {
public:
    enum class Page { Providers, Provider, Model, Inputs, Outputs, Picker, TranslationLanguage, TranslationDisplay,
                      SpeechModel, RemoveModel };

    explicit AiSettingsActivity(Page page = Page::Providers,
                                AiProvider provider = AiProvider::DeepSeek,
                                DeepSeekModel model = DeepSeekModel::Flash,
                                std::function<void(DeepSeekModel)> pick = {})
        : _page(page), _provider(provider), _model(model), _pick(std::move(pick))
    {}

    void on_create() override { rebuild(); draw(); }
    bool can_standby() const override
    {
        return !_connection_test || _connection_test->done.load(std::memory_order_acquire);
    }

    void loop() override
    {
        if (_connection_test && _connection_test->done.load(std::memory_order_acquire)) {
            const auto &result = _connection_test->result;
            _notice = ui_locale::localize_message(result.success ? result.content : result.error);
            _connection_test.reset();
            draw();
            return;
        }
        StatusBarActivity::loop();
    }

    void on_show() override
    {
        if (!_shown) {
            _shown = true;
            return;
        }
        rebuild();
        draw();
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event) || _connection_test) return true;
        if (event.type == TouchEventType::Back) {
            go_back();
            return true;
        }
        if (event.type == TouchEventType::SwipeUp || event.type == TouchEventType::SwipeDown) {
            move(event.type == TouchEventType::SwipeUp ? visible_rows() : -visible_rows());
            return true;
        }
        if (event.type == TouchEventType::Tap && event.y >= HEADER_H) {
            const int row = (event.y - HEADER_H) / row_height();
            if (row < visible_rows() && _scroll + row < int(_rows.size())) {
                _focus = _scroll + row;
                activate();
                return true;
            }
        }
        return false;
    }

    bool on_key(int key) override
    {
        if (_connection_test) return true;
        if (key == APP_KEY_BACK) {
            go_back();
        } else if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            move(key == APP_KEY_UP ? -1 : 1);
        } else if (key == APP_KEY_OK) {
            activate();
        } else {
            return false;
        }
        return true;
    }

private:
    using TextId = ui_locale::TextId;
    using Action = std::function<void()>;
    struct Row { std::string title; std::string detail; Action action; };
    struct ConnectionTest {
        DeepSeekConfig config;
        AiProvider provider = AiProvider::DeepSeek;
        DeepSeekClientResult result;
        std::atomic_bool done{false};
    };

    Page _page;
    AiProvider _provider;
    DeepSeekModel _model;
    std::function<void(DeepSeekModel)> _pick;
    DeepSeekConfig _config;
    std::shared_ptr<ConnectionTest> _connection_test;
    std::vector<Row> _rows;
    int _focus = 0;
    int _scroll = 0;
    bool _shown = false;
    std::string _notice;

    static const char *text(TextId id) { return ui_locale::text(id); }
    int row_height() const { return 2 * system_font::line_height() + 18; }
    int visible_rows() const
    {
        return std::max(1, (int(M5.Display.height()) - HEADER_H - 72) / row_height());
    }

    void add(std::string title, std::string detail, Action action = {})
    {
        _rows.push_back({std::move(title), std::move(detail), std::move(action)});
    }

    void push(Page page, AiProvider provider, DeepSeekModel model = DeepSeekModel::Flash)
    {
        ActivityManager::instance().push(new AiSettingsActivity(page, provider, model));
    }

    void go_back()
    {
        if (_page == Page::RemoveModel) {
            _page = Page::Model;
            _notice.clear();
            rebuild();
            draw();
        } else {
            ActivityManager::instance().pop();
        }
    }

    static constexpr TextId modality_names[] = {
        TextId::AiText, TextId::AiImage, TextId::AiAudio, TextId::AiVideo, TextId::AiDocument,
    };

    std::string modality_labels(uint8_t mask) const
    {
        std::string detail;
        for (unsigned i = 0; i < std::size(modality_names); ++i) {
            if (!(mask & (1u << i))) continue;
            if (!detail.empty()) detail += " / ";
            detail += text(modality_names[i]);
        }
        return detail.empty() ? "—" : detail;
    }

    void save_model(const AiModelConfig &model, bool adding)
    {
        _notice = ai_save_model(_provider, model, adding) ? "" : text(TextId::AiModelSaveError);
    }

    void edit_api_key()
    {
        TextInputOptions options;
        options.unified_status_bar = true;
        options.title = text(TextId::AiApiKey);
        options.submit_label = text(TextId::Save);
        options.max_bytes = 272;
        options.start_in_chinese = false;
        options.secret = true;
        options.validate = [this](const std::string &value) -> std::string {
            const auto result = ai_save_api_key(_provider, value);
            if (result == ESP_ERR_INVALID_ARG) return text(TextId::AiApiKeyInvalid);
            if (result != ESP_OK) {
                return std::string(text(TextId::NvsSaveFailed)) + esp_err_to_name(result);
            }
            _notice.clear();
            return {};
        };
        launch_text_input(options, {});
    }

    void edit_field(TextId title, const std::string &initial, size_t max_bytes,
                    std::function<void(const std::string &)> accepted)
    {
        TextInputOptions options;
        options.unified_status_bar = true;
        options.title = text(title);
        options.initial_text = initial;
        options.submit_label = text(TextId::Save);
        options.max_bytes = max_bytes;
        options.start_in_chinese = false;
        launch_text_input(options, std::move(accepted));
    }

    void rebuild()
    {
        deepseek_config_load(&_config);
        _rows.clear();
        if (_page == Page::Providers) {
            for (const auto provider : {AiProvider::DeepSeek, AiProvider::Tencent, AiProvider::Alibaba}) {
                const auto &settings = ai_provider_config(_config, provider);
                add(ai_provider_title(provider), text(settings.api_key.empty()
                        ? TextId::ApiKeyNotConfigured : TextId::ApiKeyConfigured),
                    [this, provider] { push(Page::Provider, provider); });
            }
        } else if (_page == Page::Provider) {
            const auto &settings = ai_provider_config(_config, _provider);
            add(text(TextId::AiApiKey), text(settings.api_key.empty()
                    ? TextId::NotConfigured : TextId::ConfiguredTapReplace),
                [this] { edit_api_key(); });
            if (_provider == AiProvider::Alibaba) {
                add(text(TextId::AiBaseUrl), settings.base_url, [this] {
                    edit_field(TextId::AiBaseUrl, ai_provider_config(_config, _provider).base_url,
                               255, [this](const std::string &value) {
                        _notice = ai_save_alibaba_url(value) ? "" : text(TextId::AiUrlInvalid);
                    });
                });
            }
            if (_provider == AiProvider::DeepSeek || _provider == AiProvider::Tencent) {
                add(text(TextId::TestConnection), {}, [this] { test_connection(); });
            }
            add(text(TextId::AiAddModel), {}, [this] {
                edit_field(TextId::AiModelId, {}, 96, [this](const std::string &value) {
                    AiModelConfig model;
                    model.id = value;
                    if (!value.empty()) save_model(model, true);
                });
            });
            for (const auto &model : _config.models) {
                if (model.provider != _provider) continue;
                const auto ref = model.ref;
                std::string detail = ai_protocol_name(model.protocol);
                if (ref == _config.default_model && ai_text_chat_available(_config, model)) {
                    detail += std::string(" / ") + text(TextId::DefaultModel);
                }
                add(ai_model_label(_config, ref), detail, [this, ref] { push(Page::Model, _provider, ref); });
            }
        } else if (_page == Page::Picker) {
            for (const auto &model : _config.models) {
                if (!ai_text_chat_available(_config, model)) continue;
                const auto ref = model.ref;
                add(ai_model_label(_config, ref), ai_provider_title(model.provider), [this, ref] {
                    if (_pick) _pick(ref);
                    ActivityManager::instance().pop();
                });
                if (ref == _model && !_shown) _focus = int(_rows.size()) - 1;
            }
            if (_rows.empty()) {
                add(text(TextId::AiConfigureModel), text(TextId::AiModels),
                    [] { launch_ai_model_settings(); });
            }
        } else if (_page == Page::SpeechModel) {
            const auto select = [this](const std::string &id) {
                if (ai_save_speech_model(id)) {
                    ActivityManager::instance().pop();
                } else {
                    _notice = text(TextId::ModelSaveFailed);
                    draw();
                }
            };
            add(text(TextId::Off), {}, [select] { select({}); });
            for (const auto &model : _config.models) {
                if (!ai_supports_speech_transcription(model)) continue;
                add(model.id, ai_provider_title(model.provider), [select, id = model.id] { select(id); });
                if (model.id == _config.speech_model_id && !_shown) _focus = int(_rows.size()) - 1;
            }
            if (_rows.size() == 1) {
                add(text(TextId::AiConfigureModel), ai_protocol_name(AiProtocol::DashScopeAsr),
                    [this] { push(Page::Provider, AiProvider::Alibaba); });
            }
        } else if (_page == Page::TranslationLanguage) {
            const auto selected = reader_translation::load_preferences().language;
            for (unsigned i = 0; i < unsigned(reader_translation::Language::Count); ++i) {
                const auto language = static_cast<reader_translation::Language>(i);
                add(text(reader_translation::language_label(language)), {}, [this, language] {
                    if (reader_translation::save_language(language)) {
                        ActivityManager::instance().pop();
                    } else {
                        _notice = text(TextId::ModelSaveFailed);
                        draw();
                    }
                });
                if (language == selected && !_shown) _focus = static_cast<int>(i);
            }
        } else if (_page == Page::TranslationDisplay) {
            using reader_translation::DisplayMode;
            const auto selected = reader_translation::load_preferences().display_mode;
            for (const auto mode : {DisplayMode::Translation, DisplayMode::TopBottom}) {
                add(text(reader_translation::display_mode_label(mode)), {}, [this, mode] {
                    if (reader_translation::save_display_mode(mode)) {
                        ActivityManager::instance().pop();
                    } else {
                        _notice = text(TextId::ModelSaveFailed);
                        draw();
                    }
                });
                if (mode == selected && !_shown) _focus = int(_rows.size()) - 1;
            }
        } else if (const auto *model = ai_find_model(_config, _model)) {
            if (_page == Page::RemoveModel) {
                add(text(TextId::Cancel), {}, [this] { go_back(); });
                add(text(TextId::AiRemoveModel), ai_model_label(_config, _model), [this] {
                    if (ai_remove_model(_provider, _model)) {
                        ActivityManager::instance().pop();
                    } else {
                        _notice = text(TextId::AiRemoveModelFailed);
                        draw();
                    }
                });
            } else if (_page == Page::Model) {
                add(text(TextId::AiSetDefault),
                    _config.default_model == _model && ai_text_chat_available(_config, *model)
                        ? text(TextId::DefaultModel) : "", [this] {
                    const auto *current = ai_find_model(_config, _model);
                    if (!current || !ai_text_chat_available(_config, *current)) {
                        _notice = text(TextId::AiConfigureModel);
                    } else {
                        _notice = deepseek_config_save_default_model(_model) ? "" : text(TextId::ModelSaveFailed);
                    }
                });
                add(text(TextId::AiProtocol), ai_protocol_name(model->protocol), _provider != AiProvider::DeepSeek ? Action([this] {
                    auto updated = *ai_find_model(_config, _model);
                    const auto previous = updated.protocol;
                    const auto last = _provider == AiProvider::Alibaba ? AiProtocol::DashScopeAsr
                                                                      : AiProtocol::Messages;
                    updated.protocol = previous == last ? AiProtocol::Chat
                        : static_cast<AiProtocol>(unsigned(previous) + 1);
                    if (updated.protocol == AiProtocol::DashScopeAsr) {
                        updated.input = AiAudio;
                        updated.output = AiText;
                    } else if (previous == AiProtocol::DashScopeAsr) {
                        updated.input = AiText;
                        updated.output = AiText;
                    }
                    save_model(updated, false);
                }) : Action{});
                add(text(TextId::AiInputs), modality_labels(model->input), [this] {
                    push(Page::Inputs, _provider, _model);
                });
                add(text(TextId::AiOutputs), modality_labels(model->output), [this] {
                    push(Page::Outputs, _provider, _model);
                });
                if (model->multimodal()) add(text(TextId::AiMultimodal), {});
                add(text(TextId::AiRemoveModel), {}, [this] {
                    _page = Page::RemoveModel;
                    _focus = _scroll = 0;
                    _notice.clear();
                });
            } else {
                const bool inputs = _page == Page::Inputs;
                const uint8_t mask = inputs ? model->input : model->output;
                const unsigned count = inputs ? std::size(modality_names) : std::size(modality_names) - 1;
                for (unsigned i = 0; i < count; ++i) {
                    const uint8_t bit = 1u << i;
                    add(text(modality_names[i]), mask & bit ? text(TextId::On) : text(TextId::Off), [this, bit] {
                        auto updated = *ai_find_model(_config, _model);
                        auto &flags = _page == Page::Inputs ? updated.input : updated.output;
                        flags ^= bit;
                        save_model(updated, false);
                    });
                }
            }
        }
        _focus = std::clamp(_focus, 0, std::max(0, int(_rows.size()) - 1));
        keep_focus_visible();
    }

    static void connection_test_task(void *argument)
    {
        auto *handle = static_cast<std::shared_ptr<ConnectionTest> *>(argument);
        auto job = std::move(*handle);
        delete handle;
        job->result = DeepSeekClient::validate(job->config, job->provider);
        job->done.store(true, std::memory_order_release);
        job.reset();
        vTaskDelete(nullptr);
    }

    void test_connection()
    {
        deepseek_config_load(&_config);
        if (ai_provider_config(_config, _provider).api_key.empty()) {
            _notice = text(TextId::ApiKeyNotConfigured);
            return;
        }
        if (!ensure_wifi_configured_or_show_guide()) return;
        auto job = std::make_shared<ConnectionTest>();
        job->config = _config;
        job->provider = _provider;
        auto *handle = new (std::nothrow) std::shared_ptr<ConnectionTest>(job);
        // The validation worker can load Wi-Fi credentials from NVS.
        if (!handle || xTaskCreatePinnedToCore(connection_test_task, "ai_key_test",
                                               12288, handle, 4, nullptr, 0) != pdPASS) {
            delete handle;
            _notice = text(TextId::NetworkTaskStartFailed);
            return;
        }
        _connection_test = std::move(job);
        _notice = text(TextId::ValidatingApiKey);
    }

    void activate()
    {
        if (_rows.empty() || !_rows[_focus].action) return;
        auto action = _rows[_focus].action;
        // Picker actions may dismiss this activity.
        if (_page == Page::Picker || _page == Page::TranslationLanguage ||
            _page == Page::TranslationDisplay || _page == Page::SpeechModel ||
            _page == Page::RemoveModel) {
            action();
            return;
        }
        action();
        if (ActivityManager::instance().current() == this) {
            if (!_connection_test) rebuild();
            draw();
        }
    }

    void keep_focus_visible()
    {
        if (_focus < _scroll) _scroll = _focus;
        if (_focus >= _scroll + visible_rows()) _scroll = _focus - visible_rows() + 1;
        _scroll = std::clamp(_scroll, 0, std::max(0, int(_rows.size()) - visible_rows()));
    }

    void move(int delta)
    {
        if (_rows.empty()) return;
        _focus = std::clamp(_focus + delta, 0, int(_rows.size()) - 1);
        keep_focus_visible();
        draw();
    }

    std::string title() const
    {
        switch (_page) {
        case Page::Provider: return ai_provider_title(_provider);
        case Page::Model: return ai_model_label(_config, _model);
        case Page::Inputs: return text(TextId::AiInputs);
        case Page::Outputs: return text(TextId::AiOutputs);
        case Page::Picker: return text(TextId::AiChooseModel);
        case Page::TranslationLanguage: return text(TextId::AiTranslationLanguage);
        case Page::TranslationDisplay: return text(TextId::AiTranslationDisplay);
        case Page::SpeechModel: return text(TextId::AiSpeechModel);
        case Page::RemoveModel: return text(TextId::AiRemoveModel);
        default: return text(TextId::AiModels);
        }
    }

    void draw()
    {
        auto &gfx = M5.Display;
        const int width = gfx.width();
        const int height = row_height();
        const int x = PAD + list_focus::text_inset();
        const int text_width = width - x - PAD - 28;
        gfx.startWrite();
        gfx.setEpdMode(epd_mode_t::epd_text);
        gfx.fillScreen(TFT_WHITE);
        draw_header(title().c_str());
        for (int row = 0; row < visible_rows() && _scroll + row < int(_rows.size()); ++row) {
            const int index = _scroll + row;
            const int y = HEADER_H + row * height;
            const auto &item = _rows[index];
            list_focus::draw(gfx, PAD, y, height, index == _focus);
            system_font::draw_left(gfx, system_font::ellipsize(item.title, text_width), x, y + 6);
            if (!item.detail.empty()) {
                system_font::draw_left(gfx, system_font::ellipsize(item.detail, text_width),
                                       x, y + 9 + system_font::line_height());
            }
            if (item.action) system_font::draw_right(gfx, ">", width - PAD, y + 6);
            gfx.drawFastHLine(PAD, y + height - 1, width - PAD * 2, TFT_BLACK);
        }
        if (!_notice.empty()) {
            system_font::draw_center(gfx, system_font::ellipsize(_notice, width - PAD * 2),
                                     width / 2, gfx.height() - 66);
        }
        gfx.display();
        gfx.endWrite();
    }
};

class MapSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override { draw(true); }

    void on_show() override
    {
        if (!_seen_show) {
            _seen_show = true;
            return;
        }
        draw(false);
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type != TouchEventType::Tap) return false;
        if (event.y >= HEADER_H && event.y < HEADER_H + 640 &&
            (event.y-HEADER_H)%160 < 140) {
            _focus = (event.y-HEADER_H)/160;
            activate();
            return true;
        }
        return false;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            ActivityManager::instance().pop();
            return true;
        }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            _focus = (_focus + (key == APP_KEY_UP ? 3 : 1)) % 4;
            draw(false);
            return true;
        }
        if (key == APP_KEY_OK) {
            activate();
            return true;
        }
        return false;
    }

private:
    bool _seen_show = false;
    int _focus = 0;
    std::string _message;

    void edit_api_key()
    {
        TextInputOptions options;
        options.unified_status_bar = true;
        options.title = ui_locale::text(ui_locale::TextId::AmapWebServiceKey);
        options.submit_label = ui_locale::text(ui_locale::TextId::Save);
        options.max_bytes = 255;
        options.start_in_chinese = false;
        options.secret = true;
        launch_text_input(options, [](const std::string &value) {
            if (!amap_config_save_api_key(value)) {
                ESP_LOGE(TAG, "Failed to save AMap API key");
            } else {
                ESP_LOGI(TAG, "AMap API key stored length=%u",
                         static_cast<unsigned>(value.size()));
            }
        });
    }

    void activate()
    {
        if (M5.Display.displayBusy()) return;
        if (_focus == 0) {
            AmapConfig c; amap_config_load(&c);
            const uint8_t source=c.hybrid?2:c.offline?1:0;
            if (!amap_config_save_source((source+1)%3)) _message = ui_locale::text(ui_locale::TextId::MapSaveFailed);
            else _message.clear();
            draw(false);
        } else if (_focus == 1) launch_offline_map_picker();
        else if (_focus == 2) edit_api_key();
        else clear_cache();
    }

    void clear_cache()
    {
        MapCache cache(app_paths::map_viewport_cache_dir());
        bool ok = cache.clear();
        for (const auto &path : {std::string(app_paths::map_image_file()),
                                 std::string(app_paths::map_image_file())+".tmp"}) {
            FILE *file = std::fopen(path.c_str(), "rb");
            if (file) { std::fclose(file); if (std::remove(path.c_str())) ok = false; }
        }
        _message = ui_locale::text(ok ? ui_locale::TextId::MapCacheCleared : ui_locale::TextId::MapReadFailed);
        draw(false);
    }

    void draw_row(int y, const char *title, const std::string &detail, bool selected)
    {
        const int width = M5.Display.width();
        constexpr uint16_t foreground = TFT_BLACK;
        list_focus::draw(M5.Display, PAD, y, 140, selected);
        M5.Display.drawFastHLine(PAD, y+139, width-PAD*2, TFT_BLACK);
        system_font::draw_left(M5.Display, title, PAD + list_focus::text_inset(), y + 14, foreground);
        system_font::draw_left(M5.Display,
                               system_font::ellipsize(detail, width - PAD * 2 - 80),
                               PAD + list_focus::text_inset(), y + 74, foreground);
        system_font::draw_right(M5.Display, ">", width - PAD - 20, y + 48, foreground);
    }

    void draw(bool quality)
    {
        AmapConfig config;
        const bool configured = amap_config_load(&config);
        FILE *cache = std::fopen(app_paths::map_image_file(), "rb");
        MapCache viewports(app_paths::map_viewport_cache_dir());
        const auto usage = viewports.usage();
        const bool cached = cache != nullptr || usage.entries != 0;
        if (cache) std::fclose(cache);

        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_text);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::MapSettings));
        draw_row(HEADER_H, ui_locale::text(ui_locale::TextId::MapSource),
                 ui_locale::text(config.hybrid ? ui_locale::TextId::HybridMap : config.offline ? ui_locale::TextId::OfflineMap : ui_locale::TextId::OnlineMap),
                 _focus == 0);
        draw_row(HEADER_H+160, ui_locale::text(ui_locale::TextId::MapPackage),
                 config.offline_path.empty() ? ui_locale::text(ui_locale::TextId::SelectMapPackage) : config.offline_path,
                 _focus == 1);
        draw_row(HEADER_H+320, ui_locale::text(ui_locale::TextId::AmapApiKey),
                 configured ? ui_locale::text(ui_locale::TextId::ConfiguredTapReplace)
                            : ui_locale::text(ui_locale::TextId::NotConfigured),
                 _focus == 2);
        draw_row(HEADER_H + 480, ui_locale::text(ui_locale::TextId::ClearMapCache),
                 cached ? ui_locale::text(ui_locale::TextId::CachedMapAvailable)
                        : ui_locale::text(ui_locale::TextId::NoCachedMap),
                 _focus == 3);
        system_font::draw_center(M5.Display,
                                 _message.empty() ? ui_locale::text(ui_locale::TextId::ApiKeyNvsHint)
                                                  : _message,
                                 M5.Display.width() / 2, HEADER_H + 660, TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
    }
};

static std::string format_cache_bytes(uint64_t bytes)
{
    char text[32] = {};
    if (bytes >= 1024ULL * 1024ULL) {
        std::snprintf(text, sizeof(text), "%.1f MB",
                      static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        std::snprintf(text, sizeof(text), "%.1f KB",
                      static_cast<double>(bytes) / 1024.0);
    } else {
        std::snprintf(text, sizeof(text), "%llu B",
                      static_cast<unsigned long long>(bytes));
    }
    return text;
}

class RssCacheSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override
    {
        refresh_info();
        draw(true);
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            if (_confirm) {
                _confirm = false;
                draw(false);
            } else {
                ActivityManager::instance().pop();
            }
            return true;
        }
        if (event.type != TouchEventType::Tap) return false;

        if (!_confirm) {
            if (event.y >= 340 && event.y < 440) begin_confirm();
            return true;
        }

        const int width = M5.Display.width();
        if (event.y >= 790 && event.y < 880) {
            if (event.x < width / 2) cancel_confirm();
            else clear_cache();
        }
        return true;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            if (_confirm) cancel_confirm();
            else ActivityManager::instance().pop();
            return true;
        }
        if (_confirm && (key == APP_KEY_UP || key == APP_KEY_DOWN)) {
            _confirm_choice = 1 - _confirm_choice;
            draw(false);
            return true;
        }
        if (key == APP_KEY_OK) {
            if (!_confirm) begin_confirm();
            else if (_confirm_choice == 0) cancel_confirm();
            else clear_cache();
            return true;
        }
        return false;
    }

private:
    RssCacheInfo _info;
    bool _confirm = false;
    int _confirm_choice = 0;
    std::string _message;

    void refresh_info()
    {
        _info = rss_cache_info();
    }

    void begin_confirm()
    {
        _confirm = true;
        _confirm_choice = 0;
        draw(false);
    }

    void cancel_confirm()
    {
        _confirm = false;
        _confirm_choice = 0;
        draw(false);
    }

    void clear_cache()
    {
        RssCacheInfo removed;
        const bool ok = clear_rss_cache(&removed);
        refresh_info();
        _confirm = false;
        _confirm_choice = 0;
        char message[80] = {};
        std::snprintf(message, sizeof(message), "%s %u %s, %s",
                      ui_locale::text(ok ? ui_locale::TextId::ClearedFiles
                                         : ui_locale::TextId::PartiallyClearedFiles),
                      static_cast<unsigned>(removed.files),
                      ui_locale::text(ui_locale::TextId::ImageFiles),
                      format_cache_bytes(removed.bytes).c_str());
        _message = message;
        draw(false);
    }

    void draw(bool quality)
    {
        const int width = M5.Display.width();
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::RssCache));

        char summary[80] = {};
        std::snprintf(summary, sizeof(summary), "%u %s, %s",
                      static_cast<unsigned>(_info.files),
                      ui_locale::text(ui_locale::TextId::ImageFiles),
                      format_cache_bytes(_info.bytes).c_str());
        system_font::draw_center(M5.Display, summary, width / 2, HEADER_H + 14, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::RssCacheRemoveHint),
                                 width / 2, 170, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::RssCacheKeepHint),
                                 width / 2, 230, TFT_BLACK);

        M5.Display.fillRoundRect(70, 340, width - 140, 100, 8, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::ClearRssCache), width / 2,
                                 340 + std::max(0, (100 - system_font::line_height()) / 2),
                                 TFT_WHITE);
        if (!_message.empty()) {
            system_font::draw_center(M5.Display,
                                     system_font::ellipsize(_message, width - 50),
                                     width / 2, 500, TFT_BLACK);
        }

        if (_confirm) {
            M5.Display.fillRoundRect(35, 665, width - 70, 250, 10, TFT_WHITE);
            M5.Display.drawRoundRect(35, 665, width - 70, 250, 10, TFT_BLACK);
            system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::RssCacheConfirm),
                                     width / 2, 700, TFT_BLACK);
            const int button_y = 790;
            const int button_w = (width - 105) / 2;
            const int left_x = 45;
            const int right_x = left_x + button_w + 15;
            M5.Display.fillRoundRect(left_x, button_y, button_w, 90, 8,
                                     _confirm_choice == 0 ? TFT_BLACK : TFT_WHITE);
            M5.Display.drawRoundRect(left_x, button_y, button_w, 90, 8, TFT_BLACK);
            M5.Display.fillRoundRect(right_x, button_y, button_w, 90, 8,
                                     _confirm_choice == 1 ? TFT_BLACK : TFT_WHITE);
            M5.Display.drawRoundRect(right_x, button_y, button_w, 90, 8, TFT_BLACK);
            system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::Cancel), left_x + button_w / 2,
                                     button_y + 20,
                                     _confirm_choice == 0 ? TFT_WHITE : TFT_BLACK);
            system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::Clear), right_x + button_w / 2,
                                     button_y + 20,
                                     _confirm_choice == 1 ? TFT_WHITE : TFT_BLACK);
        }

        M5.Display.display();
        M5.Display.endWrite();
    }
};

#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
class CellularSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override {
        if (!wifi_setting_airplane_mode()) (void)cellular_network_start();
        draw(true);
    }
    void on_show() override { draw(false); }
    void loop() override {
        StatusBarActivity::loop();
        const auto now = lgfx::millis();
        if (now - _last_check < 1000 || M5.Display.displayBusy() || touch_input_needs_fast_poll()) return;
        _last_check = now;
        cellular_status_t status{};
        cellular_network_get_status(&status);
        if (status.revision != _revision) draw(false);
    }
    bool on_touch(const TouchEvent &event) override {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) { ActivityManager::instance().pop(); return true; }
        if (event.type != TouchEventType::Tap) return false;
        for (int i = 0; i < 3; ++i) {
            if (event.y >= 160 + i*150 && event.y < 300 + i*150) {
                _focus = i; select(); return true;
            }
        }
        return true;
    }
    bool on_key(int key) override {
        if (key == APP_KEY_BACK) { ActivityManager::instance().pop(); return true; }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            _focus = (_focus + (key == APP_KEY_DOWN ? 1 : 2)) % 3;
            draw(false); return true;
        }
        if (key == APP_KEY_OK) { select(); return true; }
        return false;
    }
private:
    int _focus = 0;
    uint32_t _last_check = 0, _revision = 0;
    esp_err_t _error = ESP_OK;
    void select() {
        _error = _focus < 2 ? cellular_network_set_sim_slot(_focus) : cellular_network_retry();
        draw(false);
    }
    void draw(bool quality) {
        using ui_locale::TextId;
        cellular_status_t status{};
        cellular_network_get_status(&status);
        _revision = status.revision;
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_text);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(TextId::CellularSettings));
        const TextId titles[] = {TextId::ExternalSim, TextId::InternalSim, TextId::TapToRetry};
        for (int i = 0; i < 3; ++i) {
            const int top = 160 + i*150;
            M5.Display.drawFastHLine(PAD, top, M5.Display.width()-2*PAD, TFT_BLACK);
            list_focus::draw(M5.Display, PAD, top, 140, _focus == i);
            system_font::draw_left(M5.Display, ui_locale::text(titles[i]),
                PAD + list_focus::text_inset(), top+40, TFT_BLACK);
            if (i < 2 && status.sim_slot == i)
                system_font::draw_right(M5.Display, ui_locale::text(TextId::Selected),
                    M5.Display.width()-PAD, top+40, TFT_BLACK);
        }
        TextId message = TextId::Off;
        switch (status.state) {
            case CELLULAR_STARTING: message = TextId::CellularStarting; break;
            case CELLULAR_SEARCHING: message = TextId::CellularSearching; break;
            case CELLULAR_ONLINE: message = TextId::Connected; break;
            case CELLULAR_REGISTERED: message = TextId::CellularRegistered; break;
            case CELLULAR_NO_SIM: message = TextId::CellularNoSim; break;
            case CELLULAR_REGISTRATION_DENIED: message = TextId::CellularDenied; break;
            case CELLULAR_ERROR: message = TextId::ConnectionFailed; break;
            case CELLULAR_STOPPING: message = TextId::CellularStopping; break;
            case CELLULAR_OFF: break;
            case CELLULAR_NOT_PRESENT: message = TextId::CellularMissing; break;
        }
        const int available = M5.Display.width()-2*PAD;
        system_font::draw_left(M5.Display, system_font::ellipsize(ui_locale::text(message), available), PAD, 680, TFT_BLACK);
        if (status.sim_slot < 0)
            system_font::draw_left(M5.Display, ui_locale::text(TextId::SimUnknown), PAD, 750, TFT_DARKGRAY);
        if (status.csq >= 0 && status.csq <= 31) {
            char signal[80];
            std::snprintf(signal, sizeof(signal), ui_locale::text(TextId::CellularSignalFormat), status.csq);
            system_font::draw_left(M5.Display, signal, PAD, 820, TFT_BLACK);
        }
        const auto error = _error != ESP_OK ? _error : status.error;
        if (error != ESP_OK) system_font::draw_left(M5.Display, esp_err_to_name(error), PAD, 890, TFT_DARKGRAY);
        system_font::draw_left(M5.Display, system_font::ellipsize(ui_locale::text(TextId::SimChoiceHint), available), PAD, 1010, TFT_DARKGRAY);
        M5.Display.display();
        M5.Display.endWrite();
    }
};
#endif

#if !CONFIG_IDF_TARGET_ESP32S31
class NetworkSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override
    {
        _network_mode = wifi_setting_get_network_mode();
        _power_mode = wifi_setting_get_power_mode();
        _focus = _network_mode == WIFI_SETTING_NETWORK_CELLULAR && has_cellular() ? 1 : 0;
        draw(true);
    }

    void on_show() override
    {
        _network_mode = wifi_setting_get_network_mode();
        _power_mode = wifi_setting_get_power_mode();
        if (_shown) draw(false);
        _shown = true;
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type != TouchEventType::Tap) return false;
        for (int row = 0; row < option_count(); ++row) {
            const int i = option_id(row);
            const int top = row_top(i);
            if (event.y >= top && event.y < top + 126) {
                _focus = i;
                select_focused();
                return true;
            }
        }
        return true;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            ActivityManager::instance().pop();
            return true;
        }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            int row = 0;
            const int count = option_count();
            while (row < count && option_id(row) != _focus) ++row;
            _focus = option_id((row + (key == APP_KEY_DOWN ? 1 : count-1)) % count);
            draw(false);
            return true;
        }
        if (key == APP_KEY_OK) {
            select_focused();
            return true;
        }
        return false;
    }

private:
    static bool has_cellular() {
#if CONFIG_IDF_TARGET_ESP32S31
        return cellular_network_available();
#else
        return true;
#endif
    }
    static int option_count() {
#if CONFIG_IDF_TARGET_ESP32S31
        return has_cellular() ? 6 : 4;
#else
        return 5;
#endif
    }
    static int option_id(int row) {
        return !has_cellular() && row > 0 ? row+1 : row;
    }
    wifi_setting_network_mode_t _network_mode = WIFI_SETTING_NETWORK_WIFI;
    wifi_setting_power_mode_t _power_mode = WIFI_SETTING_POWER_ON_DEMAND;
    int _focus = 0;
    bool _shown = false;

    static int row_top(int index) {
        if (!has_cellular()) return index == 0 ? 150 : index < 4 ? 370+(index-2)*156 : 725;
        return index < 2 ? 150 + index * 156
                                      : index < 4 ? 530 + (index - 2) * 156
                                                  : 895 + (index-4)*150;
    }

    void select_focused()
    {
        if ((_focus == 1 || _focus == 5) && !has_cellular()) return;
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
        if (_focus == 5) {
            ActivityManager::instance().push(new CellularSettingsActivity());
            return;
        }
#endif
        if (_focus == 4) {
            ActivityManager::instance().push(new WifiSettingsActivity());
            return;
        }
        esp_err_t ret = ESP_OK;
        if (_focus < 2) {
            const wifi_setting_network_mode_t mode = _focus == 0
                ? WIFI_SETTING_NETWORK_WIFI : WIFI_SETTING_NETWORK_CELLULAR;
            ret = wifi_setting_set_network_mode(mode);
            if (ret == ESP_OK) _network_mode = mode;
        } else {
            const wifi_setting_power_mode_t mode = _focus == 2
                ? WIFI_SETTING_POWER_ALWAYS_ON : WIFI_SETTING_POWER_ON_DEMAND;
            ret = wifi_setting_set_power_mode(mode);
            _power_mode = wifi_setting_get_power_mode();
        }
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "save network setting failed: %s", esp_err_to_name(ret));
            return;
        }
        draw(false);
    }

    void draw_option(int index, const char *title, const char *detail, bool active)
    {
        const int top = row_top(index);
        M5.Display.drawFastHLine(PAD, top, M5.Display.width() - PAD * 2, TFT_BLACK);
        list_focus::draw(M5.Display, PAD, top, 126, _focus == index);
        system_font::draw_left(M5.Display, title, PAD + list_focus::text_inset(), top + 20, TFT_BLACK);
        system_font::draw_left(M5.Display, detail, PAD + list_focus::text_inset(), top + 68,
                               active ? TFT_BLACK : 0x8410);
        system_font::draw_right(M5.Display, active ? ui_locale::text(ui_locale::TextId::Selected) : "",
                                M5.Display.width() - PAD - 18, top + 20, TFT_BLACK);
        M5.Display.drawFastHLine(PAD, top + 125, M5.Display.width() - PAD * 2, TFT_BLACK);
    }

    void draw(bool quality)
    {
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::Network));
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::NetworkChoiceHint),
                                 M5.Display.width() / 2, HEADER_H + 8, 0x8410);
        draw_option(0, "WiFi", ui_locale::text(ui_locale::TextId::WifiChoiceHint),
                    _network_mode == WIFI_SETTING_NETWORK_WIFI);
#if !CONFIG_IDF_TARGET_ESP32S31 || CONFIG_MYPAPER_S31_CELLULAR
        if (has_cellular()) {
            draw_option(1, "4G", ui_locale::text(ui_locale::TextId::
#if CONFIG_IDF_TARGET_ESP32S31
                    CellularChoiceHintS31),
#else
                    CellularChoiceHint),
#endif
                    _network_mode == WIFI_SETTING_NETWORK_CELLULAR);
        }
#endif
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::WifiPowerMode),
                                 M5.Display.width() / 2,
                                 has_cellular() ? 465 : 305,
                                 0x8410);
        draw_option(2, ui_locale::text(ui_locale::TextId::WifiAlwaysOn),
                    ui_locale::text(ui_locale::TextId::WifiAlwaysOnHint),
                    _power_mode == WIFI_SETTING_POWER_ALWAYS_ON);
        draw_option(3, ui_locale::text(ui_locale::TextId::WifiOnDemand),
                    ui_locale::text(ui_locale::TextId::WifiOnDemandHint),
                    _power_mode == WIFI_SETTING_POWER_ON_DEMAND);
        char ssid[WIFI_SETTING_SSID_MAX_LEN + 1] = {};
        char password[WIFI_SETTING_PASSWORD_MAX_LEN + 1] = {};
        const bool configured = wifi_setting_load_credentials(ssid, sizeof(ssid),
                                                               password, sizeof(password));
        const int top = row_top(4);
        M5.Display.drawFastHLine(PAD, top, M5.Display.width() - PAD * 2, TFT_BLACK);
        M5.Display.drawFastHLine(PAD, top + 125, M5.Display.width() - PAD * 2, TFT_BLACK);
        list_focus::draw(M5.Display, PAD, top, 126, _focus == 4);
        system_font::draw_left(M5.Display, ui_locale::text(ui_locale::TextId::Wifi),
                               PAD + list_focus::text_inset(), top + 20, TFT_BLACK);
        const std::string detail = configured
            ? std::string(ui_locale::text(ui_locale::TextId::DefaultNetwork)) + ssid
            : ui_locale::text(ui_locale::TextId::NotConfigured);
        system_font::draw_left(M5.Display,
                               system_font::ellipsize(detail, M5.Display.width() - PAD * 2 - 80),
                               PAD + list_focus::text_inset(), top + 68, TFT_DARKGRAY);
        system_font::draw_right(M5.Display, ">", M5.Display.width() - PAD - 18,
                                top + 20, TFT_BLACK);
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
        if (has_cellular()) {
            cellular_status_t cellular{};
            cellular_network_get_status(&cellular);
            draw_option(5, ui_locale::text(ui_locale::TextId::CellularSettings),
                ui_locale::text(cellular.sim_slot == 0 ? ui_locale::TextId::ExternalSim :
                    cellular.sim_slot == 1 ? ui_locale::TextId::InternalSim : ui_locale::TextId::SimUnknown), false);
        }
#endif
        M5.Display.display();
        M5.Display.endWrite();
    }
};

#endif

class FrontlightSettingsActivity final : public StatusBarActivity {
    using Kind = frontlight_controls::Kind;
public:
    ~FrontlightSettingsActivity() override { finish_drag(); }
    void on_create() override { _sequence = touch_input_contact().sequence; draw(true); }
    void on_hide() override { finish_drag(); }
    void loop() override {
        for (int row=0; row<rows(); ++row)
            if (_shown[row] != frontlight_controls::value(Kind(row))) _dirty |= 1u << row;
        const auto contact = touch_input_contact();
        if (contact.down && contact.sequence != _sequence) {
            _sequence = contact.sequence;
            _drag = slider_hit(contact.start_x, contact.start_y);
            if (_drag >= 0) touch_input_claim_contact();
        }
        if (_drag >= 0) {
            preview(_drag, contact.x);
            if (!contact.down) finish_drag();
        }
        if (_dirty && !M5.Display.displayBusy() &&
            (_drag < 0 || uint32_t(lgfx::millis()-_last_draw) >= 160)) draw_dirty();
        if (_drag < 0) StatusBarActivity::loop();
    }
    bool on_touch(const TouchEvent& event) override {
        int row = _drag >= 0 ? _drag : slider_hit(event.start_x, event.start_y);
        if (row < 0 && event.type == TouchEventType::Tap) row = slider_hit(event.x, event.y);
        if (row >= 0) {
            preview(row, event.x);
            if (!touch_input_contact().down) finish_drag();
            return true;
        }
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop(); return true;
        }
        if (event.type != TouchEventType::Tap) return false;
        for (row=0; row<rows(); ++row) {
            if (event.y < slider_y(row)-44 || event.y >= slider_y(row)+44) continue;
            if (event.x < left()-20) change(row, -1);
            else if (event.x > right()+20) change(row, 1);
            return true;
        }
        return false;
    }
    bool on_key(int key) override {
        if (key == APP_KEY_BACK) { ActivityManager::instance().pop(); return true; }
        if (key == APP_KEY_UP) { change(0, 1); return true; }
        if (key == APP_KEY_DOWN) { change(0, -1); return true; }
        return false;
    }
private:
    int _drag = -1, _shown[2] = {-1, -1};
    unsigned _dirty = 0;
    bool _unsaved = false;
    uint32_t _sequence = 0, _last_draw = 0;
    static int rows() { return frontlight_controls::has_temperature() ? 2 : 1; }
    static int left() { return 120; }
    static int right() { return M5.Display.width()-120; }
    static int row_height() {
        return std::min<int>(2*system_font::line_height()+220,
            (M5.Display.height()-HEADER_H-60-system_font::line_height())/rows());
    }
    static int row_top(int row) { return HEADER_H+20+row*row_height(); }
    static int slider_y(int row) { return row_top(row)+row_height()-system_font::line_height()-52; }
    static int slider_hit(int x, int y) {
        if (x < left()-14 || x > right()+14) return -1;
        for (int row=0; row<rows(); ++row)
            if (y >= slider_y(row)-40 && y < slider_y(row)+40) return row;
        return -1;
    }
    void adjust(int row, int value) {
        value = std::clamp(value, 0, 1000);
        if (value == frontlight_controls::value(Kind(row))) return;
        frontlight_controls::preview(Kind(row), value);
        _dirty |= 1u << row; _unsaved = true;
    }
    void preview(int row, int x) { adjust(row, frontlight_controls::from_x(x, left(), right())); }
    void finish_drag() {
        _drag = -1;
        if (_unsaved) { frontlight_save_settings(); _unsaved = false; }
    }
    void change(int row, int delta) {
        adjust(row, frontlight_controls::value(Kind(row)) + delta*frontlight_controls::step(Kind(row)));
        finish_drag();
    }
    void draw_row(int row) {
        const int width=M5.Display.width(), top=row_top(row), y=slider_y(row), line=system_font::line_height();
        M5.Display.fillRect(0, top, width, row_height(), TFT_WHITE);
        system_font::draw_center(M5.Display, frontlight_controls::title(Kind(row)), width/2, top);
        system_font::draw_center(M5.Display, frontlight_controls::label(Kind(row)), width/2, top+line+12);
        frontlight_controls::draw_slider(M5.Display, Kind(row), left(), right(), y);
        M5.Display.drawRoundRect(20, y-44, 76, 88, 10, TFT_BLACK);
        M5.Display.drawRoundRect(width-96, y-44, 76, 88, 10, TFT_BLACK);
        system_font::draw_center(M5.Display, "-", 58, y-line/2);
        system_font::draw_center(M5.Display, "+", width-58, y-line/2);
        if (row == 1) {
            system_font::draw_left(M5.Display, ui_locale::text(ui_locale::TextId::WarmLight), left()-14, y+32);
            system_font::draw_right(M5.Display, ui_locale::text(ui_locale::TextId::CoolLight), right()+14, y+32);
        }
        _shown[row] = frontlight_controls::value(Kind(row));
    }
    void draw_dirty() {
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        int first=rows(), last=0;
        for (int row=0; row<rows(); ++row) if (_dirty & (1u<<row)) {
            draw_row(row); first=std::min(first,row); last=row;
        }
        if (first < rows()) M5.Display.display(0, row_top(first), M5.Display.width(), (last-first+1)*row_height());
        M5.Display.endWrite();
        _dirty=0; _last_draw=lgfx::millis();
    }
    void draw(bool quality) {
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_text);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::Frontlight));
        for (int row=0; row<rows(); ++row) draw_row(row);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::FrontlightOffHint),
            M5.Display.width()/2, row_top(rows())+12, TFT_DARKGRAY);
        M5.Display.display();
        M5.Display.endWrite();
        _dirty=0; _last_draw=lgfx::millis();
    }
};

std::string time_basis_label()
{
    const int offset = time_basis_get_offset_minutes();
    char label[32];
    std::snprintf(label, sizeof(label), "UTC%c%02d:%02d%s", offset < 0 ? '-' : '+',
                  std::abs(offset) / 60, std::abs(offset) % 60,
                  offset == 480 ? "  " : "");
    if (offset == 480) return std::string(label) + ui_locale::text(ui_locale::TextId::Beijing);
    return label;
}

class TimeBasisSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override { draw(true); }
    void on_show() override
    {
        if (_shown) draw(false);
        _shown = true;
    }
    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type == TouchEventType::Tap && event.y >= 250 && event.y < 380) {
            change(event.x < M5.Display.width() / 2 ? -30 : 30);
            return true;
        }
        if (event.type == TouchEventType::Tap && event.y >= 610 && event.y < 760) {
            change_clock_basis();
            return true;
        }
        return false;
    }
    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            ActivityManager::instance().pop();
            return true;
        }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            change(key == APP_KEY_UP ? 30 : -30);
            return true;
        }
        if (key == APP_KEY_OK) {
            change_clock_basis();
            return true;
        }
        return false;
    }
private:
    bool _shown = false;
    std::string _error;
    void change(int delta)
    {
        const int proposed = std::clamp(time_basis_get_offset_minutes() + delta,
                                        -12 * 60, 14 * 60);
        const esp_err_t ret = time_basis_set_offset_minutes(proposed);
        _error = ret == ESP_OK ? "" : esp_err_to_name(ret);
        draw(false);
    }
    void change_clock_basis()
    {
        const esp_err_t ret = time_basis_set_modem_clock_is_utc(
            !time_basis_modem_clock_is_utc());
        _error = ret == ESP_OK ? "" : esp_err_to_name(ret);
        draw(false);
    }
    void draw(bool quality)
    {
        const int width = M5.Display.width();
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::TimeBasis));
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::PhoneSmsTimezone),
                                 width / 2, HEADER_H + 14, TFT_BLACK);
        system_font::draw_center(M5.Display, time_basis_label(), width / 2, 185,
                                 TFT_BLACK);
        const int button_width = (width - 120) / 2;
        M5.Display.drawRect(40, 250, button_width, 130, TFT_BLACK);
        M5.Display.drawRect(80 + button_width, 250, button_width, 130, TFT_BLACK);
        system_font::draw_center(M5.Display, "- 30 min", 40 + button_width / 2,
                                 285, TFT_BLACK);
        system_font::draw_center(M5.Display, "+ 30 min", 80 + button_width + button_width / 2,
                                 285, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::BeijingDefaultHint),
                                 width / 2, 440, TFT_DARKGRAY);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::ModemTimeHint),
                                 width / 2, 505, TFT_DARKGRAY);
        M5.Display.drawRect(40, 610, width - 80, 150, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::ModemClockDigits),
                                 width / 2, 630, TFT_BLACK);
        system_font::draw_center(M5.Display,
                                 time_basis_modem_clock_is_utc()
                                     ? ui_locale::text(ui_locale::TextId::UtcIgnoreReportedZone)
                                     : ui_locale::text(ui_locale::TextId::UseReportedZone),
                                 width / 2, 685, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::SmsOwnZoneHint),
                                 width / 2, 810, TFT_DARKGRAY);
        if (!_error.empty()) system_font::draw_center(M5.Display, _error, width / 2,
                                                       880, TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
    }
};

class DateTimeSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override { draw(true); }
    void on_show() override
    {
        if (_shown) draw(false);
        _shown = true;
    }
    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type != TouchEventType::Tap || event.y < ROW_Y ||
            event.y >= ROW_Y + ROW_H * ROW_COUNT) return false;
        _focus = (event.y - ROW_Y) / ROW_H;
        activate();
        return true;
    }
    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            ActivityManager::instance().pop();
            return true;
        }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            _focus = (_focus + (key == APP_KEY_DOWN ? 1 : ROW_COUNT - 1)) % ROW_COUNT;
            draw(false);
            return true;
        }
        if (key == APP_KEY_OK) {
            activate();
            return true;
        }
        return false;
    }
private:
    static constexpr int ROW_Y = HEADER_H;
#if CONFIG_IDF_TARGET_ESP32S31
    static constexpr int ROW_COUNT = 4;
#else
    static constexpr int ROW_COUNT = 3;
#endif
    static constexpr int ROW_H = ROW_COUNT == 4 ? 180 : 210;
    int _focus = 0;
    bool _shown = false;
    std::string _status;

    void activate()
    {
        if (_focus == 0) sync_network_time();
        else if (_focus == 1) {
            esp_err_t ret = time_basis_set_use_24_hour(!time_basis_use_24_hour());
            _status = ret == ESP_OK ? "" : esp_err_to_name(ret);
            draw(false);
        } else if (_focus == 2) {
            ActivityManager::instance().push(new TimeBasisSettingsActivity());
        } else {
            set_manual_time();
        }
    }

    void set_manual_time()
    {
        using ui_locale::TextId;
        TextInputOptions options;
        options.unified_status_bar = true;
        options.title = ui_locale::text(TextId::ManualDateTime);
        options.submit_label = ui_locale::text(TextId::Save);
        options.start_in_chinese = false;
        // Permit an overlong entry to be rejected, rather than silently
        // accepting a truncated valid prefix.
        options.max_bytes = 32;
        char value[32]{};
        const time_t now = time_basis_system_clock_valid() ? std::time(nullptr) : 1767225600;
        time_basis_format_utc(now, value, sizeof(value), nullptr);
        options.initial_text = value;
        launch_text_input(options, [this](const std::string &input) {
            const esp_err_t ret = network_time_set_manual(input.c_str());
            _status = ui_locale::text(ret == ESP_OK ? TextId::ManualTimeSaved
                : ret == ESP_ERR_INVALID_ARG ? TextId::ManualTimeInvalid : TextId::ManualTimeFailed);
            // TextInput pops after this callback; on_show redraws this page.
        });
    }

    void sync_network_time()
    {
        using ui_locale::TextId;
        _status = ui_locale::text(TextId::SyncingTime);
        draw(false);
        const bool was_connected = wifi_setting_is_connected();
        esp_err_t ret = was_connected ? ESP_OK : wifi_setting_connect_saved(15000);
        if (ret == ESP_OK) {
            ret = network_time_sync(10000);
            if (ret == ESP_OK && !time_basis_system_clock_valid()) ret = ESP_ERR_INVALID_RESPONSE;
        }
        if (!was_connected && wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_WIFI) {
            wifi_setting_release();
        }
        _status = ret == ESP_OK ? ui_locale::text(TextId::TimeSyncSuccess)
                                : std::string(ui_locale::text(TextId::TimeSyncFailed)) +
                                      ": " + esp_err_to_name(ret);
        ESP_LOGI(TAG, "network time sync: %s unix=%lld", esp_err_to_name(ret),
                 static_cast<long long>(std::time(nullptr)));
        draw(false);
    }

    void draw(bool quality)
    {
        using ui_locale::TextId;
        const int width = M5.Display.width();
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(TextId::DateAndTime));
        char clock[24] = {};
        char datetime[32] = {};
        const std::time_t now = std::time(nullptr);
        if (time_basis_system_clock_valid()) {
            time_basis_format_clock(now, clock, sizeof(clock));
            time_basis_format_utc(now, datetime, sizeof(datetime), nullptr);
        }
        const char *titles[] = {ui_locale::text(TextId::SyncTime),
                                ui_locale::text(TextId::HourFormat),
                                ui_locale::text(TextId::TimeBasis),
                                ui_locale::text(TextId::ManualDateTime)};
        const std::string current_time = time_basis_system_clock_valid()
            ? std::string(datetime, 10) + " " + clock
            : ui_locale::text(TextId::TimeNotSet);
        const std::string details[] = {
            current_time,
            time_basis_use_24_hour() ? "24 h" : "12 h",
            time_basis_label(),
            "YYYY/MM/DD HH:MM (2024-2099)",
        };
        for (int i = 0; i < ROW_COUNT; ++i) {
            const int top = ROW_Y + i * ROW_H;
            M5.Display.drawFastHLine(PAD, top + ROW_H - 1, width - 2 * PAD, TFT_BLACK);
            list_focus::draw(M5.Display, PAD, top, ROW_H, i == _focus);
            system_font::draw_left(M5.Display, titles[i], PAD + list_focus::text_inset(), top + 30, TFT_BLACK);
            system_font::draw_left(M5.Display, details[i], PAD + list_focus::text_inset(), top + 95, TFT_DARKGRAY);
            if (i == 2) system_font::draw_right(M5.Display, ">", width - PAD - 20,
                                                 top + 58, TFT_BLACK);
        }
        if (!_status.empty()) system_font::draw_center(M5.Display, _status,
                                                        width / 2, 860, TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
    }
};

class LanguageSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override { draw(); }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type != TouchEventType::Tap) return false;
        constexpr int row_y = HEADER_H;
        constexpr int row_h = 170;
        if (event.y < row_y || event.y >= row_y + row_h * 3) return false;
        choose((event.y - row_y) / row_h);
        return true;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            ActivityManager::instance().pop();
            return true;
        }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            _focus = (_focus + (key == APP_KEY_DOWN ? 1 : 2)) % 3;
            draw();
            return true;
        }
        if (key == APP_KEY_OK) {
            choose(_focus);
            return true;
        }
        return false;
    }

private:
    int _focus = static_cast<int>(ui_locale::get());

    void choose(int index)
    {
        auto language = static_cast<ui_locale::Language>(index);
        esp_err_t result = ui_locale::set(language);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "save UI language failed: %s", esp_err_to_name(result));
            draw();
            return;
        }
        ActivityManager::instance().pop();
    }

    void draw()
    {
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(ui_locale::TextId::SelectLanguage));
        constexpr int row_y = HEADER_H;
        constexpr int row_h = 170;
        for (int i = 0; i < 3; ++i) {
            int y = row_y + i * row_h;
            const char *name = ui_locale::native_name(static_cast<ui_locale::Language>(i));
            M5.Display.drawFastHLine(PAD, y + row_h - 1,
                                    M5.Display.width() - PAD * 2, TFT_BLACK);
            list_focus::draw(M5.Display, PAD, y, row_h, i == _focus);
            system_font::draw_left(M5.Display, name, PAD + list_focus::text_inset(), y + 48, TFT_BLACK);
            if (i == static_cast<int>(ui_locale::get())) {
                system_font::draw_right(M5.Display, "*", M5.Display.width() - PAD - 20,
                                        y + 48, TFT_BLACK);
            }
        }
        M5.Display.display();
        M5.Display.endWrite();
    }
};

const char *rss_image_mode_label(RssImageMode mode)
{
    using ui_locale::TextId;
    switch (mode) {
    case RssImageMode::Source: return ui_locale::text(TextId::RssSourceImages);
    case RssImageMode::NasJpeg: return ui_locale::text(TextId::RssNasJpeg);
    default: return ui_locale::text(TextId::NasGrayImage);
    }
}

class RssOnlineSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override { draw(); }
    void on_show() override {
        if (_shown) draw();
        _shown = true;
    }
    bool can_standby() const override { return !_probe || _probe->done.load(); }

    void loop() override {
        if (_probe && _probe->done.load(std::memory_order_acquire)) {
            const int status = _probe->status;
            _probe.reset();
            using ui_locale::TextId;
            _message = status == 200 ? TextId::XhsServiceReachable :
                       status == 401 ? TextId::RssOnlineUnauthorized : TextId::XhsConnectionFailed;
            draw();
        }
        StatusBarActivity::loop();
    }

    bool on_touch(const TouchEvent &event) override {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) return on_key(APP_KEY_BACK);
        if (event.type != TouchEventType::Tap || event.y < HEADER_H ||
            event.y >= HEADER_H + ROW_H * ROWS) return false;
        _focus = (event.y - HEADER_H) / ROW_H;
        return on_key(APP_KEY_OK);
    }

    bool on_key(int key) override {
        if (key == APP_KEY_BACK) {
            ActivityManager::instance().pop();
            return true;
        }
        if (key == APP_KEY_OK) { choose(); return true; }
        if (key != APP_KEY_UP && key != APP_KEY_DOWN) return false;
        _focus = (_focus + ROWS + (key == APP_KEY_DOWN ? 1 : -1)) % ROWS;
        draw();
        return true;
    }

private:
    static constexpr int ROW_H = 126, ROWS = 5;
    struct Probe {
        RssOnlineConfig config;
        std::atomic_bool done{false};
        int status = 0;
        bool external_stack = true;
    };
    RssOnlineConfig _draft = load_rss_online_config();
    std::shared_ptr<Probe> _probe;
    ui_locale::TextId _message = ui_locale::TextId::Count;
    int _focus = 0;
    bool _shown = false;

    static void probe_task(void *argument) {
        std::unique_ptr<std::shared_ptr<Probe>> handle(static_cast<std::shared_ptr<Probe> *>(argument));
        auto job = std::move(*handle);
        handle.reset();
        job->status = rss_test_online(job->config);
        const bool external_stack = job->external_stack;
        job->done.store(true, std::memory_order_release);
        job.reset();
        if (external_stack) vTaskDeleteWithCaps(nullptr);
        else vTaskDelete(nullptr);
    }

    void edit(bool key) {
        using ui_locale::TextId;
        using ui_locale::text;
        TextInputOptions options;
        options.title = text(key ? TextId::RssOnlineKey : TextId::XhsServiceAddress);
        options.initial_text = key ? _draft.key : _draft.address;
        options.max_bytes = key ? RSS_ONLINE_KEY_LENGTH : RSS_ONLINE_ADDRESS_LIMIT;
        options.secret = key;
        options.start_in_chinese = false;
        options.text_refresh = true;
        options.unified_status_bar = true;
        options.validate = [key](const std::string &value) -> std::string {
            if (value.empty() || (key ? rss_valid_online_key(value) : rss_valid_online_address(value))) return {};
            return text(key ? TextId::RssOnlineInvalidKey : TextId::XhsInvalidAddress);
        };
        launch_text_input(options, [this, key](const std::string &value) {
            if (key) _draft.key = value;
            else _draft.address = value;
            _message = TextId::Count;
        });
    }

    void start_probe() {
        using ui_locale::TextId;
        if (!_draft.ready()) { _message = TextId::RssConfigureOnline; draw(); return; }
        auto job = std::make_shared<Probe>();
        job->config = _draft;
        auto *handle = new (std::nothrow) std::shared_ptr<Probe>(job);
        if (handle) {
            _message = TextId::XhsTesting;
            draw();
            M5.Display.waitDisplay();
            auto created = xTaskCreatePinnedToCoreWithCaps(probe_task, "rss_probe", 8192, handle, 3,
                nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (created != pdPASS) {
                job->external_stack = false;
                created = xTaskCreatePinnedToCore(probe_task, "rss_probe", 8192, handle, 3, nullptr, 0);
            }
            if (created == pdPASS) { _probe = std::move(job); return; }
            delete handle;
        }
        _message = TextId::XhsConnectionFailed;
        draw();
    }

    void choose() {
        using ui_locale::TextId;
        if (_probe) return;
        if (_focus < 2) { edit(_focus == 1); return; }
        if (_focus == 2) {
            _draft.image_mode = static_cast<RssImageMode>((static_cast<unsigned>(_draft.image_mode) + 1) % 3);
            _message = TextId::Count;
        } else if (_focus == 3) {
            start_probe();
            return;
        } else {
            _message = save_rss_online_config(_draft) ? TextId::XhsSaved : TextId::NvsSaveFailed;
        }
        draw();
    }

    void draw() {
        using ui_locale::TextId;
        using ui_locale::text;
        const int width = M5.Display.width();
        const int px = system_font::pixel_size();
        const TextId labels[] = {TextId::XhsServiceAddress, TextId::RssOnlineKey,
            TextId::ImageLoadingMode, TextId::XhsTestConnection, TextId::XhsSave};
        const std::string values[] = {_draft.address, _draft.key.empty() ? "" : "********",
            rss_image_mode_label(_draft.image_mode), {}, {}};
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(text(TextId::RssNews));
        for (int row = 0; row < ROWS; ++row) {
            const int top = HEADER_H + row * ROW_H;
            M5.Display.drawFastHLine(PAD, top + ROW_H - 1, width - 2 * PAD, TFT_BLACK);
            list_focus::draw(M5.Display, PAD, top, ROW_H, row == _focus);
            const int left = PAD + list_focus::text_inset();
            system_font::draw_left_sized(M5.Display, text(labels[row]), left, top + 16, px);
            if (!values[row].empty())
                system_font::draw_left_sized(M5.Display, app_status_bar::fit(values[row], width - left - PAD, 24),
                                             left, top + 70, 24, TFT_DARKGRAY);
        }
        if (_message != TextId::Count)
            system_font::draw_center(M5.Display, system_font::ellipsize(text(_message), width - 2 * PAD),
                                     width / 2, HEADER_H + ROW_H * ROWS + 30);
        M5.Display.display();
        M5.Display.endWrite();
    }
};

class BookshelfSettingsActivity final : public StatusBarActivity {
    using TextId = ui_locale::TextId;
    using Style = bookshelf_layout::Style;
    static constexpr Style styles[] = {Style::Acrylic, Style::DarkRail, Style::List};
    static constexpr TextId labels[] = {TextId::ShelfAcrylic, TextId::ShelfDarkRail, TextId::ShelfList};
    bookshelf_preferences::Preferences _prefs;
    int _focus = 0;
    bool _picker = false;
    esp_err_t _error = ESP_OK;

    int selected() const {
        for (int index = 0; index < 3; ++index)
            if (_prefs.style == styles[index]) return index;
        return 0;
    }
    int count() const { return _picker ? 3 : 2; }
    int row_height() const { return std::max(108, int(system_font::line_height()) + 36); }
    void activate() {
        if (_picker) {
            const auto style = styles[_focus];
            _error = bookshelf_preferences::save("style", static_cast<uint8_t>(style));
            if (_error == ESP_OK) {
                _prefs.style = style;
                _picker = false;
                _focus = 0;
            }
        } else if (_focus == 0) {
            _picker = true;
            _focus = selected();
            _error = ESP_OK;
        } else {
            _error = bookshelf_preferences::save("open_anim", !_prefs.animation);
            if (_error == ESP_OK) _prefs.animation = !_prefs.animation;
        }
        draw(false);
    }
    void draw(bool quality) {
        using ui_locale::text;
        auto &display = M5.Display;
        const int right = display.width() - PAD;
        const int left = PAD + list_focus::text_inset();
        const int height = row_height();
        display.startWrite();
        display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
        display.fillScreen(TFT_WHITE);
        draw_header(text(_picker ? TextId::ShelfSkin : TextId::Bookshelf));
        for (int index = 0; index < count(); ++index) {
            const int top = HEADER_H + index * height;
            const int baseline = top + (height - system_font::line_height()) / 2;
            const auto title = _picker ? labels[index] : index ? TextId::ShelfAnimation : TextId::ShelfSkin;
            display.drawFastHLine(PAD, top + height - 1, right - PAD, TFT_BLACK);
            list_focus::draw(display, PAD, top, height, index == _focus);
            const int available = right - left;
            const int limit = !_picker && !index ? available / 2 - 12 : available - 72;
            system_font::draw_left(display, system_font::ellipsize(text(title), limit), left, baseline);
            if (_picker) {
                if (index == selected()) display.fillCircle(right - 20, top + height / 2, 9, TFT_BLACK);
            } else if (!index) {
                const auto detail = system_font::ellipsize(text(labels[selected()]), available / 2 - 34);
                system_font::draw_right(display, detail, right - 34, baseline, TFT_DARKGRAY);
                system_font::draw_right(display, ">", right, baseline);
            } else {
                const int center = top + height / 2;
                if (_prefs.animation) display.fillRoundRect(right - 56, center - 15, 56, 30, 15, TFT_BLACK);
                else display.drawRoundRect(right - 56, center - 15, 56, 30, 15, TFT_BLACK);
                display.fillCircle(right - (_prefs.animation ? 16 : 40), center, 10,
                                   _prefs.animation ? TFT_WHITE : TFT_BLACK);
            }
        }
        if (_error != ESP_OK)
            system_font::draw_center(display, esp_err_to_name(_error), display.width()/2, HEADER_H + count()*height + 20);
        display.display();
        display.endWrite();
    }
public:
    void on_create() override { _prefs = bookshelf_preferences::load(); draw(true); }
    bool on_touch(const TouchEvent &event) override {
        if (event.type == TouchEventType::Back) return on_key(APP_KEY_BACK);
        if (status_bar_touch(event)) return true;
        if (event.type != TouchEventType::Tap || event.y < HEADER_H) return false;
        const int index = (event.y - HEADER_H) / row_height();
        if (index >= count()) return false;
        _focus = index;
        activate();
        return true;
    }
    bool on_key(int key) override {
        if (key == APP_KEY_BACK) {
            if (!_picker) { ActivityManager::instance().pop(); return true; }
            _picker = false;
            _focus = 0;
            _error = ESP_OK;
        } else if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            _focus = (_focus + count() + (key == APP_KEY_DOWN ? 1 : -1)) % count();
        } else if (key == APP_KEY_OK) {
            activate();
            return true;
        } else return false;
        draw(false);
        return true;
    }
};

#if !CONFIG_IDF_TARGET_ESP32S31
class AppSettingsActivity final : public StatusBarActivity {
public:
    void on_create() override { draw(true); }
    void on_show() override
    {
        if (_shown) draw(false);
        _shown = true;
    }
    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type != TouchEventType::Tap || event.y < ROW_Y ||
            event.y >= ROW_Y + row_height() * row_count()) return false;
        _focus = (event.y - ROW_Y) / row_height();
        open_focused();
        return true;
    }
    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            ActivityManager::instance().pop();
            return true;
        }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            _focus = (_focus + row_count() + (key == APP_KEY_DOWN ? 1 : -1)) % row_count();
            draw(false);
            return true;
        }
        if (key == APP_KEY_OK) {
            open_focused();
            return true;
        }
        return false;
    }
private:
    static constexpr int ROW_Y = HEADER_H;
    static constexpr int BASE_ROWS = 5;
    int _focus = 0;
    bool _shown = false;

    int row_count() const
    {
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_MYPAPER_S31_CELLULAR
        if (cellular_network_available()) return BASE_ROWS + 1;
#endif
        return BASE_ROWS;
    }

    int row_height() const { return std::min<int>(210, (M5.Display.height() - ROW_Y) / row_count()); }

    void open_focused()
    {
        if (_focus == 0) ActivityManager::instance().push(new AiSettingsActivity());
        else if (_focus == 1) ActivityManager::instance().push(new MapSettingsActivity());
        else if (_focus == 2) launch_rss_online_settings();
        else if (_focus == 3) launch_weather_settings();
        else if (_focus == 4) ActivityManager::instance().push(new BookshelfSettingsActivity());
    }

    void draw(bool quality)
    {
        using ui_locale::TextId;
        using ui_locale::text;
        const int width = M5.Display.width();
        DeepSeekConfig deepseek;
        const bool deepseek_configured = deepseek_config_load(&deepseek);
        AmapConfig amap;
        const bool map_configured = amap_config_load(&amap);
        const char *titles[] = {
            text(TextId::AiModels), text(TextId::Map), text(TextId::RssNews), text(TextId::Weather),
            text(TextId::Bookshelf),
#if CONFIG_IDF_TARGET_ESP32S31
            text(TextId::Xiaohongshu),
#if CONFIG_MYPAPER_S31_CELLULAR
            text(TextId::Phone),
#endif
#endif
        };
        const std::string details[] = {
            deepseek_configured
                ? std::string(text(TextId::ApiKeyConfigured)) + ", " +
                      ai_model_label(deepseek, deepseek.default_model)
                : text(TextId::ApiKeyNotConfigured),
            text(map_configured ? TextId::ApiKeyConfigured : TextId::ApiKeyNotConfigured),
            load_rss_online_config().ready() ? text(TextId::ApiKeyConfigured) : text(TextId::ApiKeyNotConfigured),
            text(weather::load_config().source == weather::Source::Amap ? TextId::WeatherAmap : TextId::WeatherQWeather),
            std::string(text(TextId::ShelfSkin)) + " / " + text(TextId::ShelfAnimation),
#if CONFIG_IDF_TARGET_ESP32S31
            text(xhs_reader_configured() ? TextId::ApiKeyConfigured : TextId::ApiKeyNotConfigured),
#if CONFIG_MYPAPER_S31_CELLULAR
            text(TextId::ChooseRingtone),
#endif
#endif
        };
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(text(TextId::AppSettings));
        const int row_h = row_height();
        const int rows = row_count();
        for (int i = 0; i < rows; ++i) {
            const int top = ROW_Y + i * row_h;
            M5.Display.drawFastHLine(PAD, top + row_h - 1, width - 2 * PAD, TFT_BLACK);
            list_focus::draw(M5.Display, PAD, top, row_h, i == _focus);
            system_font::draw_left(M5.Display, titles[i], PAD + list_focus::text_inset(), top + 30, TFT_BLACK);
            system_font::draw_left(M5.Display,
                                   system_font::ellipsize(details[i], width - 2 * PAD - 80),
                                   PAD + list_focus::text_inset(), top + 95, TFT_DARKGRAY);
            system_font::draw_right(M5.Display, ">", width - PAD - 20,
                                    top + 58, TFT_BLACK);
        }
        M5.Display.display();
        M5.Display.endWrite();
    }
};

#endif

class RestoreDefaultsActivity final : public StatusBarActivity {
public:
    void on_create() override { draw(); }
    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type != TouchEventType::Tap) return false;
        if (event.y >= 420 && event.y < 520) {
            if (event.x < M5.Display.width() / 2) ActivityManager::instance().pop();
            else restore();
        }
        return true;
    }
    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) ActivityManager::instance().pop();
        else if (key == APP_KEY_UP || key == APP_KEY_DOWN) { _confirm = !_confirm; draw(); }
        else if (key == APP_KEY_OK) {
            if (_confirm) restore();
            else ActivityManager::instance().pop();
        } else return false;
        return true;
    }
private:
    bool _confirm = false; // Confirmation defaults to Cancel.
    bool _failed = false;
    void restore()
    {
        M5.Display.waitDisplay();
        const esp_err_t result = settings_restore_defaults();
        if (result == ESP_OK) esp_restart();
        ESP_LOGE(TAG, "restore defaults failed: %s", esp_err_to_name(result));
        _failed = true;
        _confirm = false;
        draw();
    }
    void draw()
    {
        using ui_locale::TextId;
        using ui_locale::text;
        const int width = M5.Display.width();
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_text);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(text(TextId::RestoreDefaults));
        system_font::draw_center(M5.Display, text(TextId::RestoreDefaultsWarning), width / 2, 150, TFT_BLACK);
        system_font::draw_center(M5.Display, text(TextId::RestoreDefaultsKeep), width / 2, 230, TFT_BLACK);
        system_font::draw_center(M5.Display, text(TextId::RestoreDefaultsDetail), width / 2, 310, TFT_BLACK);
        const int button_w = (width - 60) / 2;
        for (int i = 0; i < 2; ++i) {
            const int x = 20 + i * (button_w + 20);
            const bool selected = (_confirm ? 1 : 0) == i;
            M5.Display.fillRect(x, 420, button_w, 100, selected ? TFT_BLACK : TFT_WHITE);
            M5.Display.drawRect(x, 420, button_w, 100, TFT_BLACK);
            system_font::draw_center(M5.Display,
                text(i ? TextId::RestoreDefaultsRestart : TextId::Cancel),
                x + button_w / 2, 420 + (100 - system_font::line_height()) / 2,
                selected ? TFT_WHITE : TFT_BLACK);
        }
        if (_failed) system_font::draw_center(M5.Display, text(TextId::RestoreDefaultsFailed), width / 2, 570, TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
    }
};

#if CONFIG_IDF_TARGET_ESP32S31
namespace standby = mypaper::board::s31::standby;

std::string auto_standby_label(uint8_t minutes)
{
    using ui_locale::TextId;
    return minutes == 0 ? ui_locale::text(TextId::Off)
        : std::to_string(minutes) + " " + ui_locale::text(TextId::AutoStandbyMinutes);
}

class AutoStandbySettingsActivity final : public StatusBarActivity {
public:
    void on_create() override { draw(); }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type != TouchEventType::Tap || event.y < HEADER_H) return false;
        const size_t row = (event.y - HEADER_H) / SETTINGS_ROW_H;
        if (row >= standby::auto_standby_options.size()) return false;

        const esp_err_t result = standby::set_auto_standby_minutes(standby::auto_standby_options[row]);
        if (result == ESP_OK) ActivityManager::instance().pop();
        else {
            _error = std::string(ui_locale::text(ui_locale::TextId::NvsSaveFailed)) + esp_err_to_name(result);
            draw();
        }
        return true;
    }

private:
    std::string _error;

    void draw()
    {
        using ui_locale::TextId;
        using ui_locale::text;
        auto &gfx = M5.Display;
        gfx.startWrite();
        gfx.setEpdMode(epd_mode_t::epd_fast);
        gfx.fillScreen(TFT_WHITE);
        draw_header(text(TextId::AutoStandby));
        const uint8_t selected = standby::auto_standby_minutes();
        int top = HEADER_H;
        for (uint8_t minutes : standby::auto_standby_options) {
            gfx.drawFastHLine(PAD, top + SETTINGS_ROW_H - 1, gfx.width() - PAD * 2, TFT_BLACK);
            list_focus::draw(gfx, PAD, top, SETTINGS_ROW_H, minutes == selected);
            system_font::draw_left(gfx, auto_standby_label(minutes), PAD + list_focus::text_inset(),
                top + (SETTINGS_ROW_H - system_font::line_height()) / 2, TFT_BLACK);
            top += SETTINGS_ROW_H;
        }
        if (!_error.empty()) {
            system_font::draw_left(gfx, system_font::ellipsize(_error, gfx.width() - PAD * 2),
                PAD, top + 12, TFT_BLACK);
        }
        gfx.display();
        gfx.endWrite();
    }
};
#endif

#if !CONFIG_IDF_TARGET_ESP32S31
class SettingActivity final : public StatusBarActivity {
public:
    void on_create() override
    {
        _seen_generation = ui_locale::generation();
        _seen_font_generation = system_font::generation();
        draw(true);
    }

    void on_show() override
    {
        if (!_seen_show) {
            _seen_show = true;
            return;
        }
        const bool changed = _seen_generation != ui_locale::generation() ||
                             _seen_font_generation != system_font::generation();
        _seen_generation = ui_locale::generation();
        _seen_font_generation = system_font::generation();
        draw(changed);
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) {
            ActivityManager::instance().pop();
            return true;
        }
        if (event.type == TouchEventType::Tap) {
            for (int row = 0; row < SETTINGS_VISIBLE_ROWS; ++row) {
                int i = _first_visible + row;
                if (i >= SETTINGS_ITEM_COUNT) break;
                int top = SETTINGS_ROW_Y + row * (SETTINGS_ROW_H + SETTINGS_ROW_GAP);
                if (event.y >= top && event.y < top + SETTINGS_ROW_H) {
                    _focus = i;
                    open_focused();
                    return true;
                }
            }
        }
        if (event.type == TouchEventType::SwipeUp &&
            _first_visible < SETTINGS_ITEM_COUNT - SETTINGS_VISIBLE_ROWS) {
            ++_first_visible;
            _focus = std::max(_focus, _first_visible);
            draw(false);
            return true;
        }
        if (event.type == TouchEventType::SwipeDown && _first_visible > 0) {
            --_first_visible;
            _focus = std::min(_focus, _first_visible + SETTINGS_VISIBLE_ROWS - 1);
            draw(false);
            return true;
        }
        return false;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            ActivityManager::instance().pop();
            return true;
        }
        if (key == APP_KEY_UP) {
            _focus = (_focus + SETTINGS_ITEM_COUNT - 1) % SETTINGS_ITEM_COUNT;
            ensure_focus_visible();
            draw(false);
            return true;
        }
        if (key == APP_KEY_DOWN) {
            _focus = (_focus + 1) % SETTINGS_ITEM_COUNT;
            ensure_focus_visible();
            draw(false);
            return true;
        }
        if (key == APP_KEY_OK) {
            open_focused();
            return true;
        }
        return false;
    }

private:
    bool _seen_show = false;
    int _focus = 0;
    int _first_visible = 0;
    uint32_t _seen_generation = 0;
    uint32_t _seen_font_generation = 0;

    void ensure_focus_visible()
    {
        if (_focus < _first_visible) _first_visible = _focus;
        if (_focus >= _first_visible + SETTINGS_VISIBLE_ROWS) {
            _first_visible = _focus - SETTINGS_VISIBLE_ROWS + 1;
        }
    }

    void open_focused()
    {
        if (_focus == SETTINGS_LANGUAGE) ActivityManager::instance().push(new LanguageSettingsActivity());
        else if (_focus == SETTINGS_SYSTEM_FONT) launch_system_font_settings();
        else if (_focus == SETTINGS_NETWORK) ActivityManager::instance().push(new NetworkSettingsActivity());
#if CONFIG_IDF_TARGET_ESP32S31
        else if (_focus == SETTINGS_STANDBY_WALLPAPER) launch_standby_wallpaper_picker();
        else if (_focus == SETTINGS_AUTO_STANDBY) ActivityManager::instance().push(new AutoStandbySettingsActivity());
#endif
        else if (_focus == SETTINGS_FRONTLIGHT) ActivityManager::instance().push(new FrontlightSettingsActivity());
        else if (_focus == SETTINGS_APPS) ActivityManager::instance().push(new AppSettingsActivity());
        else if (_focus == SETTINGS_EPD_DIAGNOSTICS) launch_epd_diagnostics();
#if CONFIG_IDF_TARGET_ESP32S31
        else if (_focus == SETTINGS_LABORATORY) ActivityManager::instance().push(new LaboratorySettingsActivity());
#endif
        else if (_focus == SETTINGS_RSS_CACHE) ActivityManager::instance().push(new RssCacheSettingsActivity());
        else if (_focus == SETTINGS_DATE_TIME) ActivityManager::instance().push(new DateTimeSettingsActivity());
        else if (_focus == SETTINGS_RESTORE_DEFAULTS) ActivityManager::instance().push(new RestoreDefaultsActivity());
        else if (_focus == SETTINGS_HOME_ICON_FRAMES) {
            const bool enabled = !home_icon_frames_enabled();
            const esp_err_t result = home_set_icon_frames_enabled(enabled);
            if (result != ESP_OK) {
                ESP_LOGW(TAG, "save home icon frame preference failed: %s",
                         esp_err_to_name(result));
            }
            draw(false);
        }
    }

    void draw_item(int index, const char *title, const std::string &detail,
                   bool navigable = true)
    {
        const int width = M5.Display.width();
        if (index < _first_visible || index >= _first_visible + SETTINGS_VISIBLE_ROWS) return;
        const int top = SETTINGS_ROW_Y + (index - _first_visible) * (SETTINGS_ROW_H + SETTINGS_ROW_GAP);
        const bool selected = index == _focus;
        // The header owns the top separator. Drawing another at this row's
        // top (one pixel below it) makes the middle of that line twice as thick.
        M5.Display.drawFastHLine(PAD, top + SETTINGS_ROW_H - 1,
                                width - PAD * 2, TFT_BLACK);
        list_focus::draw(M5.Display, PAD, top, SETTINGS_ROW_H, selected);
        system_font::draw_left(M5.Display, title, PAD + list_focus::text_inset(),
                               top + 10, TFT_BLACK);
        system_font::draw_left(M5.Display,
                               system_font::ellipsize(detail, width - PAD * 2 - 80),
                               PAD + list_focus::text_inset(), top + 62, TFT_BLACK);
        if (navigable) {
            system_font::draw_right(M5.Display, ">", width - PAD - 20,
                                    top + 36, TFT_BLACK);
        }
    }

    void draw(bool quality)
    {
        M5.Display.startWrite();
        M5.Display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        using ui_locale::TextId;
        using ui_locale::text;
        draw_header(text(TextId::Settings));
        const wifi_setting_network_mode_t network_mode = wifi_setting_get_network_mode();
        draw_item(SETTINGS_LANGUAGE, text(TextId::Language), ui_locale::native_name(ui_locale::get()));
        draw_item(SETTINGS_SYSTEM_FONT, text(TextId::SystemFont), std::to_string(system_font::pixel_size()) + " px");
        draw_item(SETTINGS_NETWORK, text(TextId::Network), network_mode == WIFI_SETTING_NETWORK_CELLULAR
                                      ? text(TextId::CellularData)
                                      : std::string(text(TextId::Wifi)) + " / " +
                                            text(wifi_setting_get_power_mode() == WIFI_SETTING_POWER_ALWAYS_ON
                                                 ? TextId::WifiAlwaysOn : TextId::WifiOnDemand));
#if CONFIG_IDF_TARGET_ESP32S31
        std::string wallpaper = standby_wallpaper_path();
        const auto slash = wallpaper.find_last_of('/');
        if (slash != std::string::npos) wallpaper = wallpaper.substr(slash+1);
        draw_item(SETTINGS_STANDBY_WALLPAPER, text(TextId::StandbyWallpaper), wallpaper.empty()
            ? text(TextId::StandbyKeepScreen) : wallpaper);
        draw_item(SETTINGS_AUTO_STANDBY, text(TextId::AutoStandby),
                  auto_standby_label(standby::auto_standby_minutes()));
#endif
        draw_item(SETTINGS_FRONTLIGHT, text(TextId::Frontlight), std::to_string(frontlight_get_percent()) + "%");
        std::string apps = std::string(text(TextId::AiModels)) + " / " + text(TextId::Map) +
            " / " + text(TextId::RssNews) + " / " + text(TextId::Weather);
#if CONFIG_IDF_TARGET_ESP32S31
        apps += std::string(" / ") + text(TextId::Xiaohongshu);
#endif
        draw_item(SETTINGS_APPS, text(TextId::AppSettings), apps);
        draw_item(SETTINGS_EPD_DIAGNOSTICS, text(TextId::EpdDiagnostics), text(TextId::EpdDiagnosticsDetail));
#if CONFIG_IDF_TARGET_ESP32S31
        draw_item(SETTINGS_LABORATORY, text(TextId::Laboratory), text(TextId::Emulator));
#endif
        RssCacheInfo rss_cache = rss_cache_info();
        char rss_detail[64] = {};
        std::snprintf(rss_detail, sizeof(rss_detail), "%u %s, %s",
                      static_cast<unsigned>(rss_cache.files),
                      text(TextId::FilesUnit),
                      format_cache_bytes(rss_cache.bytes).c_str());
        draw_item(SETTINGS_RSS_CACHE, text(TextId::ClearRssCache), rss_detail);
        draw_item(SETTINGS_DATE_TIME, text(TextId::DateAndTime), time_basis_label());
        draw_item(SETTINGS_HOME_ICON_FRAMES, text(TextId::HomeIconFrames),
                  home_icon_frames_enabled() ? text(TextId::On) : text(TextId::Off), false);
        draw_item(SETTINGS_RESTORE_DEFAULTS, text(TextId::RestoreDefaults), text(TextId::RestoreDefaultsDetail));
        M5.Display.display();
        M5.Display.endWrite();
    }
};

#else
class SettingActivity final : public StatusBarActivity {
    using TextId = ui_locale::TextId;
    using Action = std::function<void()>;

public:
    explicit SettingActivity(TextId page = TextId::Settings) : _page(page) {}

    void on_create() override {
        _locale_generation = ui_locale::generation();
        _font_generation = system_font::generation();
        draw(true);
    }
    void on_show() override {
        if (_shown) {
            const auto locale = ui_locale::generation(), font = system_font::generation();
            draw(locale != _locale_generation || font != _font_generation);
            _locale_generation = locale;
            _font_generation = font;
        }
        _shown = true;
    }
    bool can_standby() const override { return !_network_job; }
    bool allow_system_home() const override { return !_network_job; }
    bool allow_system_back() const override { return !_network_job; }

    bool on_volume_key(int delta) override {
        if (_page != TextId::SoundAndVibration) return false;
        show_result(audio_radio_set_volume(std::clamp(audio_radio_get_volume() + delta, 0, 100)));
        draw(false);
        return true;
    }

    void loop() override {
        StatusBarActivity::loop();
        if (M5.Display.displayBusy()) return;
        if (_network_job && _network_job->done.load(std::memory_order_acquire)) {
            const auto result = _network_job->result;
            const bool scan = _network_job->bluetooth_scan;
            _network_job.reset();
            show_result(result);
            if (scan) {
                if (result == ESP_ERR_NOT_FOUND) _notice = text(TextId::BluetoothNoDevices);
                else if (result == ESP_ERR_TIMEOUT) _notice = text(TextId::BluetoothScanNoReply);
                else if (result == ESP_ERR_NOT_FINISHED) _notice = text(TextId::BluetoothScanIncomplete);
            }
            draw(false);
            return;
        }
        if (_page == TextId::SettingsBattery && uint32_t(lgfx::millis() - _battery_check) >= 5000) {
            _battery_check = lgfx::millis();
            if (_level != M5.Power.getBatteryLevel() || _voltage != M5.Power.getBatteryVoltage() ||
                _current_ma != M5.Power.getBatteryCurrent()) draw(false);
        }
        if (_page != TextId::Bluetooth) return;
        if (_network_job) {
            if (_network_job->bluetooth_scan &&
                uint32_t(lgfx::millis() - _last_bt_scan_draw) >= 650 &&
                _shown_bt_scan_revision != bluetooth_audio_scan_revision()) {
                draw(false);
            }
        } else if (_shown_bt_mode != bluetooth_audio_mode() ||
                   _shown_bt_link_revision != bluetooth_audio_link_revision()) {
            draw(false);
        }
    }

    bool on_touch(const TouchEvent &event) override {
        if (_network_job) return true;
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Back) return on_key(APP_KEY_BACK);
        if (event.type == TouchEventType::SwipeUp || event.type == TouchEventType::SwipeDown) {
            const int next = std::clamp(_first + (event.type == TouchEventType::SwipeUp ? 1 : -1),
                                        0, std::max(0, int(_rows.size()) - visible_rows()));
            if (next == _first) return false;
            _first = next;
            _focus = std::clamp(_focus, _first, _first + visible_rows() - 1);
            draw(false);
            return true;
        }
        if (event.type != TouchEventType::Tap || event.y < HEADER_H) return false;
        const int index = (event.y - HEADER_H) / row_height();
        if (index >= visible_rows() || _first + index >= int(_rows.size())) return false;
        _focus = _first + index;
        if (_rows[_focus].title == TextId::Volume) {
            const int volume = frontlight_controls::from_x(event.x, slider_left(), slider_right());
            show_result(audio_radio_set_volume((volume + 5) / 10));
            draw(false);
        } else {
            open_focused();
        }
        return true;
    }

    bool on_key(int key) override {
        if (_network_job) return true;
        if (key == APP_KEY_BACK) { ActivityManager::instance().pop(); return true; }
        if (key == APP_KEY_OK) { open_focused(); return true; }
        if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            const int count = int(_rows.size());
            if (!count) return false;
            _focus = (_focus + count + (key == APP_KEY_DOWN ? 1 : -1)) % count;
            if (_focus < _first) _first = _focus;
            if (_focus >= _first + visible_rows()) _first = _focus - visible_rows() + 1;
            draw(false);
            return true;
        }
        return false;
    }

private:
    struct Row {
        TextId title;
        std::string detail;
        Action action;
        bool arrow;
        int toggle;
        bool inline_detail;
        std::string label;
    };
    struct NetworkJob {
        std::function<esp_err_t()> run;
        esp_err_t result = ESP_OK;
        std::atomic_bool done{false};
        bool bluetooth_scan = false;
    };

    TextId _page;
    std::vector<Row> _rows;
    std::shared_ptr<NetworkJob> _network_job;
    std::string _notice;
    int _first = 0, _focus = 0;
    uint32_t _locale_generation = 0, _font_generation = 0;
    bool _shown = false;
#if CONFIG_IDF_TARGET_ESP32S31
    bluetooth_audio_mode_t _shown_bt_mode = BLUETOOTH_AUDIO_LOCAL;
    uint32_t _shown_bt_link_revision = 0;
    uint32_t _shown_bt_scan_revision = 0, _last_bt_scan_draw = 0;
    uint32_t _battery_check = 0;
    int _level = -1, _voltage = 0, _current_ma = 0;
#endif

    static const char *text(TextId id) { return ui_locale::text(id); }
    static const char *state(bool enabled) { return text(enabled ? TextId::On : TextId::Off); }
    static int slider_left() { return PAD + 30; }
    static int slider_right() { return M5.Display.width() - PAD - 30; }
    static int row_height() { return std::max(94, 2 * system_font::line_height() + 12); }

    static const IconBitmap1bpp *settings_icon(TextId id) {
        switch (id) {
        case TextId::AirplaneMode: return &ui_icons::send;
        case TextId::Wlan: return &ui_icons::wifi;
        case TextId::Bluetooth: return &ui_icons::bluetooth;
        case TextId::MobileNetwork: return &ui_icons::mobile_data;
        case TextId::DisplayAndBrightness: return &ui_icons::sun;
        case TextId::SoundAndVibration: return &ui_icons::volume;
        case TextId::NotificationsAndControlCenter: return &ui_icons::bell;
        case TextId::SettingsApps: return &ui_icons::grid;
        case TextId::SettingsBattery: return &ui_icons::settings_battery;
        case TextId::SettingsAi: return &ui_icons::cpu;
        case TextId::SystemAndUpdates: return &ui_icons::settings;
        case TextId::Laboratory: return &ui_icons::tool;
        default: return nullptr;
        }
    }
    int visible_rows() const {
        return std::max(1, (int(M5.Display.height()) - HEADER_H - (_notice.empty() ? 0 : 42)) / row_height());
    }

    template<class Page>
    static void push() { ActivityManager::instance().push(new Page()); }

    void add(TextId id, std::string detail = {}, Action action = {}, bool arrow = true, int toggle = -1) {
        _rows.push_back({id, std::move(detail), std::move(action), arrow, toggle, false, {}});
    }
    void group(TextId id, std::string detail = {}, bool inline_detail = false) {
        add(id, std::move(detail), [id] { ActivityManager::instance().push(new SettingActivity(id)); });
        _rows.back().inline_detail = inline_detail;
    }

    void show_result(esp_err_t result) {
        _notice = result == ESP_OK ? "" : esp_err_to_name(result);
    }

    void open_focused() {
        if (_rows.empty()) return;
        const auto action = _rows[_focus].action;
        if (action) action();
    }

    void change_network(std::function<esp_err_t()> operation, TextId progress = TextId::NetworkChanging,
                        bool bluetooth_scan = false) {
        auto job = std::make_shared<NetworkJob>();
        job->run = std::move(operation);
        job->bluetooth_scan = bluetooth_scan;
        auto *context = new (std::nothrow) std::shared_ptr<NetworkJob>(job);
        if (context && xTaskCreate([](void *arg) {
                std::unique_ptr<std::shared_ptr<NetworkJob>> holder(static_cast<std::shared_ptr<NetworkJob> *>(arg));
                auto pending = std::move(*holder);
                holder.reset();
                pending->result = pending->run();
                pending->done.store(true, std::memory_order_release);
                pending.reset();
                vTaskDelete(nullptr);
            }, "network_settings", 6144, context, 4, nullptr) == pdPASS) {
            _network_job = std::move(job);
            _notice = text(progress);
        } else {
            delete context;
            _notice = text(TextId::NetworkTaskStartFailed);
        }
        draw(false);
    }

    static std::string saved_wlan() {
        char ssid[WIFI_SETTING_SSID_MAX_LEN + 1] = {};
        char password[WIFI_SETTING_PASSWORD_MAX_LEN + 1] = {};
        return wifi_setting_load_credentials(ssid, sizeof(ssid), password, sizeof(password)) ? ssid : "";
    }

    void add_network_switch(TextId title, wifi_setting_network_mode_t mode) {
        const bool enabled = wifi_setting_get_network_mode() == mode;
        const bool airplane = wifi_setting_airplane_mode();
        add(title, text(airplane ? TextId::AirplaneMode : enabled ? TextId::On : TextId::Off),
            airplane ? Action{} : Action([this, mode, enabled] {
                change_network([mode, enabled] {
                    return wifi_setting_set_uplink_enabled(mode, !enabled);
                });
            }), false, enabled);
    }

    void add_wifi_power(TextId title, wifi_setting_power_mode_t mode) {
        add(title, wifi_setting_get_power_mode() == mode ? text(TextId::Selected) : "",
            [this, mode] { change_network([mode] { return wifi_setting_set_power_mode(mode); }); }, false);
    }

    static TextId output_label(audio_output_mode_t mode) {
        switch (mode) {
        case AUDIO_OUTPUT_USB: return TextId::AudioOutputUsb;
        case AUDIO_OUTPUT_AUTO: return TextId::AudioOutputAuto;
        default: return bluetooth_audio_headphones_connected() ? TextId::AudioOutputBluetooth : TextId::AudioOutputSpeaker;
        }
    }

    void add_output(audio_output_mode_t mode) {
        add(output_label(mode), mode == audio_radio_get_output_mode() ? text(TextId::Selected) : "",
            [this, mode] { show_result(audio_radio_set_output_mode(mode)); draw(false); }, false);
    }

#if CONFIG_MYPAPER_S31_CELLULAR
    static std::string tone_name(bool sms) {
        char path[384]{};
        if (sms) sms_notification_get_path(path, sizeof(path));
        else phone_ringtone_get_path(path, sizeof(path));
        const std::string name = path;
        const auto slash = name.find_last_of('/');
        return slash == std::string::npos ? name : name.substr(slash + 1);
    }

    void select_tone(bool sms) {
        launch_phone_ringtone_picker([this, sms](const std::string &path) {
            show_result(sms ? sms_notification_set_path(path.c_str()) : phone_ringtone_set_path(path.c_str()));
        }, sms);
    }

    void add_tone_switch(bool sms) {
        const bool enabled = sms ? sms_notification_enabled() : phone_ringtone_enabled();
        add(sms ? TextId::SmsTone : TextId::Ringtone, {}, [this, sms, enabled] {
            const auto result = sms ? sms_notification_set_enabled(!enabled) : phone_ringtone_set_enabled(!enabled);
            if (!enabled && result == ESP_ERR_NOT_FOUND) {
                select_tone(sms);
                return;
            }
            show_result(result);
            draw(false);
        }, false, enabled);
        if (enabled) {
            add(sms ? TextId::ChooseSmsTone : TextId::ChooseRingtone, tone_name(sms),
                [this, sms] { select_tone(sms); });
        }
    }
#endif

    void translation_model() {
        DeepSeekConfig config;
        deepseek_config_load(&config);
        const auto preferences = reader_translation::load_preferences();
        const auto *current = reader_translation::selected_model(preferences, config);
        launch_ai_model_picker(current ? current->ref : preferences.model, [this](DeepSeekModel ref) {
            DeepSeekConfig latest;
            deepseek_config_load(&latest);
            const auto *model = ai_find_model(latest, ref);
            if (!model || !reader_translation::save_model(*model)) _notice = text(TextId::ModelSaveFailed);
        });
    }

    void rebuild() {
        _rows.clear();
        const auto network = wifi_setting_get_network_mode();
        const bool wlan = network == WIFI_SETTING_NETWORK_WIFI;
        const bool mobile = network == WIFI_SETTING_NETWORK_CELLULAR;
        switch (_page) {
        case TextId::Settings: {
            const auto ssid = saved_wlan();
            add(TextId::AirplaneMode, {}, [this] {
                const bool enabled = !wifi_setting_airplane_mode();
                change_network([enabled] { return wifi_setting_set_airplane_mode(enabled); });
            }, false, wifi_setting_airplane_mode());
            group(TextId::Wlan, wlan ? (ssid.empty() ? text(TextId::On) : ssid) : text(TextId::Off), true);
            group(TextId::Bluetooth);
            if (cellular_network_available()) group(TextId::MobileNetwork, state(mobile), true);
            group(TextId::DisplayAndBrightness);
            group(TextId::SoundAndVibration);
            group(TextId::NotificationsAndControlCenter);
            group(TextId::SettingsApps);
            group(TextId::SettingsBattery);
            group(TextId::SettingsAi);
            group(TextId::SystemAndUpdates);
            group(TextId::Laboratory);
            break;
        }
        case TextId::Wlan: {
            const auto ssid = saved_wlan();
            add_network_switch(TextId::Wlan, WIFI_SETTING_NETWORK_WIFI);
            add(TextId::WifiSettings, ssid.empty() ? text(TextId::NotConfigured) : ssid,
                wlan ? Action(push<WifiSettingsActivity>) : Action{});
            add_wifi_power(TextId::WifiAlwaysOn, WIFI_SETTING_POWER_ALWAYS_ON);
            add_wifi_power(TextId::WifiOnDemand, WIFI_SETTING_POWER_ON_DEMAND);
            break;
        }
        case TextId::Bluetooth: {
#if CONFIG_IDF_TARGET_ESP32S31
            _shown_bt_link_revision = bluetooth_audio_link_revision();
            const auto mode = bluetooth_audio_mode();
            const bool connected = bluetooth_audio_connected();
            const bool airplane = wifi_setting_airplane_mode();
            _shown_bt_mode = mode;
            _shown_bt_scan_revision = bluetooth_audio_scan_revision();
            _last_bt_scan_draw = lgfx::millis();
            add(TextId::Bluetooth, airplane ? text(TextId::AirplaneMode) : "",
                airplane ? Action{} : Action([this, mode] {
                    change_network([mode] { return bluetooth_radio_set_enabled(mode == BLUETOOTH_AUDIO_LOCAL); },
                                   TextId::PleaseWait);
                }), false, mode != BLUETOOTH_AUDIO_LOCAL);
            if (mode == BLUETOOTH_AUDIO_LOCAL || airplane) break;
            const auto select_mode = [this](bluetooth_audio_mode_t selected) {
                change_network([selected] { return bluetooth_audio_set_mode(selected); }, TextId::PleaseWait);
            };
            std::string transmit_detail;
            if (connected && mode == BLUETOOTH_AUDIO_TRANSMIT) {
                transmit_detail = text(TextId::Connected);
                char name[64];
                if (bluetooth_audio_get_peer_name(name, sizeof(name))) {
                    transmit_detail += "  ";
                    transmit_detail += name;
                }
            }
            add(TextId::BluetoothTransmit, std::move(transmit_detail),
                mode == BLUETOOTH_AUDIO_TRANSMIT ? Action{} :
                    Action([select_mode] { select_mode(BLUETOOTH_AUDIO_TRANSMIT); }),
                false, mode == BLUETOOTH_AUDIO_TRANSMIT);
            char bluetooth_name[64]{};
            if (mode == BLUETOOTH_AUDIO_RECEIVE) bluetooth_audio_get_name(bluetooth_name, sizeof(bluetooth_name));
            std::string receive_detail = bluetooth_name;
            if (mode == BLUETOOTH_AUDIO_RECEIVE) {
                if (!receive_detail.empty()) receive_detail += "  ";
                receive_detail += text(connected ? TextId::Connected : TextId::BluetoothWaiting);
            }
            add(TextId::BluetoothReceive, std::move(receive_detail),
                mode == BLUETOOTH_AUDIO_RECEIVE ? Action{} :
                    Action([select_mode] { select_mode(BLUETOOTH_AUDIO_RECEIVE); }),
                false, mode == BLUETOOTH_AUDIO_RECEIVE);
            if (mode == BLUETOOTH_AUDIO_TRANSMIT && !connected) {
                add(TextId::BluetoothScanDevices, {}, [this] {
                    change_network(bluetooth_audio_scan, TextId::BluetoothScanning, true);
                });
                bluetooth_audio_device_t devices[32];
                const auto count = bluetooth_audio_devices(devices, 32);
                for (size_t i = 0; i < count; ++i) {
                    const std::string address = devices[i].address;
                    add(TextId::Bluetooth, devices[i].name[0] ? address : std::string{}, [this, address] {
                        change_network([address] { return bluetooth_audio_connect(address.c_str()); }, TextId::PleaseWait);
                    });
                    _rows.back().label = devices[i].name[0] ? devices[i].name : address;
                }
            }
#else
            add(TextId::BluetoothNotAvailable);
#endif
            break;
        }
        case TextId::MobileNetwork:
            add_network_switch(TextId::CellularData, WIFI_SETTING_NETWORK_CELLULAR);
#if CONFIG_MYPAPER_S31_CELLULAR
            if (!wifi_setting_airplane_mode()) add(TextId::CellularSettings, {}, push<CellularSettingsActivity>);
#endif
            break;
        case TextId::DisplayAndBrightness: {
            add(TextId::Frontlight, std::to_string(frontlight_get_percent()) + "%", push<FrontlightSettingsActivity>);
            add(TextId::SystemFont, std::to_string(system_font::pixel_size()) + " px", launch_system_font_settings);
            add(TextId::HomeIconFrames, state(home_icon_frames_enabled()), [this] {
                show_result(home_set_icon_frames_enabled(!home_icon_frames_enabled())); draw(false);
            }, false);
            std::string wallpaper = standby_wallpaper_path();
            const auto slash = wallpaper.find_last_of('/');
            if (slash != std::string::npos) wallpaper.erase(0, slash + 1);
            add(TextId::StandbyWallpaper, wallpaper.empty() ? text(TextId::StandbyKeepScreen) : wallpaper,
                launch_standby_wallpaper_picker);
            add(TextId::AutoStandby, auto_standby_label(standby::auto_standby_minutes()), push<AutoStandbySettingsActivity>);
            break;
        }
        case TextId::SoundAndVibration:
            add(TextId::Volume);
            group(TextId::AudioOutput, text(output_label(audio_radio_get_output_mode())));
#if CONFIG_MYPAPER_S31_CELLULAR
            if (cellular_network_available()) {
                group(TextId::Phone);
                group(TextId::Messages);
            }
#endif
            break;
#if CONFIG_MYPAPER_S31_CELLULAR
        case TextId::Phone:
            add(TextId::IncomingCallVibration, {}, [this] {
                show_result(phone_set_incoming_vibration(!phone_incoming_vibration_enabled())); draw(false);
            }, false, phone_incoming_vibration_enabled());
            add_tone_switch(false);
            break;
        case TextId::Messages:
            add(TextId::SmsVibration, {}, [this] {
                show_result(sms_set_vibration(!sms_vibration_enabled())); draw(false);
            }, false, sms_vibration_enabled());
            add_tone_switch(true);
            break;
#endif
        case TextId::AudioOutput:
            add_output(AUDIO_OUTPUT_AUTO);
            add_output(AUDIO_OUTPUT_SPEAKER);
            add_output(AUDIO_OUTPUT_USB);
            break;
        case TextId::NotificationsAndControlCenter:
            add(TextId::SwipeControlCenter, state(control_center_swipe_enabled()), [this] {
                show_result(control_center_set_swipe_enabled(!control_center_swipe_enabled())); draw(false);
            }, false, control_center_swipe_enabled());
            add(TextId::ShowFreeMemory, state(control_center_memory_visible()), [this] {
                show_result(control_center_set_memory_visible(!control_center_memory_visible())); draw(false);
            }, false, control_center_memory_visible());
            break;
        case TextId::Music:
            add(TextId::StandbyPlayback, {}, [this] {
                show_result(standby::set_playback_enabled(!standby::playback_enabled()));
                draw(false);
            }, false, standby::playback_enabled());
            add(TextId::StandbyLyrics, {}, [this] {
                show_result(standby::set_lyrics_enabled(!standby::lyrics_enabled()));
                draw(false);
            }, false, standby::lyrics_enabled());
            break;
        case TextId::SettingsBattery: {
            _battery_check = lgfx::millis();
            _level = M5.Power.getBatteryLevel();
            _voltage = M5.Power.getBatteryVoltage();
            _current_ma = M5.Power.getBatteryCurrent();
            const int preset = s31_charger_preset_ma();
            group(TextId::BatteryPreset, preset ? std::to_string(preset) + " mA" : "--", true);
            auto reading = [this](TextId id, const std::string &value) {
                add(id, _level < 0 ? "--" : value, {}, false);
                _rows.back().inline_detail = true;
            };
            reading(TextId::BatteryLevel, std::to_string(_level) + "%");
            reading(TextId::BatteryState, text(_current_ma > 5 ? TextId::BatteryCharging :
                    _current_ma < -5 ? TextId::BatteryDischarging : TextId::BatteryIdle));
            reading(TextId::BatteryVoltage, std::to_string(_voltage) + " mV");
            reading(TextId::BatteryCurrent, std::to_string(_current_ma) + " mA");
            break;
        }
        case TextId::BatteryPreset: {
            const int selected = s31_charger_preset_ma();
            for (int preset : mypaper::board::s31::charger::Presets) {
                add(TextId::BatteryPreset, selected == preset ? text(TextId::Selected) : "", [this, preset] {
                    const auto result = s31_charger_set_preset_ma(preset);
                    if (result == ESP_OK) { ActivityManager::instance().pop(); return; }
                    if (result == ESP_ERR_INVALID_STATE) _notice = text(TextId::BatteryOtgBusy);
                    else show_result(result);
                    draw(false);
                }, false);
                _rows.back().label = std::to_string(preset) + " mA";
                _rows.back().inline_detail = true;
            }
            break;
        }
        case TextId::SettingsApps:
            add(TextId::Bookshelf, {}, push<BookshelfSettingsActivity>);
            group(TextId::Music);
            add(TextId::Map, {}, push<MapSettingsActivity>);
            group(TextId::RssNews);
            add(TextId::Weather,
                text(weather::load_config().source == weather::Source::Amap
                         ? TextId::WeatherAmap : TextId::WeatherQWeather),
                launch_weather_settings);
            add(TextId::Xiaohongshu, {}, launch_xhs_settings);
            break;
        case TextId::RssNews:
            add(TextId::RssOnline, {}, launch_rss_online_settings);
            add(TextId::ClearRssCache, {}, push<RssCacheSettingsActivity>);
            break;
        case TextId::SettingsAi: {
            DeepSeekConfig config;
            deepseek_config_load(&config);
            const auto *model = ai_selected_speech_model(config);
            add(TextId::AiModels, {}, launch_ai_model_settings);
            group(TextId::AiTranslate);
            add(TextId::AiSpeechModel, model ? model->id : text(TextId::Off), [] {
                ActivityManager::instance().push(new AiSettingsActivity(AiSettingsActivity::Page::SpeechModel, AiProvider::Alibaba));
            });
            break;
        }
        case TextId::AiTranslate: {
            const auto preferences = reader_translation::load_preferences();
            DeepSeekConfig config;
            deepseek_config_load(&config);
            const auto *model = reader_translation::selected_model(preferences, config);
            add(TextId::AiTranslationModel, model ? model->id : "", [this] { translation_model(); });
            add(TextId::AiTranslationLanguage, text(reader_translation::language_label(preferences.language)),
                launch_reader_translation_language_picker);
            add(TextId::AiTranslationDisplay, text(reader_translation::display_mode_label(preferences.display_mode)),
                launch_reader_translation_display_picker);
            break;
        }
        case TextId::SystemAndUpdates:
            add(TextId::FirmwareVersion, esp_app_get_description()->version);
            add(TextId::Language, ui_locale::native_name(ui_locale::get()), push<LanguageSettingsActivity>);
            add(TextId::DateAndTime, time_basis_label(), push<DateTimeSettingsActivity>);
            add(TextId::RestoreDefaults, {}, push<RestoreDefaultsActivity>);
            break;
        case TextId::Laboratory:
            add(TextId::Emulator, {}, launch_emulator);
            add(TextId::EpdDiagnostics, {}, launch_epd_diagnostics);
            break;
        default: break;
        }
    }

    void draw(bool quality) {
        rebuild();
        const int rows = visible_rows();
        _first = std::clamp(_first, 0, std::max(0, int(_rows.size()) - rows));
        _focus = std::clamp(_focus, 0, std::max(0, int(_rows.size()) - 1));
        if (_focus >= _first + rows) _first = _focus - rows + 1;
        auto &display = M5.Display;
        constexpr int icon_edge = 32, icon_gap = 14;
        const bool has_icons = _page == TextId::Settings;
        const int width = display.width();
        const int icon_left = PAD + list_focus::text_inset();
        const int left = icon_left + (has_icons ? icon_edge + icon_gap : 0);
        const int row_h = row_height(), line_h = system_font::line_height();
        display.startWrite();
        display.setEpdMode(quality ? epd_mode_t::epd_quality : epd_mode_t::epd_text);
        display.fillScreen(TFT_WHITE);
        draw_header(text(_page));
        for (int index = _first; index < int(_rows.size()) && index < _first + rows; ++index) {
            const auto &row = _rows[index];
            const int top = HEADER_H + (index - _first) * row_h;
            const bool arrow = row.arrow && bool(row.action);
            const int available = width - left - PAD - (row.toggle >= 0 ? 72 : arrow ? 34 : 0);
            const bool has_detail = !row.detail.empty();
            const bool subtitle = has_detail && !row.inline_detail;
            const int main_y = top + (row.title == TextId::Volume || subtitle
                                   ? (row_h - 2 * line_h) / 2 : (row_h - line_h) / 2);
            const auto trailing = row.inline_detail ? system_font::ellipsize(row.detail, available / 2) : std::string{};
            const int title_width = trailing.empty() ? available : available - system_font::measure(trailing) - 18;
            display.drawFastHLine(PAD, top + row_h - 1, width - 2 * PAD, TFT_BLACK);
            list_focus::draw(display, PAD, top, row_h, index == _focus);
            if (const auto *icon = has_icons ? settings_icon(row.title) : nullptr) {
                const int longest = std::max(icon->width, icon->height);
                draw_icon_1bpp(display, *icon, icon_left + icon_edge / 2, top + row_h / 2,
                               TFT_BLACK, TFT_WHITE,
                               (icon->width * icon_edge + longest / 2) / longest,
                               (icon->height * icon_edge + longest / 2) / longest);
            }
            const char *label = row.label.empty() ? text(row.title) : row.label.c_str();
            system_font::draw_left(display, system_font::ellipsize(label, title_width), left, main_y);
            if (row.title == TextId::Volume) {
                const int volume = std::clamp(audio_radio_get_volume(), 0, 100);
                system_font::draw_right(display, std::to_string(volume) + "%", width - PAD, main_y);
                frontlight_controls::draw_slider(display, volume * 10, slider_left(), slider_right(), top + row_h - 23);
            } else if (subtitle) {
                system_font::draw_left(display, system_font::ellipsize(row.detail, available), left, main_y + line_h,
                                       TFT_DARKGRAY);
            } else if (!trailing.empty()) {
                system_font::draw_right(display, trailing, left + available, main_y, TFT_DARKGRAY);
            }
            if (row.toggle >= 0) {
                const int x = width - PAD - 56, y = top + (row_h - 30) / 2;
                if (row.toggle) display.fillRoundRect(x, y, 56, 30, 15, TFT_BLACK);
                else display.drawRoundRect(x, y, 56, 30, 15, TFT_BLACK);
                display.fillCircle(x + (row.toggle ? 40 : 16), y + 15, 10,
                                   row.toggle ? TFT_WHITE : TFT_BLACK);
            } else if (arrow) {
                system_font::draw_right(display, ">", width - PAD, top + (row_h - line_h) / 2);
            }
        }
        if (!_notice.empty()) {
            constexpr int px = 24;
            system_font::draw_left_sized(display, app_status_bar::fit(_notice, width - 2 * PAD, px),
                                         PAD, display.height() - 37, px);
        }
        display.display();
        display.endWrite();
    }
};
#endif

class WifiSetupGuideActivity final : public StatusBarActivity {
public:
    void on_create() override
    {
        _exit_at_us = esp_timer_get_time() + 2500000;
        M5.Display.startWrite();
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        M5.Display.fillScreen(TFT_WHITE);
        draw_header(ui_locale::text(wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_OFF
            ? (wifi_setting_airplane_mode() ? ui_locale::TextId::AirplaneMode : ui_locale::TextId::NetworkOff)
            : ui_locale::TextId::WifiRequired));
        system_font::draw_center(M5.Display, ui_locale::text(wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_OFF
                ? ui_locale::TextId::NetworkOff : ui_locale::TextId::WifiNotConfigured),
                                 M5.Display.width() / 2, 350, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::OpenWifiSettingsHint),
                                 M5.Display.width() / 2, 440, TFT_BLACK);
        system_font::draw_center(M5.Display, ui_locale::text(ui_locale::TextId::Returning),
                                 M5.Display.width() / 2, 560, TFT_BLACK);
        M5.Display.display();
        M5.Display.endWrite();
    }

    void loop() override
    {
        if (esp_timer_get_time() >= _exit_at_us) { close(); return; }
        StatusBarActivity::loop();
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (status_bar_touch(event)) return true;
        if (event.type == TouchEventType::Tap || event.type == TouchEventType::Back) {
            close();
            return true;
        }
        return false;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK || key == APP_KEY_OK) {
            close();
            return true;
        }
        return false;
    }

private:
    int64_t _exit_at_us = 0;
    bool _closing = false;

    void close()
    {
        if (_closing) return;
        _closing = true;
        ActivityManager::instance().pop();
    }
};

}  // namespace

void launch_ai_model_settings()
{
    ActivityManager::instance().push(new AiSettingsActivity());
}

void launch_reader_translation_language_picker()
{
    ActivityManager::instance().push(new AiSettingsActivity(AiSettingsActivity::Page::TranslationLanguage));
}

void launch_reader_translation_display_picker()
{
    ActivityManager::instance().push(new AiSettingsActivity(AiSettingsActivity::Page::TranslationDisplay));
}

void launch_ai_model_picker(DeepSeekModel selected, std::function<void(DeepSeekModel)> on_pick)
{
    ActivityManager::instance().push(new AiSettingsActivity(
        AiSettingsActivity::Page::Picker, AiProvider::DeepSeek, selected, std::move(on_pick)));
}

void launch_settings()
{
    ActivityManager::instance().push(new SettingActivity());
}

bool ensure_wifi_configured_or_show_guide()
{
    if (wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_OFF) {
        ActivityManager::instance().push(new WifiSetupGuideActivity());
        return false;
    }
    if (wifi_setting_get_network_mode() == WIFI_SETTING_NETWORK_CELLULAR) {
        return true;
    }
    char ssid[WIFI_SETTING_SSID_MAX_LEN + 1] = {};
    char password[WIFI_SETTING_PASSWORD_MAX_LEN + 1] = {};
    if (wifi_setting_load_credentials(ssid, sizeof(ssid), password, sizeof(password))) {
        return true;
    }
    ActivityManager::instance().push(new WifiSetupGuideActivity());
    return false;
}


void launch_rss_online_settings()
{
    ActivityManager::instance().push(new RssOnlineSettingsActivity());
}
