// SPDX-License-Identifier: MIT
#pragma once
#include "time/gps_calibration.hpp"

#include <array>

namespace wsprrypico::time::gps {
// One instance per boot-bound oscillator. A stopped counter breaks continuity,
// while a changed oscillator/plan also invalidates all retained estimates.
class RollingCalibration {
  public:
    enum class Source { Timer, Clk2 };
    enum class Reason { Missing, Stale, Unbound, Conflict, Eligible };
    struct Candidate {
        Calibration value{};
        std::uint64_t epoch = 0, sequence = 0;
        Reason reason = Reason::Missing;
        std::uint32_t score = UINT32_MAX;
    };
    struct Selection {
        std::array<Candidate, 5> candidates{};
        std::optional<Calibration> best;
        const RollingCalibration* owner = nullptr;
    };
    explicit RollingCalibration(Source source) : source_(source) {}
    void gap() {
        size_ = 0;
    }
    void invalidate();
    bool timer(const Observation&);
    // Raw down-counter sampled at PPS, without IRQ timestamp normalization.
    bool clk2(const Observation&, std::uint32_t down, std::uint64_t epoch, std::uint64_t plan,
              long double hz, std::uint32_t endpoint_ns);
    Selection evaluate(std::uint64_t now, std::uint64_t max_age, bool bound,
                       const std::array<std::uint32_t, 4>& drift) const;
    void commit(const Selection&);

  private:
    struct Point {
        std::uint64_t raw, utc, sequence;
        std::uint32_t down, uncertainty;
    };
    bool append(Point);
    const Source source_;
    std::array<Point, 61> history_{};
    unsigned size_ = 0, next_ = 0;
    std::uint64_t epoch_ = 0, plan_ = 0, generation_ = 0, watermark_ = 0;
    long double hz_ = 0;
    std::array<Candidate, 5> candidates_{};
};
} // namespace wsprrypico::time::gps
