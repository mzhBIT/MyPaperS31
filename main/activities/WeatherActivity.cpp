#include "activities/WeatherActivity.h"

#include "activities/ActivityManager.h"
#include "activities/StatusBarActivity.h"
#include "activities/TextInputActivity.h"
#include "map/AmapConfig.h"
#include "ui/ListFocus.h"
#include "ui/UiLocale.h"
#include "ui/icon_bitmap_1bpp.h"
#include "weather/Weather.h"
#include "weather/WeatherIconData.h"
#include <algorithm>
#if CONFIG_IDF_TARGET_ESP32S31
#include <esp_heap_caps.h>
#include <new>
#endif
#include <utility>

namespace {
using ui_locale::TextId;
using ui_locale::text;
constexpr int pad = 24, header = app_status_bar::height, city_row_height = 102;
constexpr size_t hours_per_page = 6;
constexpr uint32_t cache_ms = 10 * 60 * 1000;

struct Cache {
    weather::Forecast forecast;
    weather::Place place;
    std::string host;
    weather::Source source = weather::Source::QWeather;
    ui_locale::Language language = ui_locale::Language::English;
    uint32_t fetched_at = 0;
};
#if CONFIG_IDF_TARGET_ESP32S31
Cache *cache = nullptr;

Cache *weather_cache(bool create = false)
{
    if (!cache && create) {
        void *memory = heap_caps_malloc(sizeof(Cache), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (memory) cache = new (memory) Cache{};
    }
    return cache;
}
#else
Cache cache;
Cache *weather_cache(bool = false) { return &cache; }
#endif

const char *language()
{
    switch (ui_locale::get()) {
        case ui_locale::Language::SimplifiedChinese: return "zh-hans";
        case ui_locale::Language::TraditionalChinese: return "zh-hant";
        default: return "en";
    }
}

bool same_place(const weather::Place &a, const weather::Place &b)
{
    return a.adcode == b.adcode && a.latitude == b.latitude && a.longitude == b.longitude;
}

std::string number(float value, const char *suffix = "")
{
    if (!std::isfinite(value)) return "--";
    return std::to_string(std::lround(value)) + suffix;
}

void centered(const std::string &label, int x, int y, int px, int max_width)
{
    const auto fitted = app_status_bar::fit(label, max_width, px);
    system_font::draw_left_sized(M5.Display, fitted, x - system_font::measure(fitted, px) / 2,
                                system_font::centered_y(fitted, y, px), px);
}

void left(const std::string &label, int x, int y, int px, int max_width)
{
    const auto fitted = app_status_bar::fit(label, max_width, px);
    system_font::draw_left_sized(M5.Display, fitted, x, system_font::centered_y(fitted, y, px), px);
}

int label_px() { return std::clamp(system_font::pixel_size(), 24, 36); }

void begin_page(epd_mode_t mode = epd_mode_t::epd_text)
{
    M5.Display.startWrite();
    M5.Display.setDither(false);
    M5.Display.setEpdMode(mode);
    M5.Display.fillScreen(TFT_WHITE);
}
void end_page()
{
    M5.Display.display();
    M5.Display.endWrite();
}

void icon(int code, int cx, int cy, int size)
{
    using namespace weather::icons;
    const auto found = std::lower_bound(std::begin(conditions), std::end(conditions), code,
        [](const Icon &entry, int value) { return entry.code < value; });
    const auto &entry = found != std::end(conditions) && found->code == code ? *found : conditions[std::size(conditions) - 1];
    draw_icon_1bpp(M5.Display, {entry.bitmap, edge, edge, edge / 8, sizeof(entry.bitmap), edge / 2, edge / 2},
                  cx, cy, TFT_BLACK, TFT_WHITE, size, size);
}

TextId error_text(weather::Error error)
{
    switch (error) {
        case weather::Error::Busy: return TextId::WeatherBusy;
        case weather::Error::Network: return TextId::WeatherNetwork;
        case weather::Error::Clock: return TextId::WeatherClock;
        case weather::Error::Credentials: return TextId::WeatherCredentials;
        case weather::Error::Quota: return TextId::WeatherQuota;
        default: return TextId::WeatherUnavailable;
    }
}

class Setup final : public StatusBarActivity {
public:
    void on_create() override {}
    void on_show() override { draw(); }
    bool on_touch(const TouchEvent &event) override
    {
        if (event.type == TouchEventType::Back) { ActivityManager::instance().pop(); return true; }
        if (event.type != TouchEventType::Tap || event.y < header || event.y >= header + row_count() * row_h)
            return status_bar_touch(event);
        _focus = (event.y - header) / row_h;
        activate();
        return true;
    }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) ActivityManager::instance().pop();
        else if (key == APP_KEY_OK) activate();
        else if (key == APP_KEY_UP || key == APP_KEY_DOWN) {
            const int count = row_count();
            _focus = (_focus + (key == APP_KEY_UP ? count - 1 : 1)) % count;
            draw();
        } else return false;
        return true;
    }

private:
    static constexpr int row_h = 110;
    struct Row { TextId title; std::string weather::Config::*field; };
    static constexpr Row rows[] = {
        {TextId::WeatherHost, &weather::Config::host},
        {TextId::WeatherKeyId, &weather::Config::key_id},
        {TextId::WeatherDeveloperId, &weather::Config::developer_id},
        {TextId::WeatherProjectId, &weather::Config::project_id},
        {TextId::WeatherPrivateKey, &weather::Config::private_key},
        {TextId::Save, nullptr},
    };
    weather::Config _draft = weather::load_config();
    int _focus = 0;
    bool _failed = false;

    bool uses_amap() const { return _draft.source == weather::Source::Amap; }
    int row_count() const { return uses_amap() ? 2 : 1 + int(std::size(rows)); }

    void activate()
    {
        if (_focus == 0) {
            const auto next = uses_amap() ? weather::Source::QWeather : weather::Source::Amap;
            _failed = !weather::save_source(next);
            if (!_failed) {
                _draft.source = next;
                _draft.amap_key = weather::load_config().amap_key;
            }
            draw();
            return;
        }
        if (uses_amap()) {
            TextInputOptions options;
            options.title = text(TextId::AmapWebServiceKey);
            options.submit_label = text(TextId::Save);
            options.initial_text = _draft.amap_key;
            options.max_bytes = 255;
            options.start_in_chinese = false;
            options.secret = true;
            options.text_refresh = true;
            options.unified_status_bar = true;
            launch_text_input(options, [this](const std::string &value) {
                _failed = !amap_config_save_api_key(value);
                if (!_failed) _draft.amap_key = value;
            });
            return;
        }
        const auto &row = rows[_focus - 1];
        if (!row.field) {
            if (weather::save_config(_draft)) {
                ActivityManager::instance().pop();
                return;
            }
            _failed = true;
            draw();
            return;
        }
        const auto field = row.field;
        const bool secret = field == &weather::Config::private_key;
        const bool host = field == &weather::Config::host;
        TextInputOptions options;
        options.title = text(row.title);
        options.initial_text = _draft.*field;
        options.max_bytes = secret ? weather::private_key_input_limit
                                   : host ? weather::host_limit + 9 : weather::id_limit;
        options.start_in_chinese = false;
        options.secret = secret;
        options.text_refresh = true;
        options.unified_status_bar = true;
        options.validate = [secret, host](const std::string &value) -> std::string {
            if (value.empty()) return {};
            if (secret) return weather::valid_private_key(weather::normalize_private_key(value))
                                  ? "" : text(TextId::WeatherInvalidPrivateKey);
            if (host) return weather::valid_host(weather::normalize_host(value))
                                ? "" : text(TextId::WeatherHostInvalid);
            return weather::valid_id(value) ? "" : text(TextId::WeatherInvalidId);
        };
        launch_text_input(options, [this, field, secret, host](const std::string &value) {
            _draft.*field = secret ? weather::normalize_private_key(value)
                                  : host ? weather::normalize_host(value) : value;
            _failed = false;
        });
    }

    void draw()
    {
        const int w = M5.Display.width();
        begin_page();
        draw_header(text(TextId::WeatherSetup));
        auto draw_row = [&](int index, TextId title, const std::string &detail) {
            const int y = header + index * row_h, x = pad + list_focus::text_inset();
            list_focus::draw(M5.Display, pad, y, row_h, index == _focus);
            left(text(title), x, y + (detail.empty() ? 55 : 33), label_px(), w - 3 * pad);
            if (!detail.empty()) left(detail, x, y + 76, 24, w - 3 * pad);
            M5.Display.drawFastHLine(pad, y + row_h - 1, w - 2 * pad, TFT_BLACK);
        };
        draw_row(0, TextId::WeatherSource, text(uses_amap() ? TextId::WeatherAmap : TextId::WeatherQWeather));
        if (uses_amap()) {
            draw_row(1, TextId::AmapWebServiceKey,
                     text(_draft.amap_key.empty() ? TextId::NotConfigured : TextId::ApiKeyConfigured));
        } else {
            for (size_t i = 0; i < std::size(rows); ++i) {
                const auto &row = rows[i];
                std::string hint;
                if (row.field) {
                    const auto &value = _draft.*row.field;
                    hint = value.empty() ? text(TextId::NotConfigured)
                        : row.field == &weather::Config::private_key ? "********" : value;
                }
                draw_row(int(i) + 1, row.title, hint);
            }
        }
        if (_failed) centered(text(TextId::NvsSaveFailed), w / 2, header + row_count() * row_h + 50,
                              label_px(), w - 2 * pad);
        end_page();
    }
};

class WeatherActivity final : public StatusBarActivity {
public:
    void on_create() override {}
    ~WeatherActivity() override { cancel(); }
    void on_hide() override { cancel(); }
    bool can_standby() const override { return !_job || _job->done.load(std::memory_order_acquire); }
    bool allow_system_home() const override { return can_standby(); }
    bool on_cover_home_key() override
    {
        close(true);
        return true;
    }
    void on_overlay_dismiss(bool restore) override { if (!restore) _dirty = true; }
    void on_standby_resume() override { _dirty = true; }

    void on_show() override
    {
        auto config = weather::load_config();
        const bool changed = !(config == _config);
        _config = std::move(config);
        if (!_shown || changed) {
            _shown = true;
            _place = weather::load_place(_config.source);
            _results.clear();
            _hour_start = 0;
            _notice = TextId::Count;
            show_cached();
            if (_config.ready() && _place.valid(_config.source) &&
                (!cache_matches() || uint32_t(lgfx::millis() - weather_cache()->fetched_at) >= cache_ms))
                request(weather::Job::Kind::Forecast);
        }
        _dirty = true;
    }

    void loop() override
    {
        if (_job && _job->done.load(std::memory_order_acquire)) complete();
        if (_closing && !_job && !M5.Display.displayBusy()) {
            if (_return_home) ActivityManager::instance().pop_to_root();
            else ActivityManager::instance().pop();
            return;
        }
        if (_dirty && !M5.Display.displayBusy() && !touch_input_needs_fast_poll()) {
            draw();
            return;
        }
        if (!_dirty) StatusBarActivity::loop();
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (_closing) return true;
        if (event.type == TouchEventType::Back) return back();
        if (!_results.empty() && event.type == TouchEventType::Tap && event.y >= header &&
            event.y < header + int(_results.size()) * city_row_height) {
            pick((event.y - header) / city_row_height);
            return true;
        }
        if (event.type == TouchEventType::Tap && event.y >= action_y()) {
            const int button = std::clamp(3 * event.x / int(M5.Display.width()), 0, 2);
            if (button == 0) search();
            else if (button == 1) {
                if (_results.empty() && _forecast.available()) {
                    _details = !_details;
                    _dirty = true;
                }
            } else refresh();
            return true;
        }
        if (_results.empty() && !_details && event.start_y >= hourly_y() && event.start_y < daily_y()) {
            if (event.type == TouchEventType::SwipeLeft) return turn_hours(1);
            if (event.type == TouchEventType::SwipeRight) return turn_hours(-1);
        }
        if (_results.empty() && event.type == TouchEventType::SwipeDown) { refresh(); return true; }
        return status_bar_touch(event);
    }

    bool on_key(int key) override
    {
        if (_closing) return true;
        if (key == APP_KEY_BACK) return back();
        if (key == APP_KEY_OK) {
            if (_results.empty()) search();
            else pick(_selected);
            return true;
        }
        if (key != APP_KEY_UP && key != APP_KEY_DOWN) return false;
        const int delta = key == APP_KEY_UP ? -1 : 1;
        if (!_results.empty()) {
            _selected = std::clamp(_selected + delta, 0, int(_results.size()) - 1);
            _dirty = true;
            return true;
        }
        return turn_hours(delta);
    }

private:
    weather::Config _config;
    weather::Place _place;
    weather::Forecast _forecast;
    std::vector<weather::City> _results;
    std::shared_ptr<weather::Job> _job;
    TextId _notice = TextId::Count;
    int _selected = 0;
    size_t _hour_start = 0;
    bool _dirty = true, _details = false, _shown = false;
    bool _first_draw = true;
    bool _closing = false, _return_home = false;

    int action_y() const { return M5.Display.height() - 72; }
    int footer_y() const { return action_y() - 32; }
    int hourly_y() const { return header + (footer_y() - header) * 32 / 100; }
    int daily_y() const { return header + (footer_y() - header) * 52 / 100; }

    bool cache_matches() const
    {
        const auto *cached = weather_cache();
        return _config.ready() && cached && cached->forecast.available() && same_place(cached->place, _place) &&
               cached->source == _config.source && cached->host == _config.host &&
               cached->language == ui_locale::get();
    }

    void show_cached() { _forecast = cache_matches() ? weather_cache()->forecast : weather::Forecast{}; }

    void cancel()
    {
        if (_job) _job->cancelled.store(true);
    }

    void close(bool return_home = false)
    {
        _return_home = _return_home || return_home;
        if (_closing) return;
        _closing = true;
        cancel();
        _dirty = true;
    }

    void request(weather::Job::Kind kind, std::string query = {})
    {
        if (_job) return;
        auto job = std::make_shared<weather::Job>(kind);
        job->place = _place;
        job->query = std::move(query);
        _notice = TextId::Count;
        if (weather::start(job, _config, language())) _job = std::move(job);
        else _notice = TextId::WeatherBusy;
        _dirty = true;
    }

    void complete()
    {
        auto job = std::exchange(_job, {});
        if (job->cancelled.load()) { _dirty = true; return; }
        _notice = job->error == weather::Error::None ? TextId::Count : error_text(job->error);
        if (job->kind == weather::Job::Kind::Search) {
            _results = std::move(job->cities);
            _selected = 0;
            if (_results.empty() && _notice == TextId::Count) _notice = TextId::WeatherNoCities;
        } else if (job->forecast.available()) {
            auto &fresh = job->forecast;
            if (std::isfinite(fresh.now.temperature)) _forecast.now = std::move(fresh.now);
            _forecast.air_quality = std::move(fresh.air_quality);
            if (fresh.hours_used) {
                _forecast.hours = std::move(fresh.hours);
                _forecast.hours_used = fresh.hours_used;
                if (_hour_start >= fresh.hours_used) _hour_start = 0;
            }
            if (fresh.days_used) {
                _forecast.days = std::move(fresh.days);
                _forecast.days_used = fresh.days_used;
            }
            // Keep partial/stale weather visible, but permit a retry on reentry.
            if (auto *cached = weather_cache(true)) {
                *cached = {_forecast, _place, _config.host, _config.source, ui_locale::get(),
                           job->error == weather::Error::None ? lgfx::millis() : lgfx::millis() - cache_ms};
            }
        }
        _dirty = true;
    }

    void search()
    {
        if (_job) return;
        if (!_config.ready()) { launch_weather_settings(); return; }
        TextInputOptions options;
        options.title = text(TextId::WeatherCity);
        options.max_bytes = 80;
        options.start_in_chinese = ui_locale::get() != ui_locale::Language::English;
        options.text_refresh = true;
        options.unified_status_bar = true;
        options.validate = [](const std::string &value) -> std::string {
            return value.find_first_not_of(" \t\r\n") != std::string::npos ? "" : text(TextId::WeatherCityRequired);
        };
        launch_text_input(options, [this](const std::string &query) {
            _results.clear();
            request(weather::Job::Kind::Search, query);
        });
    }

    void refresh()
    {
        if (!_results.empty()) { search(); return; }
        if (!_config.ready()) { launch_weather_settings(); return; }
        if (!_place.valid(_config.source)) { search(); return; }
        request(weather::Job::Kind::Forecast);
    }

    void pick(int index)
    {
        auto place = _results[index].place;
        if (!weather::save_place(place, _config.source)) {
            _notice = TextId::NvsSaveFailed;
            _dirty = true;
            return;
        }
        _place = std::move(place);
        _results.clear();
        _details = false;
        _hour_start = 0;
        show_cached();
        request(weather::Job::Kind::Forecast);
    }

    bool back()
    {
        if (!_results.empty() || _details) {
            _results.clear();
            _details = false;
            _notice = TextId::Count;
            _dirty = true;
        } else close();
        return true;
    }

    bool turn_hours(int direction)
    {
        if (_details || !_forecast.hours_used) return false;
        const int last = int((_forecast.hours_used - 1) / hours_per_page);
        const size_t page = std::clamp(int(_hour_start / hours_per_page) + direction, 0, last);
        if (page * hours_per_page != _hour_start) {
            _hour_start = page * hours_per_page;
            _dirty = true;
        }
        return true;
    }

    void draw_overview(int w)
    {
        const int px = label_px();
        const auto &now = _forecast.now;
        const int hero_end = hourly_y();
        centered(_place.name, w / 2, header + 42, px + 8, w - 2 * pad);
        const int icon_x = w / 3, temperature_x = w - icon_x;
        const int summary_width = temperature_x - icon_x - pad;
        const int caption_y = hero_end - 82;
        const int value_y = caption_y - 72;
        icon(now.icon, icon_x, value_y, 96);
        centered(number(now.temperature, "°"), temperature_x, value_y, 96, summary_width);

        if (_forecast.days_used) {
            const auto &day = _forecast.days[0];
            centered(number(day.low, "°") + " / " + number(day.high, "°"),
                     icon_x, caption_y, px, summary_width);
        }
        const int detail_y = hero_end - 34;
        centered(now.text.empty() ? "--" : now.text, icon_x, detail_y, px, summary_width);
        centered(std::string(text(TextId::WeatherAir)) + " " +
                     (_forecast.air_quality.empty() ? "--" : _forecast.air_quality),
                 temperature_x, detail_y, px, summary_width);

        M5.Display.drawFastHLine(pad, hero_end, w - 2 * pad, TFT_BLACK);
        left(text(TextId::WeatherHourly), pad, hero_end + 27, px, w - 2 * pad);
        const int column_width = (w - 2 * pad) / hours_per_page;
        const int hour_center = (hero_end + daily_y()) / 2 + 17;
        const bool amap = _config.source == weather::Source::Amap;
        if (amap) centered("--", w / 2, hour_center, px, w - 2 * pad);
        for (size_t i = 0; i < hours_per_page && _hour_start + i < _forecast.hours_used; ++i) {
            const auto &hour = _forecast.hours[_hour_start + i];
            const int x = pad + int(i) * column_width + column_width / 2;
            centered(hour.time, x, hour_center - 39, 23, column_width);
            icon(hour.icon, x, hour_center, 32);
            centered(number(hour.temperature, "°"), x, hour_center + 42, px, column_width);
        }
        if (_forecast.hours_used > hours_per_page) {
            const std::string page = std::to_string(_hour_start / hours_per_page + 1) + " / " +
                std::to_string((_forecast.hours_used + hours_per_page - 1) / hours_per_page);
            centered(page, w - pad - 55, hero_end + 27, 24, 110);
        }

        M5.Display.drawFastHLine(pad, daily_y(), w - 2 * pad, TFT_BLACK);
        left(text(amap ? TextId::WeatherDailyShort : TextId::WeatherDaily),
             pad, daily_y() + 27, px, w - 2 * pad);
        const int row_start = daily_y() + 53;
        const int row_height = (footer_y() - 34 - row_start) / int(weather::day_count);
        float low = 100, high = -100;
        for (size_t i = 0; i < _forecast.days_used; ++i) {
            low = std::min(low, _forecast.days[i].low);
            high = std::max(high, _forecast.days[i].high);
        }
        const int axis_x = w * 48 / 100, axis_width = w * 28 / 100;
        for (size_t i = 0; i < _forecast.days_used; ++i) {
            const auto &day = _forecast.days[i];
            const int y = row_start + int(i) * row_height + row_height / 2;
            left(day.date.substr(5), pad, y, px, w / 5);
            icon(day.icon, w * 25 / 100, y, std::min(row_height - 4, 36));
            centered(number(day.low, "°"), w * 39 / 100, y, px, w / 8);
            centered(number(day.high, "°"), w * 86 / 100, y, px, w / 8);
            const auto range = std::max(1.0f, high - low);
            const int begin = int(axis_width * (day.low - low) / range);
            const int end = int(axis_width * (day.high - low) / range);
            M5.Display.drawFastHLine(axis_x, y, axis_width, TFT_DARKGRAY);
            M5.Display.fillRoundRect(axis_x + begin, y - 3, std::max(7, end - begin), 7, 3, TFT_BLACK);
        }
    }

    void draw_details(int w)
    {
        const auto &now = _forecast.now;
        const auto &day = _forecast.days[0];
        centered(_place.name, w / 2, header + 54, label_px() + 8, w - 2 * pad);
        const TextId labels[] = {TextId::WeatherFeels, TextId::WeatherHumidity, TextId::WeatherWind,
            TextId::WeatherRain, TextId::WeatherVisibility, TextId::WeatherPressure,
            TextId::WeatherSunrise, TextId::WeatherSunset};
        const std::string values[] = {number(now.feels_like, "°"), number(now.humidity * 100, "%"),
            now.wind_level.empty() ? number(now.wind * 3.6f, " km/h")
                                   : now.wind_level + " " + text(TextId::WeatherWindLevel),
            number(day.rain * 100, "%"),
            number(now.visibility / 1000, " km"), number(now.pressure, " hPa"),
            day.sunrise.empty() ? "--" : day.sunrise, day.sunset.empty() ? "--" : day.sunset};
        const int card_w = (w - 3 * pad) / 2;
        const int top = header + 112;
        const int card_h = (footer_y() - top - 4 * pad) / 4;
        for (int i = 0; i < 8; ++i) {
            const int x = pad + (i % 2) * (card_w + pad), y = top + (i / 2) * (card_h + pad);
            M5.Display.drawRoundRect(x, y, card_w, card_h, 12, TFT_BLACK);
            left(text(labels[i]), x + 16, y + card_h / 4, label_px(), card_w - 32);
            left(values[i], x + 16, y + card_h * 2 / 3, label_px() + 12, card_w - 32);
        }
    }

    void draw_cities(int w)
    {
        for (size_t i = 0; i < _results.size(); ++i) {
            const int y = header + int(i) * city_row_height;
            list_focus::draw(M5.Display, pad, y, city_row_height, int(i) == _selected);
            const int x = pad + list_focus::text_inset();
            left(_results[i].place.name, x, y + 32, label_px() + 4, w - 3 * pad);
            left(_results[i].area, x, y + 74, 24, w - 3 * pad);
            M5.Display.drawFastHLine(pad, y + city_row_height - 1, w - 2 * pad, TFT_BLACK);
        }
    }

    void draw()
    {
        const int w = M5.Display.width();
        begin_page(std::exchange(_first_draw, false) ? epd_mode_t::epd_quality : epd_mode_t::epd_text);
        draw_header(text(_results.empty() ? TextId::Weather : TextId::WeatherCity));
        if (!_results.empty()) draw_cities(w);
        else if (_forecast.available()) {
            if (_details) draw_details(w);
            else draw_overview(w);
        } else {
            icon(101, w / 2, header + 170, 96);
            const auto label = !_config.ready() ? TextId::WeatherConfigure
                : !_place.valid(_config.source) && !_job && _notice == TextId::Count ? TextId::WeatherCityRequired
                : _closing ? TextId::Cancelling : _job ? TextId::Loading : _notice;
            if (label != TextId::Count) centered(text(label), w / 2, header + 266, label_px(), w - 2 * pad);
        }
        const auto status = _closing ? TextId::Cancelling : _job ? TextId::Loading : _notice;
        if (status != TextId::Count && (_forecast.available() || !_results.empty())) {
            M5.Display.fillRect(pad, footer_y() - 33, w - 2 * pad, 33, TFT_WHITE);
            centered(text(status), w / 2, footer_y() - 17, 22, w - 2 * pad);
        }
        const auto attribution = _config.source == weather::Source::Amap
            ? std::string(text(TextId::WeatherAmap)) + " · lbs.amap.com" : "QWeather · www.qweather.com";
        left(attribution, pad, footer_y() + 13, 18, w * 3 / 5);
        if (_forecast.available() && !_forecast.now.time.empty() && _results.empty()) {
            system_font::draw_right_sized(M5.Display, _forecast.now.time, w - pad,
                                         footer_y() + 2, 22);
        }
        M5.Display.drawFastHLine(0, action_y(), w, TFT_BLACK);
        centered(text(_config.ready() ? TextId::WeatherCity : TextId::WeatherSetup),
                 w / 6, action_y() + 37, label_px(), w / 3 - 16);
        if (_forecast.available() && _results.empty())
            centered(text(_details ? TextId::Weather : TextId::WeatherDetails),
                     w / 2, action_y() + 37, label_px(), w / 3 - 16);
        centered(text(_results.empty() ? TextId::RefreshAction : TextId::WeatherSearch),
                 w * 5 / 6, action_y() + 37, label_px(), w / 3 - 16);
        end_page();
        _dirty = false;
    }
};
} // namespace

void launch_weather() { ActivityManager::instance().push(new WeatherActivity()); }
void launch_weather_settings() { ActivityManager::instance().push(new Setup()); }
