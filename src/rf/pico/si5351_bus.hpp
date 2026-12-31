// SPDX-License-Identifier: MIT
#pragma once
#include "rf/pico/i2c_controller.hpp"
#include "hardware/si5351_settings.hpp"
#include "rf/si5351_device.hpp"

namespace wsprrypico::rf::si5351 {
// RF-worker-owned adapter. Construction never accesses pins or the bus.
class PicoBus final : public Bus {
  public:
    PicoBus() = default;
    PicoBus(const PicoBus&) = delete;
    PicoBus& operator=(const PicoBus&) = delete;
    bool open(const hardware::PinPlan&, const hardware::Si5351Settings&,
              const hardware::FilterSettings& filters = {});
    // Only before the selector attaches. No runtime fault recovery here.
    bool attach_at_boot(unsigned pair, unsigned address, std::uint64_t until);
    bool read(std::uint8_t, std::span<std::uint8_t>, std::uint64_t) override;
    bool write(std::uint8_t, std::span<const std::uint8_t>, std::uint64_t) override;
    void set_quiescing(bool value) override { quiescing_ = value; }
    std::uint64_t generation() const override { return owner_ ? owner_->generation() : 0; }
    bool faulted() const override { return owner_ && owner_->fault(); }
    bool reopen_for_cleanup(std::uint64_t until) override { return owner_ && owner_->reopen(until); }
    bool is_open() const {
        return owner_ && owner_->attached(I2cController::Client::Clock);
    }

  private:
    bool quiescing_ = false;
    I2cController* owner_ = nullptr;
};
} // namespace wsprrypico::rf::si5351
