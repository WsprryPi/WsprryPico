// SPDX-License-Identifier: MIT
#pragma once
#include "clk2_pps.pio.h"
#include "hardware/clocks.h"
#include "rf/feedback_handoff.hpp"
#include "time/rolling_calibration.hpp"

namespace wsprrypico::rf {
// Core 0 only. An RF-owner epoch change retires any in-flight FIFO read.
// No mux, pad or PPS IRQ changes. Never drain an unbounded queue.
class Clk2Observer {
  public:
    time::gps::RollingCalibration estimates{time::gps::RollingCalibration::Source::Clk2};
    FeedbackHandoff::Progress progress(std::uint64_t now) const {
        if (!epoch_ || (!pio_ && !ordinal_))
            return {};
        const auto active = ordinal_;
        if (active >= 6)
            return {last_, true, labelled_ == active};
        // Until phase is known allow a full second to the first edge.
        const auto base = active ? last_ : now;
        return {base + (6 - active) * 1'001'000'000ULL, false, false};
    }
    void stop(bool retain = false) {
        if (pio_) {
            pio_sm_set_enabled(pio_, sm_, false);
            pio_remove_program_and_unclaim_sm(&clk2_pps_program, pio_, sm_, offset_);
            pio_ = nullptr;
        }
        if (!retain) {
            count_ = 0;
            ordinal_ = expected_ = labelled_ = 0;
            estimates.gap();
        }
    }
    void poll(std::uint32_t epoch, unsigned pin, std::uint64_t now, bool acknowledged) {
        if (!epoch && acknowledged && epoch_ && ordinal_ >= 6) {
            stop(true);
            return;
        }
        // An idle feedback epoch can last indefinitely. Retry a failed claim
        // or stopped sampler without requiring CLK2 to cycle. A new RF epoch
        // starts immediately, even during the retry delay.
        if (epoch != epoch_ || (epoch && !pio_ && now >= retry_after_)) {
            stop();
            epoch_ = epoch;
            retry_after_ = now + 250'000'000ULL;
            if (!epoch || clock_get_hz(clk_sys) != 138'000'000 ||
                !pio_claim_free_sm_and_add_program(&clk2_pps_program, &pio_, &sm_, &offset_))
                return;
            if (pio_get_gpio_base(pio_) != 0 ||
                (pio_->input_sync_bypass & ((1u << 7) | (1u << pin)))) {
                stop();
                return;
            }
            auto config = clk2_pps_program_get_default_config(offset_);
            sm_config_set_in_pins(&config, 7);
            sm_config_set_jmp_pin(&config, pin);
            sm_config_set_fifo_join(&config, PIO_FIFO_JOIN_RX);
            if (pio_sm_init(pio_, sm_, offset_, &config) != PICO_OK) {
                stop();
                return;
            }
            pio_sm_exec(pio_, sm_, pio_encode_mov_not(pio_x, pio_null));
            pio_sm_set_enabled(pio_, sm_, true);
            last_ = previous_ = now;
            ordinal_ = 0;
        }
        if (!pio_)
            return;
        const auto stall = 1u << (PIO_FDEBUG_RXSTALL_LSB + sm_);
        if (now < previous_ || (now > last_ && now - last_ > 2 * time::gps::second) ||
            clock_get_hz(clk_sys) != 138'000'000 || (pio_->fdebug & stall) ||
            pio_sm_is_rx_fifo_full(pio_, sm_)) {
            stop();
            return;
        }
        for (unsigned i = 0; i < 8 && !pio_sm_is_rx_fifo_empty(pio_, sm_); ++i) {
            const auto value = pio_sm_get(pio_, sm_);
            const auto end = time_us_64() * 1000ULL + 1000;
            if (count_ == events_.size() || end - previous_ > 100'000'000 ||
                (pio_->fdebug & stall)) {
                stop();
                return;
            }
            last_ = end;
            events_[count_++] = {previous_, end, value, ordinal_++};
        }
        previous_ = now;
    }
    void observe(const time::gps::Observation& o, std::uint32_t epoch, long double hz,
                 std::uint32_t uncertainty, bool acknowledged) {
        if ((!acknowledged && (!pio_ || epoch != epoch_)) || !o.capture_raw_ns) {
            estimates.gap();
            return;
        }
        unsigned matches = 0;
        Event selected{};
        unsigned keep = 0;
        for (unsigned i = 0; i < count_; ++i) {
            const auto e = events_[i];
            if (e.end + o.uncertainty_ns < o.capture_raw_ns)
                continue;
            if (e.begin > o.capture_raw_ns + o.uncertainty_ns) {
                events_[keep++] = e;
                continue;
            }
            ++matches;
            selected = e;
        }
        count_ = keep;
        if (matches != 1) {
            estimates.gap();
            return;
        }
        if (selected.ordinal != expected_)
            estimates.gap();
        expected_ = selected.ordinal + 1;
        if (estimates.clk2(o, selected.down, epoch_, 1, hz, uncertainty))
            labelled_ = expected_;
    }

  private:
    struct Event {
        std::uint64_t begin, end;
        std::uint32_t down, ordinal;
    };
    std::array<Event, 5> events_{};
    PIO pio_ = nullptr;
    unsigned sm_ = 0, offset_ = 0, count_ = 0;
    std::uint32_t epoch_ = 0, ordinal_ = 0, expected_ = 0, labelled_ = 0;
    std::uint64_t previous_ = 0, last_ = 0, retry_after_ = 0;
};
} // namespace wsprrypico::rf
