#pragma once

void launch_phone(bool incoming_hint = false);
bool phone_activity_is_current();
void phone_activity_notify_ring();

void launch_s31_phone();
bool service_s31_incoming_call();
