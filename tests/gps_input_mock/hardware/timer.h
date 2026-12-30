// SPDX-License-Identifier: MIT
#pragma once
#include "sdk.hpp"

namespace gps_mock {
struct TimerWord {
    unsigned shift;
    operator std::uint32_t() const {
        return std::uint32_t(us >> shift);
    }
};
struct Timer {
    TimerWord timerawh{32}, timerawl{0};
};
inline Timer timer;
} // namespace gps_mock
#define PICO_DEFAULT_TIMER_INSTANCE() (&gps_mock::timer)
