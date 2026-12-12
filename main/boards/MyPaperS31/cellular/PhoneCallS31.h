#pragma once
#include <esp_err.h>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

class UartEthModem;

namespace mypaper::board::s31::phone {
inline constexpr size_t max_number = 32;
enum class Phase { Idle, Preparing, Dialing, Ringing, Incoming, Answering, Active, Ending };
enum class Result {
    None, Ended, NeedCellular, NeedExternalSim, NotReady, AudioFailed,
    DialFailed, Busy, NoVolte, NetworkLost, HangupFailed
};

struct Snapshot {
    Phase phase = Phase::Idle;
    Result result = Result::None;
    int64_t connected_us = 0;
    uint32_t revision = 0;
    uint32_t tone_revision = 0;
    char last_tone = 0;
    bool tone_sent = false;
    bool incoming = false;
    char caller[max_number + 1] = {};
    bool missed = false;
};
struct Record {
    char number[max_number + 1] = {};
    int64_t timestamp = 0;
    uint32_t duration = 0;
    bool incoming = false;
    bool answered = false;
};

bool valid_number(std::string_view number);
Result dial(std::string_view number);
void hangup();
esp_err_t queue_tone(char digit);
int call_volume(); // Percentage, or -1 when media volume applies.
esp_err_t set_call_volume(int percent);
Snapshot snapshot();
bool busy();
bool answer();
void request_incoming_check();
bool incoming_check_pending();
bool observe_incoming_urc(std::string_view response);
std::vector<Record> history();
// Only the cellular worker may use the modem to service a call transaction.
// A nonzero timeout forces an immediate idle CLCC query after SRDY.
void service(UartEthModem *modem, bool cellular_enabled, uint32_t incoming_timeout_ms = 0);
}
