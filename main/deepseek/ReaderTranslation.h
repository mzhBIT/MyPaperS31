#pragma once

#include "deepseek/DeepSeekClient.h"
#include "ui/UiLocale.h"

#include <string_view>

namespace reader_translation {

enum class Language : uint8_t { SimplifiedChinese, TraditionalChinese, English, Japanese,
                                Korean, French, German, Spanish, Russian, Portuguese, Count };

enum class DisplayMode : uint8_t { Translation, TopBottom, Count };

struct Preferences {
    DeepSeekModel model = DeepSeekModel::Flash;
    std::string model_id;
    Language language = Language::SimplifiedChinese;
    DisplayMode display_mode = DisplayMode::Translation;
};

Preferences load_preferences();
bool save_model(const AiModelConfig &model);
bool save_language(Language language);
bool save_display_mode(DisplayMode mode);
ui_locale::TextId display_mode_label(DisplayMode mode);
const AiModelConfig *selected_model(const Preferences &preferences, const DeepSeekConfig &config);
const char *language_name(Language language);
ui_locale::TextId language_label(Language language);
std::vector<std::string_view> split_text(std::string_view text);
DeepSeekClientResult translate_chunk(const DeepSeekConfig &config, DeepSeekModel model,
                                     Language language, std::string_view source,
                                     const std::atomic_bool &cancel);

} // namespace reader_translation
