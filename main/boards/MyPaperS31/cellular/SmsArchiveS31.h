#pragma once

#include "modem/ml307_sms.h"
#include <functional>
#include <string_view>

namespace mypaper::board::s31::sms_archive {
esp_err_t save_then_reclaim(const ml307_sms_message_t& message, std::string_view pdu,
                            const std::function<esp_err_t()>& reclaim);
void load_newest(ml307_sms_message_t* messages, size_t capacity, size_t& count);
esp_err_t remove(uint64_t id);
}
