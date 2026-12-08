#pragma once
#include <cstdint>

namespace mypaper::board::s31::cellular_wake {
bool requested_for_standby();
bool park();
void notify_modem_alert();
// A nonzero deadline gives incoming-call queries priority while processing SRDY.
void unpark(int64_t confirmation_deadline_us = 0);
}
