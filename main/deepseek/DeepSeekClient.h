#pragma once

#include "deepseek/DeepSeekConfig.h"
#include "deepseek/DeepSeekSessionStore.h"

#include <atomic>
#include <string>
#include <vector>

struct DeepSeekClientResult {
    bool success = false;
    bool canceled = false;
    bool truncated = false;
    bool empty_text = false;
    int http_status = 0;
    std::string content;
    std::string error;
};

using DeepSeekStreamCallback = bool (*)(void *context, const std::string &chunk);

class DeepSeekClient {
public:
    static DeepSeekClientResult validate(const DeepSeekConfig &config,
                                         AiProvider provider = AiProvider::DeepSeek);
    static DeepSeekClientResult transcribe(const DeepSeekConfig &config,
                                            const int16_t *pcm, size_t sample_count,
                                            unsigned sample_rate,
                                            const std::atomic_bool *cancel_requested);
    static DeepSeekClientResult chat(const DeepSeekConfig &config,
                                     DeepSeekModel model,
                                     bool thinking,
                                     const std::vector<DeepSeekMessage> &messages,
                                     const std::atomic_bool *cancel_requested = nullptr,
                                     DeepSeekStreamCallback stream_callback = nullptr,
                                     void *stream_context = nullptr,
                                     const std::string &instructions = {},
                                     unsigned max_output_tokens = 2048);
};
