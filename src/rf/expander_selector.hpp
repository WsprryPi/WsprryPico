// SPDX-License-Identifier: MIT
#pragma once
#include "hardware/filter_settings.hpp"
#include "rf/job_service.hpp"
#include "rf/i2c_controller.hpp"

#include <atomic>

namespace wsprrypico::rf {
using execution::SelectorStage;
using execution::ExpanderObservation;

// Single board-local worker owns bus operations. The direct sink can retain a
// command across an IRQ and reject its receipt after cancellation. The physical
// byte is computed only here, immediately before dispatch.
class ExpanderSelector {
  public:
    struct Command {
        std::uint64_t job{}, bus{};
        SelectorStage stage = SelectorStage::Unknown;
        std::uint8_t logical{};
    };
    struct Receipt {
        Command command;
        std::optional<std::uint8_t> acknowledged;
    };
    ExpanderSelector(const hardware::ExpanderSettings& settings, I2cController& controller)
        : settings_(settings), controller_(controller) {}
    bool initialize(bool rf_off, bool ptt_safe, std::uint64_t until) {
        if (!rf_off || !ptt_safe || !settings_.idle ||
            !controller_.attach(I2cController::Client::Selector, settings_.pair, settings_.address, until)) {
            invalidate();
            return false;
        }
        generation_ = controller_.generation();
        const auto command = make_command(SelectorStage::Idle, *settings_.idle);
        return accept(perform(command, until));
    }
    bool begin(std::uint64_t job) {
        if (!job || job <= job_ || !known_idle() || faulted()) return false;
        job_ = job;
        generation_ = controller_.generation();
        cancelled_ = false;
        return true;
    }
    Command make_command(SelectorStage stage, std::uint8_t logical) const {
        return {job_, generation_, stage, logical};
    }
    // Once dispatched the worker retains the command until the bus returns.
    Receipt perform(const Command& command, std::uint64_t until) {
        if (command.job != job_ || command.bus != controller_.generation() ||
            command.stage == SelectorStage::Unknown ||
            (command.stage != SelectorStage::Idle && (faulted() || cancelled_)))
            return {command, {}};
        const auto physical = settings_.physical(command.logical);
        const bool acknowledged = controller_.selector_write(physical, until, command.stage == SelectorStage::Idle);
        return {command, acknowledged ? std::optional(physical) : std::nullopt};
    }
    bool accept(const Receipt& receipt) {
        const auto& command = receipt.command;
        if (receipt.acknowledged)
            observed_.last_ack = receipt.acknowledged;
        if (!receipt.acknowledged || command.bus != controller_.generation()) {
            invalidate();
            return false;
        }
        if (command.job != job_ || (cancelled_ && command.stage != SelectorStage::Idle)) {
            forget_current();
            return false;
        }
        observed_.logical = command.logical;
        observed_.stage = command.stage;
        return true;
    }
    void cancel() { cancelled_ = true; }
    // Compare/exchange orders the launch decision with a management stop even
    // when the worker is finishing a transfer or executing its alarm handler.
    bool claim_launch() {
        bool running = false;
        return cancelled_.compare_exchange_strong(running, false);
    }
    bool verify(std::uint8_t selection) const {
        return !cancelled_ && !faulted() && observed_.stage == SelectorStage::Selected &&
               observed_.logical == selection && generation_ == controller_.generation();
    }
    bool known_idle() const {
        return observed_.stage == SelectorStage::Idle && generation_ == controller_.generation() &&
               controller_.attached(I2cController::Client::Selector);
    }
    bool faulted() const { return observed_.fault || controller_.fault(); }
    ExpanderObservation observation() const {
        auto result = observed_;
        result.fault = faulted();
        if (generation_ != controller_.generation()) {
            result.stage = SelectorStage::Unknown;
            result.logical.reset();
        }
        return result;
    }
    // The engine supplies RF/PTT proof *after* any bus reopen. A successful
    // idle command cannot restore permission to launch during this boot.
    bool cleanup(bool rf_off, bool ptt_safe, std::uint64_t now, std::uint64_t until) {
        cancel();
        if (!cleanup_deadline_)
            cleanup_deadline_ = std::min(until, I2cController::deadline(now, 100'000'000));
        else
            cleanup_deadline_ = std::min(*cleanup_deadline_, until);
        if (!rf_off || !ptt_safe || !settings_.idle) {
            invalidate();
            return false;
        }
        if (known_idle()) {
            if (!faulted()) cleanup_deadline_.reset();
            return true;
        }
        if (now >= *cleanup_deadline_) {
            invalidate();
            return false;
        }
        if (faulted() && idle_attempted_) return false;
        idle_attempted_ = true;
        generation_ = controller_.generation();
        const bool ok = accept(perform(make_command(SelectorStage::Idle, *settings_.idle),
                                       *cleanup_deadline_));
        if (ok && !faulted()) {
            cleanup_deadline_.reset();
            idle_attempted_ = false;
        }
        return ok;
    }
    bool reopen_for_cleanup(std::uint64_t now) {
        if (!faulted() || !cleanup_deadline_ || now >= *cleanup_deadline_ ||
            !controller_.reopen(*cleanup_deadline_)) return false;
        forget_current();
        generation_ = controller_.generation();
        idle_attempted_ = false;
        return true;
    }
  private:
    void forget_current() {
        observed_.stage = SelectorStage::Unknown;
        observed_.logical.reset();
    }
    void invalidate() { forget_current(); observed_.fault = true; }
    const hardware::ExpanderSettings& settings_;
    I2cController& controller_;
    ExpanderObservation observed_;
    std::optional<std::uint64_t> cleanup_deadline_;
    std::uint64_t job_{}, generation_{};
    std::atomic<bool> cancelled_{false};
    bool idle_attempted_ = false;
};
} // namespace wsprrypico::rf
