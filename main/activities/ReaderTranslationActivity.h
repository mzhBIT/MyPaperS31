#pragma once

#include <functional>
#include <string>
#include <vector>

// A result callback replaces the RSS body after all sections have succeeded.
// Without a callback, the activity shows the passage translation on its own page.
using ReaderTranslationResult = std::function<void(std::vector<std::string>)>;

void launch_reader_translation(std::vector<std::string> sections,
                               ReaderTranslationResult on_complete = {});
