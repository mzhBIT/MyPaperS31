#include "AccelerometerS31.h"

#include <M5Unified.h>
#include <esp_log.h>

namespace mypaper::board::s31 {
namespace {
constexpr char TAG[] = "S31_ACCEL";
constexpr uint32_t I2C_HZ = 100000;
constexpr uint8_t WHO_AM_I = 0x0f;
constexpr uint8_t CTRL_1 = 0x20, CTRL_2 = 0x21, CTRL_3 = 0x22;
constexpr uint8_t CTRL_4 = 0x23, CTRL_5 = 0x24, CTRL_6 = 0x25;
constexpr uint8_t OUT_X_L_INCREMENT = 0x28 | 0x80;
constexpr uint8_t IDLE = 0x10; // Keep the shared interrupt line idle, with XYZ disabled.

bool write_register(uint8_t address, uint8_t reg, uint8_t value)
{
    return m5::In_I2C.writeRegister8(address, reg, value, I2C_HZ);
}

int axis_mg(const uint8_t *bytes)
{
    // High resolution, +/-2 g: signed 12-bit sample in the upper bits, 1 mg/LSB.
    int value = (bytes[1] << 4) | (bytes[0] >> 4);
    return value >= 2048 ? value - 4096 : value;
}

static_assert(gravity_orientation({1000, 0, 0}) == GravityOrientation::Portrait);
static_assert(gravity_orientation({0, 1000, 0}) == GravityOrientation::Left);
static_assert(gravity_orientation({0, -1000, 0}) == GravityOrientation::Right);
static_assert(gravity_orientation({0, 0, 1000}) == GravityOrientation::Unknown);
static_assert(gravity_orientation({706, 706, 0}) == GravityOrientation::Unknown);

}  // namespace

bool Accelerometer::start()
{
    if (_address) return true;
    for (const uint8_t address : {0x19, 0x18}) {
        uint8_t id = 0;
        if (!m5::In_I2C.readRegister(address, WHO_AM_I, &id, sizeof(id), I2C_HZ) ||
            (id != 0x11 && id != 0x33 && id != 0x32 && id != 0x44)) continue;
        // Route no interrupt to GPIO2, which the board shares with its keys.
        if (write_register(address, CTRL_3, 0x00) &&
            write_register(address, CTRL_6, 0x03) && // Open drain, active low.
            write_register(address, CTRL_2, 0x00) && // Gravity stays in the output.
            write_register(address, CTRL_5, 0x00) &&
            write_register(address, CTRL_4, 0x88) && // BDU, high resolution, +/-2 g.
            write_register(address, CTRL_1, 0x57)) { // 100 Hz, XYZ enabled.
            _address = address;
            ESP_LOGI(TAG, "SC7A20H polling ready: address=0x%02x id=0x%02x", address, id);
            return true;
        }
        write_register(address, CTRL_1, IDLE);
    }
    ESP_LOGW(TAG, "SC7A20H unavailable");
    return false;
}

void Accelerometer::stop()
{
    if (!_address) return;
    if (!write_register(_address, CTRL_1, IDLE)) {
        ESP_LOGW(TAG, "SC7A20H idle write failed");
    }
    _address = 0;
}

bool Accelerometer::read(GravitySample &sample) const
{
    uint8_t bytes[6];
    if (!_address ||
        !m5::In_I2C.readRegister(_address, OUT_X_L_INCREMENT, bytes, sizeof(bytes), I2C_HZ)) return false;
    sample = {axis_mg(bytes), axis_mg(bytes + 2), axis_mg(bytes + 4)};
    return true;
}

}  // namespace mypaper::board::s31
