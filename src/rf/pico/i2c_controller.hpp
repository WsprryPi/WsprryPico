// SPDX-License-Identifier: MIT
#pragma once
#include "rf/i2c_controller.hpp"

namespace wsprrypico::rf {
// The caller validates the complete immutable allocation before selecting a bus.
I2cController& pico_i2c_controller(const hardware::I2cPair&);
std::uint64_t pico_i2c_now_ns();
} // namespace wsprrypico::rf
