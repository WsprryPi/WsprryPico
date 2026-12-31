// SPDX-License-Identifier: MIT
#include "rf/pico/si5351_bus.hpp"

#include <algorithm>

namespace wsprrypico::rf::si5351 {
bool PicoBus::open(const hardware::PinPlan& pins, const hardware::Si5351Settings& settings,
                   const hardware::FilterSettings& filters) {
    if (is_open() || !hardware::validate_si5351(pins, settings, 0, filters).valid())
        return false;
    const auto index = *pins.i2c_pair;
    owner_ = &pico_i2c_controller(hardware::i2c_pairs[index]);
    const auto until = I2cController::deadline(pico_i2c_now_ns(), 5'000'000);
    if (owner_->fault()) {
        // Clock-only installations retain their explicit shutdown repair path.
        // The selector lifecycle owns recovery when it participates in a job.
        if (filters.i2c || !owner_->repair_clock_only(until))
            return false;
    }
    return owner_->attach(I2cController::Client::Clock, index, settings.address, until);
}
bool PicoBus::attach_at_boot(unsigned pair, unsigned address, std::uint64_t until) {
    if (pair >= hardware::i2c_pairs.size())
        return false;
    owner_ = &pico_i2c_controller(hardware::i2c_pairs[pair]);
    if (owner_->fault() && !owner_->repair_clock_only(until))
        return false;
    return owner_->attach(I2cController::Client::Clock, pair, address, until);
}
bool PicoBus::read(std::uint8_t reg, std::span<std::uint8_t> bytes, std::uint64_t deadline) {
    return owner_ && !bytes.empty() && bytes.size() <= 8 &&
           owner_->clock_transfer({&reg, 1}, bytes, deadline, quiescing_);
}
bool PicoBus::write(std::uint8_t reg, std::span<const std::uint8_t> bytes, std::uint64_t deadline) {
    if (!owner_ || bytes.empty() || bytes.size() > 8)
        return false;
    std::array<std::uint8_t, 9> payload{reg};
    std::copy(bytes.begin(), bytes.end(), payload.begin() + 1);
    return owner_->clock_transfer(std::span(payload).first(bytes.size() + 1), {}, deadline, quiescing_);
}
} // namespace wsprrypico::rf::si5351
