#pragma once

#include <cstdint>
#include <vector>
#include "modem/ml307_sms.h"

namespace mypaper::board::s31::notifications {
struct Counts {
    uint16_t unread_sms = 0;
    uint16_t missed_calls = 0;
    bool operator==(const Counts &) const = default;
};

// Only the application task loads and saves NVS. The receive worker can
// update the counters without doing flash I/O in a modem callback.
void init();
void save_pending();
Counts counts();
void add_sms(unsigned count);
void add_missed_call();
void restore_sms_flags(std::vector<ml307_sms_message_t> &messages, bool fresh);
void read_sms(const std::vector<ml307_sms_message_t> &messages, const std::vector<size_t> &indices);
void clear_missed_calls();
}
