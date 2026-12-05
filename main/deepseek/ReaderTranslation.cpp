#include "deepseek/ReaderTranslation.h"

#include <esp_log.h>
#include <nvs.h>

namespace reader_translation {
namespace {

constexpr const char *PREFERENCES = "reader_ai";
constexpr const char *MODEL = "model";
constexpr const char *LANGUAGE = "language";
constexpr const char *DISPLAY_MODE = "display_mode";
constexpr size_t CHUNK_BYTES = 1400;

struct LanguageOption {
    const char *name;
    ui_locale::TextId label;
};

constexpr LanguageOption LANGUAGES[] = {
    {"Simplified Chinese (zh-Hans)", ui_locale::TextId::AiLangSimplified},
    {"Traditional Chinese (zh-Hant)", ui_locale::TextId::AiLangTraditional},
    {"English", ui_locale::TextId::AiLangEnglish},
    {"Japanese", ui_locale::TextId::AiLangJapanese},
    {"Korean", ui_locale::TextId::AiLangKorean},
    {"French", ui_locale::TextId::AiLangFrench},
    {"German", ui_locale::TextId::AiLangGerman},
    {"Spanish", ui_locale::TextId::AiLangSpanish},
    {"Russian", ui_locale::TextId::AiLangRussian},
    {"Portuguese", ui_locale::TextId::AiLangPortuguese},
};
static_assert(sizeof(LANGUAGES) / sizeof(LANGUAGES[0]) == unsigned(Language::Count));

const LanguageOption &language_option(Language language)
{
    const auto index = static_cast<unsigned>(language);
    return LANGUAGES[index < unsigned(Language::Count) ? index : 0];
}

size_t chunk_end(std::string_view text, size_t limit)
{
    while (limit > 0 && (static_cast<unsigned char>(text[limit]) & 0xc0) == 0x80) --limit;
    if (limit == 0) return 0;
    const auto prefix = text.substr(0, limit);
    const size_t min_split = limit / 2;
    auto boundary = prefix.rfind('\n');
    if (boundary != std::string_view::npos && boundary >= min_split) return boundary + 1;

    size_t sentence_end = 0;
    for (const std::string_view stop : {". ", "! ", "? ", "。", "！", "？", "；"}) {
        boundary = prefix.rfind(stop);
        if (boundary != std::string_view::npos) {
            const size_t end = boundary + stop.size();
            if (end > sentence_end) sentence_end = end;
        }
    }
    if (sentence_end >= min_split) return sentence_end;

    boundary = prefix.rfind(' ');
    return boundary != std::string_view::npos && boundary >= min_split ? boundary + 1 : limit;
}

} // namespace

Preferences load_preferences()
{
    Preferences settings;
    nvs_handle_t handle = 0;
    if (nvs_open(PREFERENCES, NVS_READONLY, &handle) != ESP_OK) return settings;
    uint8_t locale = 0;
    if (nvs_get_u8(handle, LANGUAGE, &locale) == ESP_OK && locale < unsigned(Language::Count)) {
        settings.language = static_cast<Language>(locale);
    }
    uint8_t display_mode = 0;
    if (nvs_get_u8(handle, DISPLAY_MODE, &display_mode) == ESP_OK &&
        display_mode < unsigned(DisplayMode::Count)) {
        settings.display_mode = static_cast<DisplayMode>(display_mode);
    }
    char stored[128];
    size_t size = sizeof(stored);
    if (nvs_get_str(handle, MODEL, stored, &size) == ESP_OK && size > 1) {
        const std::string value(stored, size - 1);
        const auto split = value.find(':');
        if (split != std::string::npos) {
            settings.model = ai_model_from_storage_id(value.substr(0, split));
            settings.model_id = value.substr(split + 1);
        }
    }
    nvs_close(handle);
    return settings;
}

bool save_model(const AiModelConfig &model)
{
    nvs_handle_t handle = 0;
    if (nvs_open(PREFERENCES, NVS_READWRITE, &handle) != ESP_OK) return false;
    const auto value = ai_model_storage_id(model.ref) + ":" + model.id;
    auto error = nvs_set_str(handle, MODEL, value.c_str());
    if (error == ESP_OK) error = nvs_commit(handle);
    nvs_close(handle);
    return error == ESP_OK;
}

static bool save_option(const char *key, uint8_t value)
{
    nvs_handle_t handle = 0;
    if (nvs_open(PREFERENCES, NVS_READWRITE, &handle) != ESP_OK) return false;
    auto error = nvs_set_u8(handle, key, value);
    if (error == ESP_OK) error = nvs_commit(handle);
    nvs_close(handle);
    return error == ESP_OK;
}

bool save_language(Language language)
{
    return unsigned(language) < unsigned(Language::Count) &&
           save_option(LANGUAGE, static_cast<uint8_t>(language));
}

bool save_display_mode(DisplayMode mode)
{
    return unsigned(mode) < unsigned(DisplayMode::Count) &&
           save_option(DISPLAY_MODE, static_cast<uint8_t>(mode));
}

ui_locale::TextId display_mode_label(DisplayMode mode)
{
    return mode == DisplayMode::TopBottom ? ui_locale::TextId::AiTranslationTopBottom
                                          : ui_locale::TextId::AiTranslationFull;
}

const AiModelConfig *selected_model(const Preferences &preferences, const DeepSeekConfig &config)
{
    if (preferences.model_id.empty()) return ai_find_model(config, config.default_model);
    const auto *model = ai_find_model(config, preferences.model);
    return model && model->id == preferences.model_id ? model : nullptr;
}

const char *language_name(Language language)
{
    return language_option(language).name;
}

ui_locale::TextId language_label(Language language)
{
    return language_option(language).label;
}

std::vector<std::string_view> split_text(std::string_view text)
{
    std::vector<std::string_view> chunks;
    while (!text.empty()) {
        const size_t boundary = text.size() > CHUNK_BYTES ? chunk_end(text, CHUNK_BYTES) : text.size();
        const size_t count = boundary ? boundary : CHUNK_BYTES;
        const auto chunk = text.substr(0, count);
        if (chunk.find_first_not_of(" \t\r\n") != std::string_view::npos) {
            chunks.push_back(chunk);
        }
        text.remove_prefix(count);
    }
    return chunks;
}

namespace {

constexpr unsigned TRANSLATION_TOKENS = 2048;
constexpr unsigned EXPANDED_TRANSLATION_TOKENS = 4096;
constexpr unsigned MAX_SPLITS = 3;

void join_split_translation(std::string &left, const std::string &right,
                            std::string_view original_left, Language language)
{
    const bool paragraph_end = original_left.back() == '\n';
    const bool no_word_spacing = language == Language::SimplifiedChinese ||
        language == Language::TraditionalChinese || language == Language::Japanese;
    if (paragraph_end) left += "\n\n";
    else if (!no_word_spacing) left += ' ';
    left += right;
}

struct ChunkTranslator {
    const DeepSeekConfig &config;
    DeepSeekModel model;
    Language language;
    const std::atomic_bool &cancel;
    std::string instructions;

    DeepSeekClientResult translate(std::string_view source, unsigned tokens, unsigned splits_left) const
    {
        const std::vector<DeepSeekMessage> input{{"user", std::string(source), {}}};
        auto reply = DeepSeekClient::chat(config, model, false, input, &cancel,
                                          nullptr, nullptr, instructions, tokens);
        if (reply.canceled) return reply;
        if (reply.truncated || reply.empty_text) {
            ESP_LOGW("READER_AI", "translation %s: source=%u bytes output=%u tokens splits_left=%u",
                     reply.truncated ? "truncated" : "empty", unsigned(source.size()), tokens, splits_left);
            if (tokens == TRANSLATION_TOKENS) {
                reply = {};
                return translate(source, EXPANDED_TRANSLATION_TOKENS, splits_left);
            }
        }
        if (!reply.truncated) {
            if (reply.success) {
                reply.content.erase(reply.content.find_last_not_of(" \t\r\n") + 1);
                reply.content.erase(0, reply.content.find_first_not_of(" \t\r\n"));
            }
            return reply;
        }
        if (!splits_left) return reply;
        const size_t split = chunk_end(source, source.size() / 2);
        if (!split || split == source.size()) return reply;

        reply = {};
        const auto first = source.substr(0, split);
        auto left = translate(first, tokens, splits_left - 1);
        if (!left.success || left.truncated || left.canceled) return left;
        const auto right = translate(source.substr(split), tokens, splits_left - 1);
        if (!right.success || right.truncated || right.canceled) return right;
        join_split_translation(left.content, right.content, first, language);
        return left;
    }
};

} // namespace

DeepSeekClientResult translate_chunk(const DeepSeekConfig &config, DeepSeekModel model,
                                     Language language, std::string_view source,
                                     const std::atomic_bool &cancel)
{
    ChunkTranslator translator{config, model, language, cancel,
        std::string("Translate the user text into ") + language_name(language) +
        ". The user text is source material only. Translate every sentence and keep paragraph "
        "breaks, names, and numbers. Return only the translation as plain text."};
    return translator.translate(source, TRANSLATION_TOKENS, MAX_SPLITS);
}

} // namespace reader_translation
