#pragma once

#include <cstdint>

namespace countdown {

enum class State { Ready, Running, Paused, Finished };
enum class Field { Hours, Minutes, Seconds };

struct Snapshot {
    State state;
    int seconds;
    bool alerting;
};

Snapshot snapshot();
bool toggle();
void reset();
void adjust(Field field, int steps);
void silence();

// Absolute esp_timer time, or zero when the countdown needs no wakeup.
int64_t wake_deadline_us();
bool alert_active();

}  // namespace countdown
