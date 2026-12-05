#pragma once

#include "deepseek/DeepSeekConfig.h"

#include <functional>

void launch_settings();
void launch_ai_model_settings();
void launch_ai_model_picker(DeepSeekModel selected, std::function<void(DeepSeekModel)> on_pick);
void launch_reader_translation_language_picker();
void launch_reader_translation_display_picker();
void switch_to_reading_settings();

// Returns true when a default network exists. Otherwise shows a short guide
// activity and returns false so the caller does not start its network stack.
bool ensure_wifi_configured_or_show_guide();
