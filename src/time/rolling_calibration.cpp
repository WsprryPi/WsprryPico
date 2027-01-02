// SPDX-License-Identifier: MIT
#include "time/rolling_calibration.hpp"

#include "rf/calibration.hpp"

#include <algorithm>
#include <cmath>

namespace wsprrypico::time::gps {
namespace {
constexpr std::array<unsigned, 4> spans{5, 10, 30, 60};
}
void RollingCalibration::invalidate() {
    gap();
    candidates_ = {};
}
bool RollingCalibration::timer(const Observation& o) {
    if (source_ != Source::Timer || !o.uncertainty_ns || o.uncertainty_ns > 200'000'000) {
        gap();
        return false;
    }
    hz_ = second;
    return append({o.raw_ns, o.utc_ns, o.sequence, 0, std::uint32_t(o.uncertainty_ns)});
}
bool RollingCalibration::clk2(const Observation& o, std::uint32_t down, std::uint64_t epoch,
                              std::uint64_t plan, long double hz, std::uint32_t endpoint_ns) {
    if (source_ != Source::Clk2 || !epoch || !plan || !endpoint_ns || endpoint_ns > 200'000'000 ||
        !std::isfinite(hz) || std::abs(hz - 10'000'000.L) > 0.001L) {
        invalidate();
        return false;
    }
    if (plan != plan_ || hz != hz_)
        invalidate();
    if (epoch_ != epoch)
        gap();
    epoch_ = epoch;
    plan_ = plan;
    hz_ = hz;
    return append({o.raw_ns, o.utc_ns, o.sequence, down, endpoint_ns});
}
bool RollingCalibration::append(Point p) {
    if (!p.raw || !p.utc || p.sequence <= watermark_) {
        gap();
        return false;
    }
    watermark_ = p.sequence;
    const bool counter = source_ == Source::Clk2;
    const auto& prev = history_[(next_ + 60) % 61];
    if (size_ &&
        (p.sequence != prev.sequence + 1 || p.utc <= prev.utc || p.utc - prev.utc != second ||
         p.raw <= prev.raw || p.raw - prev.raw < second - 1'000'000 ||
         p.raw - prev.raw > second + 1'000'000 ||
         (counter && std::abs(static_cast<long double>(prev.down - p.down) - hz_) > hz_ * 0.001L)))
        gap();
    history_[next_] = p;
    next_ = (next_ + 1) % 61;
    size_ = std::min(61U, size_ + 1);
    for (unsigned i = counter ? 0 : 1; i < spans.size(); ++i) {
        const auto n = spans[i];
        if (size_ <= n)
            continue;
        const auto& start = history_[(next_ + 60 - n) % 61];
        const auto actual = counter ? std::uint64_t(start.down - p.down) : p.raw - start.raw;
        const auto expected = hz_ * n;
        const auto error = (actual - expected) * 1e9L / expected;
        // Differential count quantization is bounded by one clock cycle.
        const auto bound = (static_cast<long double>(start.uncertainty) + p.uncertainty) / n +
                           (counter ? 1e9L / expected : 0.L);
        if (std::abs(error) > rf::correction_limit_ppb || bound > 100'000)
            continue;
        candidates_[i] = {{std::int32_t(std::llround(error)), std::uint32_t(std::ceil(bound)) + 1,
                           p.raw, n * second, ++generation_, counter},
                          epoch_,
                          p.sequence};
    }
    return true;
}
RollingCalibration::Selection
RollingCalibration::evaluate(std::uint64_t now, std::uint64_t age, bool bound,
                             const std::array<std::uint32_t, 4>& drift) const {
    Selection result{candidates_, {}, this};
    std::int64_t low = INT64_MIN, high = INT64_MAX;
    std::uint32_t score = UINT32_MAX;
    for (auto& c : result.candidates) {
        auto& v = c.value;
        if (!v.generation)
            continue;
        if (!bound) {
            c.reason = Reason::Unbound;
            continue;
        }
        const auto index =
            std::find(spans.begin(), spans.end(), v.span_ns / second) - spans.begin();
        const auto cost = std::uint64_t(v.uncertainty_at(now)) + drift[index];
        if (!v.fresh(now, age) || cost > 100'001) {
            c.reason = Reason::Stale;
            continue;
        }
        c.reason = Reason::Eligible;
        c.score = std::uint32_t(cost);
        const auto error = std::int64_t(v.oscillator_error_ppb);
        low = std::max(low, error - c.score);
        high = std::min(high, error + c.score);
        const auto& best = result.best;
        if (!best || c.score < score ||
            (c.score == score &&
             (v.observed_raw_ns > best->observed_raw_ns ||
              (v.observed_raw_ns == best->observed_raw_ns && v.span_ns > best->span_ns)))) {
            score = c.score;
            result.best = v;
        }
    }
    if (low > high) {
        result.best.reset();
        for (auto& c : result.candidates)
            if (c.reason == Reason::Eligible)
                c.reason = Reason::Conflict;
    }
    return result;
}
void RollingCalibration::commit(const Selection& selection) {
    if (selection.owner != this || !selection.best)
        return;
    for (const auto& c : candidates_)
        if (c.value.generation == selection.best->generation && c.value.generation) {
            candidates_.back() = c;
            return;
        }
}
} // namespace wsprrypico::time::gps
