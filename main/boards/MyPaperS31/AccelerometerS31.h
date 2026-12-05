#pragma once

#include <cstdint>

namespace mypaper::board::s31 {

struct GravitySample {
    int x = 0;
    int y = 0;
    int z = 0;
};

// Polling SC7A20H on the board I2C bus. The shared key interrupt stays disabled.
class Accelerometer {
public:
    bool start();
    void stop();
    bool read(GravitySample &sample) const;

private:
    uint8_t _address = 0;
};

enum class GravityOrientation : int8_t { Unknown = -1, Portrait = 0, Left = 1, Right = 3 };

constexpr GravityOrientation gravity_orientation(const GravitySample &sample)
{
    const auto magnitude = [](int v) { return v < 0 ? -v : v; };
    const int x = magnitude(sample.x);
    const int y = magnitude(sample.y);
    const int z = magnitude(sample.z);
    // Reject near-flat or diagonal positions and brief external acceleration.
    const int gravity_squared = x * x + y * y + z * z;
    if (gravity_squared < 750 * 750 || gravity_squared > 1250 * 1250 ||
        z >= (x > y ? x : y)) return GravityOrientation::Unknown;
    // The reference board maps X to portrait and positive Y to left landscape.
    if (y >= 550 && y >= x + 150)
        return sample.y > 0 ? GravityOrientation::Left : GravityOrientation::Right;
    if (x >= 550 && x >= y + 150) return GravityOrientation::Portrait;
    return GravityOrientation::Unknown;
}

}  // namespace mypaper::board::s31
