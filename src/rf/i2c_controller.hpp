// SPDX-License-Identifier: MIT
#pragma once
#include "hardware/pins.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace wsprrypico::rf {
// After synchronous boot handoff only the RF worker calls this interface.
// IRQs publish requests to that worker and never acquire an I2C controller.
class I2cPort {
  public:
    virtual ~I2cPort() = default;
    virtual std::uint64_t now_ns() const = 0;
    virtual bool open(hardware::I2cPair, std::uint64_t until) = 0;
    virtual void close() = 0;
    virtual int write(unsigned address, std::span<const std::uint8_t> bytes, bool no_stop,
                      std::uint64_t until) = 0;
    virtual int read(unsigned address, std::span<std::uint8_t> bytes, std::uint64_t until) = 0;
};

class I2cController {
  public:
    enum class Client : unsigned { Clock, Selector };
    explicit I2cController(I2cPort& port, unsigned controller) : port_(port), controller_(controller) {}
    I2cController(const I2cController&) = delete;
    I2cController& operator=(const I2cController&) = delete;
    static constexpr std::uint64_t write_budget_ns = 5'000'000;
    static std::uint64_t deadline(std::uint64_t start, std::uint64_t duration) {
        return start + std::min(duration, UINT64_MAX - start);
    }
    bool attach(Client client, unsigned pair, unsigned address, std::uint64_t until) {
        const unsigned index = static_cast<unsigned>(client);
        if (busy_ || fault_ || pair >= hardware::i2c_pairs.size() ||
            hardware::i2c_pairs[pair].controller != controller_ || address < 8 || address > 119 ||
            addresses_[1 - index] == address || (pair_ && *pair_ != pair))
            return false;
        if (addresses_[index])
            return addresses_[index] == address && open_;
        if (port_.now_ns() >= until)
            return false;
        addresses_[index] = address;
        pair_ = pair;
        if (open_) return true;
        if (!port_.open(hardware::i2c_pairs[pair], until) || port_.now_ns() >= until)
            return fail();
        open_ = true;
        ++generation_;
        return true;
    }
    bool release(Client client) {
        if (busy_) return false;
        addresses_[static_cast<unsigned>(client)].reset();
        if (!addresses_[0] && !addresses_[1]) {
            if (open_) port_.close();
            open_ = false;
            pair_.reset();
            ++generation_;
        }
        return true;
    }
    bool attached(Client client) const {
        return open_ && addresses_[static_cast<unsigned>(client)].has_value();
    }
    std::uint64_t generation() const { return generation_; }
    bool fault() const { return fault_; }

    // One attempt in the latched episode. Reopening invalidates both clients'
    // previous observations. A caller must separately verify RF quiescence.
    bool reopen(std::uint64_t until) {
        if (!fault_ || reopened_ || !pair_ || busy_ || port_.now_ns() >= until) return false;
        reopened_ = true;
        if (open_) port_.close();
        open_ = port_.open(hardware::i2c_pairs[*pair_], until);
        if (!open_ || port_.now_ns() >= until) return fail();
        ++generation_;
        return true;
    }
    bool repair_clock_only(std::uint64_t until) {
        if (!fault_ || !pair_ || busy_ || addresses_[1] || !addresses_[0] || port_.now_ns() >= until)
            return false;
        const auto address = *addresses_[0], pair = *pair_;
        release(Client::Clock);
        fault_ = false;
        return attach(Client::Clock, pair, address, until);
    }
    bool selector_write(std::uint8_t physical, std::uint64_t caller_deadline, bool cleanup = false) {
        const auto until = std::min(caller_deadline, deadline(port_.now_ns(), write_budget_ns));
        return transfer(Client::Selector, {&physical, 1}, {}, until, cleanup);
    }
    bool clock_transfer(std::span<const std::uint8_t> out, std::span<std::uint8_t> in,
                        std::uint64_t until, bool quiescing = false) {
        return transfer(Client::Clock, out, in, until, quiescing);
    }
  private:
    bool fail() {
        // An open may have configured the port before missing its deadline.
        port_.close();
        open_ = false;
        fault_ = true;
        ++generation_;
        return false;
    }
    bool transfer(Client client, std::span<const std::uint8_t> out, std::span<std::uint8_t> in,
                  std::uint64_t until, bool cleanup) {
        if (busy_ || !attached(client) || (fault_ && !cleanup) || out.empty() ||
            out.size() > 9 || in.size() > 8)
            return false;
        if (port_.now_ns() >= until) return fail();
        busy_ = true;
        const auto address = *addresses_[static_cast<unsigned>(client)];
        bool ok = port_.write(address, out, !in.empty(), until) == static_cast<int>(out.size()) &&
                  port_.now_ns() < until;
        if (ok && !in.empty())
            ok = port_.read(address, in, until) == static_cast<int>(in.size()) &&
                 port_.now_ns() < until;
        busy_ = false;
        return ok || fail();
    }
    I2cPort& port_;
    unsigned controller_;
    std::optional<unsigned> pair_;
    std::array<std::optional<unsigned>, 2> addresses_{};
    std::uint32_t generation_ = 0;
    bool open_ = false, fault_ = false, busy_ = false, reopened_ = false;
};
} // namespace wsprrypico::rf
