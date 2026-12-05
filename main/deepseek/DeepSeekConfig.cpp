#include "deepseek/DeepSeekConfig.h"

#include <esp_log.h>
#include <nvs.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>

namespace {

constexpr char TAG[] = "AI_CONFIG";
constexpr char NVS_NAMESPACE[] = "ds_chat";
constexpr char SPEECH_MODEL_KEY[] = "asr_model_id";
constexpr const char *KEYS[] = {"api_key", "tx_key", "ali_key"};
constexpr size_t MAX_API_KEY_BYTES = 255;
constexpr uint8_t TENCENT_FIRST = 16;
constexpr uint8_t ALIBABA_FIRST = 64;
constexpr uint8_t DEEPSEEK_FIRST = 96;
constexpr uint8_t MODEL_SLOTS = 32;
constexpr char REMOVED_PRESET[] = "-";

struct ModelPreset {
    DeepSeekModel ref;
    AiProvider provider;
    const char *id;
    uint8_t input;
};

constexpr ModelPreset PRESETS[] = {
    {DeepSeekModel::Flash, AiProvider::DeepSeek, "deepseek-flash", AiText | AiImage | AiDocument},
    {DeepSeekModel::Pro, AiProvider::DeepSeek, "deepseek-v4-pro", AiText},
    {static_cast<DeepSeekModel>(TENCENT_FIRST), AiProvider::Tencent, "hy4-flash", AiText},
    {static_cast<DeepSeekModel>(ALIBABA_FIRST), AiProvider::Alibaba, "qwen-plus", AiText},
};

const ModelPreset *find_preset(DeepSeekModel ref)
{
    for (const auto &preset : PRESETS) {
        if (preset.ref == ref) return &preset;
    }
    return nullptr;
}

uint8_t first_custom_slot(AiProvider provider)
{
    switch (provider) {
    case AiProvider::DeepSeek: return DEEPSEEK_FIRST;
    case AiProvider::Tencent: return TENCENT_FIRST + 1;
    case AiProvider::Alibaba: return ALIBABA_FIRST + 1;
    }
    return 0;
}

unsigned end_custom_slot(AiProvider provider)
{
    return first_custom_slot(provider) + MODEL_SLOTS - (provider != AiProvider::DeepSeek);
}

std::string read_string(nvs_handle_t handle, const char *key, size_t max_bytes)
{
    size_t size = 0;
    if (nvs_get_str(handle, key, nullptr, &size) != ESP_OK || size <= 1 ||
        size > max_bytes + 1) return {};
    std::string value(size, '\0');
    if (nvs_get_str(handle, key, value.data(), &size) != ESP_OK) return {};
    value.resize(size - 1);
    return value;
}

esp_err_t save_string(const char *key, const std::string &value)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = value.empty() ? nvs_erase_key(handle, key)
                                  : nvs_set_str(handle, key, value.c_str());
    if (err == ESP_ERR_NVS_NOT_FOUND && value.empty()) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

bool visible_ascii(std::string_view value)
{
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch >= 0x21 && ch <= 0x7e;
    });
}

std::string_view trim_ascii_space(std::string_view value)
{
    constexpr std::string_view whitespace = " \t\r\n\f\v";
    const auto first = value.find_first_not_of(whitespace);
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(whitespace) - first + 1);
}

std::string_view api_key_value(std::string_view value)
{
    value = trim_ascii_space(value);
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
        value.front() == value.back()) {
        value = trim_ascii_space(value.substr(1, value.size() - 2));
    }
    if (value.compare(0, 7, "Bearer ") == 0) {
        value = trim_ascii_space(value.substr(7));
    }
    return value;
}

void model_key(uint8_t slot, char (&key)[12])
{
    std::snprintf(key, sizeof(key), "ai_m%u", unsigned(slot));
}

AiProtocol last_protocol(AiProvider provider)
{
    switch (provider) {
    case AiProvider::DeepSeek: return AiProtocol::Chat;
    case AiProvider::Alibaba: return AiProtocol::DashScopeAsr;
    default: return AiProtocol::Messages;
    }
}

std::string load_model_record(nvs_handle_t handle, DeepSeekModel ref)
{
    char key[12];
    model_key(static_cast<uint8_t>(ref), key);
    return handle ? read_string(handle, key, 99) : std::string{};
}

bool apply_model_record(const std::string &value, AiModelConfig *model)
{
    if (value.size() < 4 || value[0] < '0' || value[0] > '0' + unsigned(last_protocol(model->provider)) ||
        value[1] < 'A' || value[1] > 'A' + AI_INPUT_TYPES ||
        value[2] < 'A' || value[2] > 'A' + AI_MEDIA_TYPES) return false;
    const auto id = value.substr(3);
    if (!model->id.empty() && model->id != id) return false;
    model->protocol = static_cast<AiProtocol>(value[0] - '0');
    model->input = value[1] - 'A';
    model->output = value[2] - 'A';
    model->id = id;
    return true;
}

void load_models(nvs_handle_t handle, AiProvider provider, DeepSeekConfig *config)
{
    for (const auto &preset : PRESETS) {
        if (preset.provider != provider) continue;
        const auto value = load_model_record(handle, preset.ref);
        if (value == REMOVED_PRESET) continue;
        AiModelConfig model{preset.ref, provider, preset.id, AiProtocol::Chat, preset.input, AiText};
        apply_model_record(value, &model);
        config->models.push_back(std::move(model));
    }
    for (unsigned i = first_custom_slot(provider); i < end_custom_slot(provider); ++i) {
        AiModelConfig model;
        model.ref = static_cast<DeepSeekModel>(i);
        model.provider = provider;
        if (apply_model_record(load_model_record(handle, model.ref), &model)) {
            config->models.push_back(std::move(model));
        }
    }
}

}  // namespace

bool deepseek_config_load(DeepSeekConfig *config)
{
    if (!config) return false;
    *config = {};
    config->providers[0].base_url = "https://api.deepseek.com";
    config->providers[1].base_url = "https://tokenhub.tencentmaas.com/v1";
    config->providers[2].base_url = "https://dashscope.aliyuncs.com/compatible-mode/v1";
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        for (size_t i = 0; i < config->providers.size(); ++i) {
            auto key = read_string(handle, KEYS[i], MAX_API_KEY_BYTES);
            if (visible_ascii(key)) config->providers[i].api_key = std::move(key);
        }
        auto url = read_string(handle, "ali_url", 255);
        if (!url.empty()) config->providers[2].base_url = std::move(url);
    }
    load_models(handle, AiProvider::DeepSeek, config);
    load_models(handle, AiProvider::Tencent, config);
    load_models(handle, AiProvider::Alibaba, config);
    if (handle) {
        uint8_t model = 0;
        if (nvs_get_u8(handle, "model", &model) == ESP_OK &&
            ai_find_model(*config, static_cast<DeepSeekModel>(model))) {
            config->default_model = static_cast<DeepSeekModel>(model);
        }
        config->speech_model_id = read_string(handle, SPEECH_MODEL_KEY, 96);
        nvs_close(handle);
    }
    const auto *preferred = ai_find_model(*config, config->default_model);
    if (preferred && ai_text_chat_available(*config, *preferred)) return true;
    for (const auto &model : config->models) {
        if (ai_text_chat_available(*config, model)) {
            config->default_model = model.ref;
            return true;
        }
    }
    return false;
}

bool ai_supports_speech_transcription(const AiModelConfig &model)
{
    return model.provider == AiProvider::Alibaba && model.protocol == AiProtocol::DashScopeAsr &&
           (model.input & AiAudio) && (model.output & AiText);
}

const AiModelConfig *ai_selected_speech_model(const DeepSeekConfig &config)
{
    if (config.speech_model_id.empty()) return nullptr;
    for (const auto &model : config.models) {
        if (model.id == config.speech_model_id && ai_supports_speech_transcription(model)) return &model;
    }
    return nullptr;
}

bool ai_save_speech_model(const std::string &id)
{
    if (!id.empty()) {
        DeepSeekConfig config;
        deepseek_config_load(&config);
        config.speech_model_id = id;
        if (!ai_selected_speech_model(config)) return false;
    }
    return save_string(SPEECH_MODEL_KEY, id) == ESP_OK;
}

esp_err_t ai_save_api_key(AiProvider provider, const std::string &key)
{
    const auto index = static_cast<unsigned>(provider);
    const auto value = api_key_value(key);
    if (index >= sizeof(KEYS) / sizeof(KEYS[0]) || (!key.empty() && value.empty()) ||
        value.size() > MAX_API_KEY_BYTES || !visible_ascii(value) ||
        (provider == AiProvider::Tencent && value.find("***") != std::string_view::npos)) {
        return ESP_ERR_INVALID_ARG;
    }

    const auto err = save_string(KEYS[index], std::string(value));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "API key NVS save failed: provider=%u err=%s", index, esp_err_to_name(err));
    }
    return err;
}

bool ai_save_alibaba_url(const std::string &url)
{
    if (url.empty()) return save_string("ali_url", {}) == ESP_OK;
    constexpr size_t prefix = 8;
    if (url.size() > 255 || url.compare(0, prefix, "https://") != 0 ||
        !visible_ascii(url) || url.find_first_of("?#@\\%") != std::string::npos) return false;
    const size_t slash = url.find('/', prefix);
    const auto host = url.substr(prefix, slash - prefix);
    if (host.empty() || host.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:") != std::string::npos) {
        return false;
    }
    const auto end = url.find_last_not_of('/');
    return save_string("ali_url", url.substr(0, end + 1)) == ESP_OK;
}

bool ai_save_model(AiProvider provider, const AiModelConfig &model, bool add)
{
    if (!first_custom_slot(provider) || model.id.empty() || model.id.size() > 96 ||
        !visible_ascii(model.id) || model.input > AI_INPUT_TYPES || model.output > AI_MEDIA_TYPES ||
        unsigned(model.protocol) > unsigned(last_protocol(provider))) return false;
    DeepSeekConfig config;
    deepseek_config_load(&config);
    auto ref = model.ref;
    const ModelPreset *preset = nullptr;
    if (!add) {
        const auto *existing = ai_find_model(config, ref);
        if (!existing || existing->provider != provider || existing->id != model.id) return false;
    } else {
        for (const auto &entry : config.models) {
            if (entry.provider == provider && entry.id == model.id) return false;
        }
        for (const auto &candidate : PRESETS) {
            if (candidate.provider == provider && candidate.id == model.id) {
                preset = &candidate;
                break;
            }
        }
        if (preset) {
            ref = preset->ref;
        } else {
            unsigned slot = first_custom_slot(provider);
            while (slot < end_custom_slot(provider) &&
                   ai_find_model(config, static_cast<DeepSeekModel>(slot))) ++slot;
            if (slot == end_custom_slot(provider)) return false;
            ref = static_cast<DeepSeekModel>(slot);
        }
    }
    char key[12];
    model_key(static_cast<uint8_t>(ref), key);
    const uint8_t input = preset ? preset->input : model.input;
    std::string value{char('0' + unsigned(model.protocol)),
                      char('A' + input), char('A' + model.output)};
    return save_string(key, value + model.id) == ESP_OK;
}

bool ai_remove_model(AiProvider provider, DeepSeekModel ref)
{
    DeepSeekConfig config;
    deepseek_config_load(&config);
    const auto *model = ai_find_model(config, ref);
    if (!model || model->provider != provider) return false;

    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t error = ESP_OK;
    uint8_t chosen = 0;
    if (nvs_get_u8(handle, "model", &chosen) == ESP_OK && chosen == static_cast<uint8_t>(ref)) {
        // A custom model slot can be reused. Clear the old preference before
        // removing its entry so a future model cannot inherit that preference.
        error = nvs_erase_key(handle, "model");
    }
    if (error == ESP_OK && provider == AiProvider::Alibaba && model->id == config.speech_model_id) {
        error = nvs_erase_key(handle, SPEECH_MODEL_KEY);
    }
    if (error == ESP_OK) {
        char key[12];
        model_key(static_cast<uint8_t>(ref), key);
        error = find_preset(ref) ? nvs_set_str(handle, key, REMOVED_PRESET)
                                 : nvs_erase_key(handle, key);
    }
    if (error == ESP_OK) error = nvs_commit(handle);
    nvs_close(handle);
    return error == ESP_OK;
}

bool deepseek_config_save_default_model(DeepSeekModel model)
{
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t err = nvs_set_u8(handle, "model", static_cast<uint8_t>(model));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}

const AiModelConfig *ai_find_model(const DeepSeekConfig &config, DeepSeekModel ref)
{
    for (const auto &model : config.models) {
        if (model.ref == ref) return &model;
    }
    return nullptr;
}

bool ai_text_chat_available(const DeepSeekConfig &config, const AiModelConfig &model)
{
    return model.protocol != AiProtocol::DashScopeAsr &&
           (model.input & AiText) && (model.output & AiText) &&
           !ai_provider_config(config, model.provider).api_key.empty();
}

bool ai_supports_chat_image(const AiModelConfig &model)
{
    return (model.input & AiImage) != 0;
}

const AiProviderConfig &ai_provider_config(const DeepSeekConfig &config, AiProvider provider)
{
    return config.providers[static_cast<unsigned>(provider)];
}

std::string ai_model_label(const DeepSeekConfig &config, DeepSeekModel model)
{
    if (model == DeepSeekModel::Flash) return "DeepSeek Flash";
    if (model == DeepSeekModel::Pro) return "DeepSeek V4 Pro";
    const auto *entry = ai_find_model(config, model);
    return entry ? entry->id : ai_model_storage_id(model);
}

std::string ai_model_storage_id(DeepSeekModel model)
{
    if (model == DeepSeekModel::Flash) return "deepseek-flash";
    if (model == DeepSeekModel::Pro) return "deepseek-v4-pro";
    return "ai-slot-" + std::to_string(static_cast<unsigned>(model));
}

DeepSeekModel ai_model_from_storage_id(const std::string &id)
{
    if (id == "deepseek-v4-pro") return DeepSeekModel::Pro;
    if (id.compare(0, 8, "ai-slot-") == 0 && id.size() > 8 && id.size() <= 10 &&
        id.find_first_not_of("0123456789", 8) == std::string::npos) {
        return static_cast<DeepSeekModel>(std::atoi(id.c_str() + 8));
    }
    return DeepSeekModel::Flash;
}

const char *ai_protocol_name(AiProtocol protocol)
{
    switch (protocol) {
    case AiProtocol::Responses: return "Responses";
    case AiProtocol::Messages: return "Messages";
    case AiProtocol::DashScopeAsr: return "DashScope ASR";
    default: return "Chat Completions";
    }
}
