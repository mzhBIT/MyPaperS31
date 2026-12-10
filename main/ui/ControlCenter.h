#pragma once
#include "input/touch_input.h"
#include <esp_err.h>

void control_center_load_preferences();
bool control_center_radio_busy();
bool control_center_swipe_enabled();
bool control_center_memory_visible();
esp_err_t control_center_set_swipe_enabled(bool enabled);
esp_err_t control_center_set_memory_visible(bool visible);

// Main-thread global edge gesture; consumed gestures never reach applications.
bool control_center_handle_touch(const TouchEvent& event);
void control_center_service();
