#pragma once

#include <esp_err.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

enum class DeepSeekModel : uint8_t { Flash = 0, Pro = 1 };
enum class AiProvider : uint8_t { DeepSeek, Tencent, Alibaba };
enum class AiProtocol : uint8_t { Chat, Responses, Messages, DashScopeAsr };

enum AiModality : uint8_t { AiText = 1, AiImage = 2, AiAudio = 4, AiVideo = 8, AiDocument = 16 };
constexpr uint8_t AI_MEDIA_TYPES = AiText | AiImage | AiAudio | AiVideo;
constexpr uint8_t AI_INPUT_TYPES = AI_MEDIA_TYPES | AiDocument;

struct AiModelConfig {
    DeepSeekModel ref = DeepSeekModel::Flash;
    AiProvider provider = AiProvider::DeepSeek;
    std::string id;
    AiProtocol protocol = AiProtocol::Chat;
    uint8_t input = AiText;
    uint8_t output = AiText;

    bool multimodal() const
    {
        const unsigned types = (input | output) & AI_MEDIA_TYPES;
        return (types & (types - 1)) != 0;
    }
};

struct AiProviderConfig {
    std::string api_key;
    std::string base_url;
};

struct DeepSeekConfig {
    std::array<AiProviderConfig, 3> providers;
    std::vector<AiModelConfig> models;
    DeepSeekModel default_model = DeepSeekModel::Flash;
    std::string speech_model_id;
};

bool deepseek_config_load(DeepSeekConfig *config);
esp_err_t ai_save_api_key(AiProvider provider, const std::string &key);
bool ai_save_speech_model(const std::string &id);
bool ai_supports_speech_transcription(const AiModelConfig &model);
const AiModelConfig *ai_selected_speech_model(const DeepSeekConfig &config);
bool ai_save_alibaba_url(const std::string &url);
bool ai_save_model(AiProvider provider, const AiModelConfig &model, bool add);
bool ai_remove_model(AiProvider provider, DeepSeekModel ref);
bool deepseek_config_save_default_model(DeepSeekModel model);
const AiModelConfig *ai_find_model(const DeepSeekConfig &config, DeepSeekModel ref);
bool ai_text_chat_available(const DeepSeekConfig &config, const AiModelConfig &model);
bool ai_supports_chat_image(const AiModelConfig &model);
const AiProviderConfig &ai_provider_config(const DeepSeekConfig &config, AiProvider provider);
std::string ai_model_label(const DeepSeekConfig &config, DeepSeekModel model);
std::string ai_model_storage_id(DeepSeekModel model);
DeepSeekModel ai_model_from_storage_id(const std::string &id);
const char *ai_protocol_name(AiProtocol protocol);
