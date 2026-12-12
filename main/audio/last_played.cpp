#include "audio/last_played.h"

#include <esp_log.h>
#include <nvs.h>

namespace last_played {
namespace {
constexpr const char *tag = "LAST_PLAYED";
// Covers a full FAT path at the music scanner's supported directory depth.
constexpr size_t max_identity_bytes = 16 * 1024;

const char *key(Source source)
{
    return source == Source::Music ? "track" : "station";
}
}

std::string load(Source source)
{
    nvs_handle_t handle;
    if (nvs_open(nvs_namespace, NVS_READONLY, &handle) != ESP_OK) return {};

    std::string identity;
    size_t size = 0;
    if (nvs_get_blob(handle, key(source), nullptr, &size) == ESP_OK &&
        size > 0 && size <= max_identity_bytes) {
        identity.resize(size);
        if (nvs_get_blob(handle, key(source), identity.data(), &size) != ESP_OK) identity.clear();
    }
    nvs_close(handle);
    return identity;
}

void save(Source source, const std::string &identity)
{
    if (identity.empty() || identity.size() > max_identity_bytes || identity == load(source)) return;

    nvs_handle_t handle;
    auto result = nvs_open(nvs_namespace, NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = nvs_set_blob(handle, key(source), identity.data(), identity.size());
        if (result == ESP_OK) result = nvs_commit(handle);
        nvs_close(handle);
    }
    if (result != ESP_OK)
        ESP_LOGW(tag, "Could not save %s: %s", key(source), esp_err_to_name(result));
}
}
