// SPDX-License-Identifier: MIT
#pragma once
#include "rf/i2c_controller.hpp"
#include "rf/si5351_device.hpp"

namespace wsprrypico::rf::si5351 {
struct BootResult {
    bool verified = false;
    unsigned unavailable = 0, initializing = 0;
};

// Core 0 only, before selector attachment, worker launch or job admission.
// Retry only the read-only readiness check. Never retry a failed shutdown
// write or readback here. The worker still performs its normal shutdown.
template <class Attach, class Now, class Pause>
BootResult prepare_boot(Bus& bus, Device& device, Attach attach, Now now, Pause pause) {
    BootResult result;
    const auto end = I2cController::deadline(now(), 1'000'000'000ULL);
    constexpr unsigned sys_init = 0x80;
    for (unsigned attempt = 0; attempt < 100 && now() < end; ++attempt) {
        const auto until = std::min(end, I2cController::deadline(now(), 5'000'000));
        std::uint8_t status = 0xff;
        if (!attach(until) || now() >= until || !bus.read(0, {&status, 1}, until)) {
            ++result.unavailable;
        } else if (status & sys_init) {
            ++result.initializing;
        } else {
            const auto shutdown = std::min(end, I2cController::deadline(now(), 10'000'000));
            result.verified = now() < shutdown && device.quiesce(shutdown) &&
                              device.transmit_state() == ClockOutputState::RegisterDisabled &&
                              device.reference_state() == ClockOutputState::RegisterDisabled &&
                              now() < shutdown;
            break;
        }
        const auto next = I2cController::deadline(now(), 10'000'000);
        if (next >= end) break;
        pause(next);
    }
    return result;
}
} // namespace wsprrypico::rf::si5351
