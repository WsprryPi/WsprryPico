// SPDX-License-Identifier: MIT
#pragma once
#include "rf/si5351_plan.hpp"

namespace wsprrypico::rf::si5351 {
class Bus {
  public:
    virtual ~Bus() = default;
    virtual void set_quiescing(bool) {}
    virtual std::uint64_t generation() const { return 0; }
    virtual bool faulted() const { return false; }
    virtual bool reopen_for_cleanup(std::uint64_t) { return false; }
    // Absolute raw-monotonic deadline applies to the complete transaction,
    // including repeated start/readback, not separately to every byte.
    virtual bool read(std::uint8_t reg, std::span<std::uint8_t>, std::uint64_t deadline_ns) = 0;
    virtual bool write(std::uint8_t reg, std::span<const std::uint8_t>,
                       std::uint64_t deadline_ns) = 0;
};
enum class ClockOutputState { Unknown, RegisterDisabled, RegisterEnabled };
// One execution owner. No method may run concurrently with symbol changes.
// These observations establish register control only, never physical RF state.
class Device {
  public:
    explicit Device(Bus& bus) : bus_(bus) {}
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    bool quiesce(std::uint64_t deadline_ns);
    bool bus_faulted() const { return bus_.faulted(); }
    bool reopen_for_cleanup(std::uint64_t until) { return bus_.reopen_for_cleanup(until); }
    bool configure(const Configuration&, const Plan&, std::uint64_t deadline_ns);
    // PIO feedback also initializes powered-down CLK0 to reduce idle coupling.
    // A real transmit plan is still required before the driver can be enabled.
    bool configure_reference(const Configuration&, const ReferencePlan&, std::uint64_t deadline_ns);
    bool locked(std::uint64_t deadline_ns);
    bool reference_locked() const {
        return generation_ == bus_.generation() && reference_locked_;
    }
    bool transmit_tone(const Tone&, std::uint64_t deadline_ns);
    bool prime_transmit(std::uint64_t deadline_ns);
    // One bounded mask write. A successful ACK remains Unknown until verified;
    // it never establishes physical RF inactivity or terminal job success.
    bool request_transmit_enabled(bool, std::uint64_t deadline_ns);
    bool verify_transmit(std::uint64_t deadline_ns);
    bool transmit_configured() const {
        return generation_ == bus_.generation() && transmit_configured_;
    }
    // Fresh complete control/mask readback while RF is disabled. The nominal
    // drive is evidence of register programming, never measured current/RF.
    std::optional<unsigned> verify_transmit_drive(std::uint64_t deadline_ns);
    bool transmit_enabled(bool, std::uint64_t deadline_ns);
    bool reference_enabled(bool, std::uint64_t deadline_ns);
    ClockOutputState transmit_state() const {
        return generation_ == bus_.generation() ? states_[static_cast<unsigned>(transmit_)] : ClockOutputState::Unknown;
    }
    ClockOutputState reference_state() const {
        if (generation_ != bus_.generation()) return ClockOutputState::Unknown;
        return loopback_                      ? states_[static_cast<unsigned>(*loopback_)]
               : unassigned_outputs_disabled_ ? ClockOutputState::RegisterDisabled
                                              : ClockOutputState::Unknown;
    }
    bool configured() const {
        return generation_ == bus_.generation() && configured_;
    }

  private:
    bool checked_write(std::uint8_t, std::span<const std::uint8_t>, std::uint64_t);
    bool masked_write(std::uint8_t reg, std::uint8_t mask, std::uint8_t bits, std::uint64_t);
    bool enabled(Output, bool, std::uint64_t);
    void fault();
    Bus& bus_;
    std::uint64_t generation_ = 0;
    std::array<ClockOutputState, 3> states_{ClockOutputState::Unknown, ClockOutputState::Unknown,
                                            ClockOutputState::Unknown};
    Output transmit_ = Output::Clk0;
    std::optional<Output> loopback_;
    std::optional<Configuration> configuration_;
    std::optional<Divider> transmit_pll_, transmit_multisynth_;
    bool configured_ = false;
    bool unassigned_outputs_disabled_ = false;
    bool transmit_locked_ = false, reference_locked_ = false;
    bool transmit_configured_ = false, transmit_primed_ = false;
    enum class Pending { None, Enable, Disable };
    Pending pending_ = Pending::None;
    std::optional<std::uint8_t> enable_mask_, transmit_control_;
};
} // namespace wsprrypico::rf::si5351
