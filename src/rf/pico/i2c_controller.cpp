// SPDX-License-Identifier: MIT
#include "rf/pico/i2c_controller.hpp"

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/resets.h"
#include "pico/time.h"

namespace wsprrypico::rf {
std::uint64_t pico_i2c_now_ns() { return time_us_64() * 1000ULL; }

namespace {
class PicoPort final : public I2cPort {
  public:
    explicit PicoPort(i2c_inst_t* bus) : bus_(bus) {}
    std::uint64_t now_ns() const override { return pico_i2c_now_ns(); }
    bool open(hardware::I2cPair pair, std::uint64_t until) override {
        if (pair.controller != i2c_get_index(bus_) || now_ns() >= until)
            return false;
        // The ordinary SDK initializer waits indefinitely for reset completion.
        // Check RESET_DONE against the same caller deadline used for recovery.
        const auto reset = I2C_RESET_NUM(bus_);
        reset_block_num(reset);
        unreset_block_num(reset);
        while (!(resets_hw->reset_done & (1u << reset))) {
            if (now_ns() >= until) return false;
        }
        bus_->restart_on_next = false;
        auto* registers = i2c_get_hw(bus_);
        registers->enable = 0;
        registers->con = I2C_IC_CON_MASTER_MODE_BITS | I2C_IC_CON_IC_SLAVE_DISABLE_BITS |
                         I2C_IC_CON_IC_RESTART_EN_BITS | I2C_IC_CON_TX_EMPTY_CTRL_BITS;
        registers->tx_tl = 0;
        registers->rx_tl = 0;
        i2c_set_baudrate(bus_, 100'000);
        gpio_set_function(pair.sda, GPIO_FUNC_I2C);
        gpio_set_function(pair.scl, GPIO_FUNC_I2C);
        gpio_pull_up(pair.sda);
        gpio_pull_up(pair.scl);
        return now_ns() < until;
    }
    void close() override { i2c_deinit(bus_); }
    int write(unsigned address, std::span<const std::uint8_t> bytes, bool no_stop,
              std::uint64_t until) override {
        return i2c_write_blocking_until(bus_, address, bytes.data(), bytes.size(), no_stop,
                                       leg_deadline(until));
    }
    int read(unsigned address, std::span<std::uint8_t> bytes, std::uint64_t until) override {
        if (i2c_get_write_available(bus_) < bytes.size()) return PICO_ERROR_GENERIC;
        return i2c_read_blocking_until(bus_, address, bytes.data(), bytes.size(), false,
                                      leg_deadline(until));
    }
  private:
    absolute_time_t leg_deadline(std::uint64_t until) const {
        return from_us_since_boot(std::min(until, I2cController::deadline(now_ns(), 5'000'000)) / 1000);
    }
    i2c_inst_t* bus_;
};
} // namespace
I2cController& pico_i2c_controller(const hardware::I2cPair& pair) {
    static PicoPort ports[] = {PicoPort(i2c0), PicoPort(i2c1)};
    static I2cController controllers[] = {I2cController(ports[0], 0), I2cController(ports[1], 1)};
    return controllers[pair.controller];
}
} // namespace wsprrypico::rf
