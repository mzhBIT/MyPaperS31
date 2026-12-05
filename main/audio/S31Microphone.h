#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <esp_err.h>

namespace s31_microphone {

constexpr unsigned sample_rate = 16000;
constexpr size_t max_samples = 20 * sample_rate;

struct CaptureControl {
    std::atomic_bool ready{false};
    std::atomic_bool start{false};
    std::atomic_bool release{false};
    std::atomic_bool cancel{false};
};

// Call on an internal-RAM worker stack. Mono PCM remains in the caller's
// buffer, and the microphone hardware is released before returning.
esp_err_t capture(CaptureControl &control, int16_t *pcm, size_t capacity, size_t *samples);

}  // namespace s31_microphone
