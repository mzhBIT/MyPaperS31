#pragma once

namespace mypaper::board::s31::vibration {
bool set_countdown(bool on);
void set_incoming_call(bool enabled);
void alert_sms();
bool sms_alert_active();
}
