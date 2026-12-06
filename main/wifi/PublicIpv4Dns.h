#pragma once

#include <atomic>
#include <string>
#include <string_view>
#include <vector>
#include <esp_err.h>

struct ifreq;

namespace wifi {

struct PublicDnsResult {
    std::vector<std::string> addresses;
    esp_err_t error = ESP_FAIL;
    int http_status = 0;
};

// The optional interface binds this lookup to the caller's network.
// Return up to two distinct IPv4 answers, excluding the address already tried.
PublicDnsResult resolve_public_ipv4(std::string_view hostname, std::string_view excluded,
                                    const std::atomic_bool *cancel, struct ifreq *interface_name = nullptr);

} // namespace wifi
