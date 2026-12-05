#include "activities/ReaderTranslationActivity.h"

#include "activities/ActivityManager.h"
#include "activities/StatusBarActivity.h"
#include "deepseek/DeepSeekClient.h"
#include "deepseek/ReaderTranslation.h"
#include "ui/Utf8Text.h"
#include "wifi/WifiRequestPowerGuard.h"
#include "wifi/wifi_setting.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <new>

namespace {
using ui_locale::TextId;
using ui_locale::text;
constexpr int PAD = 26;
constexpr int FOOTER = 76;
constexpr const char *TAG = "READER_AI";

struct TranslationJob {
    DeepSeekConfig config;
    DeepSeekModel model = DeepSeekModel::Flash;
    reader_translation::Language language = reader_translation::Language::SimplifiedChinese;
    std::vector<std::string> sections;
    std::vector<std::string> output;
    std::string error;
    size_t total = 0;
    std::atomic_size_t finished{0};
    std::atomic_bool cancel{false};
    std::atomic_bool done{false};
};

void run_translation(TranslationJob &job)
{
    // Keep an existing RSS or reader connection available when the page resumes.
    const bool connected = wifi_setting_is_connected();
    if (!connected && wifi_setting_connect_saved(CONFIG_WIFI_SETTING_CONNECT_TIMEOUT_MS) != ESP_OK) {
        job.error = text(TextId::WifiConnectionFailed);
        wifi_setting_release();
        return;
    }
    {
        wifi::RequestPowerGuard power(TAG);
        for (auto &section : job.sections) {
            std::string translated;
            for (const auto chunk : reader_translation::split_text(section)) {
                if (job.cancel.load()) break;
                auto reply = reader_translation::translate_chunk(
                    job.config, job.model, job.language, chunk, job.cancel);
                if (reply.truncated) {
                    job.error = "Translation was cut short";
                    break;
                }
                if (!reply.success) {
                    job.error = std::move(reply.error);
                    break;
                }
                if (!translated.empty()) translated += "\n\n";
                translated += reply.content;
                job.finished.fetch_add(1, std::memory_order_relaxed);
            }
            if (job.cancel.load() || !job.error.empty()) break;
            job.output.push_back(std::move(translated));
            std::string().swap(section);
        }
    }
    if (!connected) wifi_setting_release();
}

void translation_task(void *argument)
{
    auto *handle = static_cast<std::shared_ptr<TranslationJob> *>(argument);
    auto job = std::move(*handle);
    delete handle;
    run_translation(*job);
    job->done.store(true, std::memory_order_release);
    job.reset();
    vTaskDelete(nullptr);
}

void wrap_text(const std::string &source, int width, std::vector<std::string> &lines)
{
    size_t start = 0;
    while (start < source.size()) {
        const size_t newline = source.find('\n', start);
        const size_t end = newline == std::string::npos ? source.size() : newline;
        if (start == end) {
            lines.emplace_back();
            ++start;
            continue;
        }
        size_t fit = start;
        size_t space = start;
        while (fit < end) {
            const size_t next = ui::utf8::next_boundary(source, fit);
            if (fit > start && system_font::measure(source.substr(start, next - start)) > width) break;
            if (source[fit] == ' ') space = fit;
            fit = next;
        }
        if (fit < end && space > start) fit = space;
        lines.push_back(source.substr(start, fit - start));
        start = fit;
        while (start < end && source[start] == ' ') ++start;
        if (start == end && start < source.size()) ++start;
    }
}

class TranslationActivity final : public StatusBarActivity {
public:
    TranslationActivity(std::vector<std::string> sections, ReaderTranslationResult on_complete)
        : _sections(std::move(sections)), _on_complete(std::move(on_complete))
    {}

    void on_create() override
    {
        auto job = std::make_shared<TranslationJob>();
        deepseek_config_load(&job->config);
        const auto preferences = reader_translation::load_preferences();
        const auto *model = reader_translation::selected_model(preferences, job->config);
        if (!model || !ai_text_chat_available(job->config, *model)) {
            _message = text(TextId::AiConfigureModel);
        } else {
            job->model = model->ref;
            job->language = preferences.language;
            job->sections = std::move(_sections);
            for (const auto &section : job->sections) {
                job->total += reader_translation::split_text(section).size();
            }
            if (job->total) _job = std::move(job);
            else _message = text(TextId::AiTranslationNoText);
        }
        draw();
    }

    bool allow_system_home() const override { return !_job; }
    bool can_standby() const override { return !_job; }

    void loop() override
    {
        if (M5.Display.displayBusy()) return;
        if (_job && !_started) {
            start();
            return;
        }
        if (_job && _job->done.load(std::memory_order_acquire)) {
            if (_job->cancel.load()) {
                ActivityManager::instance().pop();
                return;
            }
            auto job = std::move(_job);
            if (!job->error.empty()) {
                _message = ui_locale::localize_message(job->error);
            } else if (_on_complete) {
                auto accept = std::move(_on_complete);
                accept(std::move(job->output));
                ActivityManager::instance().pop();
                return;
            } else {
                for (const auto &section : job->output) {
                    wrap_text(section, M5.Display.width() - 2 * PAD, _lines);
                }
            }
            draw();
            return;
        }
        if (_job && _shown_progress != _job->finished.load(std::memory_order_relaxed)) {
            draw();
            return;
        }
        StatusBarActivity::loop();
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (event.type == TouchEventType::Back ||
            (event.type == TouchEventType::Tap && event.y >= M5.Display.height() - FOOTER)) {
            return on_key(APP_KEY_BACK);
        }
        if (event.type == TouchEventType::SwipeUp || event.type == TouchEventType::SwipeDown) {
            return on_key(event.type == TouchEventType::SwipeUp ? APP_KEY_DOWN : APP_KEY_UP);
        }
        return true;
    }

    bool on_navigation_key(int direction) override
    {
        return on_key(direction < 0 ? APP_KEY_UP : APP_KEY_DOWN);
    }

    bool on_cover_home_key() override { return on_key(APP_KEY_BACK); }

    bool on_key(int key) override
    {
        if (key == APP_KEY_BACK) {
            if (!_job || !_started) {
                ActivityManager::instance().pop();
            } else {
                _job->cancel.store(true);
                draw();
            }
            return true;
        }
        if (!_job && !_lines.empty() && (key == APP_KEY_UP || key == APP_KEY_DOWN)) {
            const int last = std::max(0, (static_cast<int>(_lines.size()) - 1) / visible_rows());
            _page = std::clamp(_page + (key == APP_KEY_UP ? -1 : 1), 0, last);
            draw();
            return true;
        }
        return false;
    }

private:
    std::vector<std::string> _sections;
    ReaderTranslationResult _on_complete;
    std::shared_ptr<TranslationJob> _job;
    bool _started = false;
    size_t _shown_progress = 0;
    std::string _message;
    std::vector<std::string> _lines;
    int _page = 0;

    void start()
    {
        auto *handle = new (std::nothrow) std::shared_ptr<TranslationJob>(_job);
        // Wi-Fi startup may read NVS. Keep this worker stack in internal RAM.
        if (!handle || xTaskCreatePinnedToCore(translation_task, "reader_ai", 12288, handle,
                                               4, nullptr, 0) != pdPASS) {
            delete handle;
            _job.reset();
            _message = text(TextId::NetworkTaskStartFailed);
            draw();
            return;
        }
        _started = true;
    }

    int visible_rows() const
    {
        const int available = M5.Display.height() - app_status_bar::height - PAD - FOOTER;
        return std::max(1, available / system_font::line_height());
    }

    void draw()
    {
        auto &display = M5.Display;
        display.startWrite();
        display.setEpdMode(epd_mode_t::epd_text);
        display.fillScreen(TFT_WHITE);
        draw_header(text(_on_complete ? TextId::AiTranslateArticle : TextId::AiTranslate));
        int y = app_status_bar::height + PAD;
        if (_job) {
            _shown_progress = _job->finished.load(std::memory_order_relaxed);
            system_font::draw_left(display, text(_job->cancel.load() ? TextId::Cancelling
                                                                     : TextId::AiTranslating), PAD, y);
            y += system_font::line_height();
            system_font::draw_left(display, std::to_string(_shown_progress) + " / " +
                                  std::to_string(_job->total), PAD, y);
        } else if (!_message.empty()) {
            std::vector<std::string> lines;
            wrap_text(_message, display.width() - 2 * PAD, lines);
            for (const auto &line : lines) {
                system_font::draw_left(display, line, PAD, y);
                y += system_font::line_height();
            }
        } else {
            const int first = _page * visible_rows();
            const int end = std::min(first + visible_rows(), static_cast<int>(_lines.size()));
            for (int i = first; i < end; ++i) {
                system_font::draw_left(display, _lines[i], PAD, y);
                y += system_font::line_height();
            }
        }
        const int footer_y = display.height() - FOOTER;
        display.drawFastHLine(PAD, footer_y, display.width() - 2 * PAD, TFT_BLACK);
        system_font::draw_center(display, text(_job ? TextId::Cancel : TextId::Done),
                                display.width() / 2, footer_y + 12);
        if (!_lines.empty()) {
            const std::string pages = std::to_string(_page + 1) + "/" +
                std::to_string((static_cast<int>(_lines.size()) + visible_rows() - 1) / visible_rows());
            system_font::draw_right(display, pages, display.width() - PAD, footer_y + 12);
        }
        display.display();
        display.endWrite();
    }
};
} // namespace

void launch_reader_translation(std::vector<std::string> sections, ReaderTranslationResult on_complete)
{
    ActivityManager::instance().push(new TranslationActivity(std::move(sections), std::move(on_complete)));
}
