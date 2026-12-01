// SPDX-License-Identifier: MIT
#include "rf/filter_selector.hpp"
namespace wsprrypico::rf {
void FilterCoverage::include(std::uint64_t nominal, std::uint64_t programmed) {
    if (!settings_.required)
        return;
    std::bitset<256> requested, realized;
    const auto include_range = [&](unsigned selection, unsigned low_hz, unsigned high_hz) {
        const auto low = std::uint64_t(low_hz) * 1'000'000'000;
        const auto high = std::uint64_t(high_hz) * 1'000'000'000;
        if (nominal >= low && nominal <= high)
            requested.set(selection);
        if (programmed > low && programmed < high)
            realized.set(selection);
    };
    if (settings_.i2c) {
        for (const auto& range : settings_.i2c->ranges) {
            if (const auto pattern = range.pattern(settings_.i2c->mode))
                include_range(*pattern, range.low_hz, range.high_hz);
        }
    } else {
        for (unsigned i = 0; i < settings_.output_count; ++i) {
            for (unsigned j = 0; j < settings_.range_count; ++j) {
                const auto& range = settings_.ranges[j];
                if (range.selector == settings_.outputs[i].id)
                    include_range(i, range.low_hz, range.high_hz);
            }
        }
    }
    candidates_ &= requested & realized;
    seen_ = true;
}
int FilterCoverage::selection() const {
    if (!settings_.required)
        return -1;
    if (!seen_ || candidates_.count() != 1)
        return -2;
    for (unsigned i = 0; i < candidates_.size(); ++i)
        if (candidates_.test(i))
            return static_cast<int>(i);
    return -2;
}
bool FilterSelector::initialize() {
    inactive_ = !settings_.i2c && (!outputs_ || outputs_->initialize_inactive());
    initialized_ = inactive_;
    return inactive_;
}
bool FilterSelector::initialize_expander(I2cController& owner, bool rf_off, bool ptt_safe,
                                         std::uint64_t until) {
    if (!uses_expander() || expander_) return false;
    expander_.emplace(*settings_.i2c, owner);
    initialized_ = expander_->initialize(rf_off, ptt_safe, until);
    return initialized_;
}
bool FilterSelector::prepare(const execution::Job& job, const Plan& plan) {
    verified_id_ = execution::selector_unknown;
    if (!initialized_ || output_active_or_unknown() || (expander_ && expander_->faulted()) ||
        job.events.size() != plan.count)
        return false;
    FilterCoverage coverage(settings_);
    for (std::size_t i = 0; i < job.events.size(); ++i)
        if (job.events[i].rf_on && job.events[i].frequency_nhz)
            coverage.include(*job.events[i].frequency_nhz,
                             realized_nhz(plan.segments[i].increment));
    const auto candidate = coverage.selection();
    if (candidate == -2)
        return false;
    selected_ = candidate;
    return true;
}
bool FilterSelector::deactivate() {
    if (settings_.i2c)
        return false;
    verified_ = false;
    inactive_ =
        outputs_ ? (initialized_ ? outputs_->inactive() : outputs_->initialize_inactive()) : true;
    initialized_ = initialized_ || inactive_;
    return inactive_;
}
bool FilterSelector::prepare_frequencies(std::span<const execution::FrequencyAdjustment> points) {
    verified_id_ = execution::selector_unknown;
    if (!initialized_ || output_active_or_unknown() || (expander_ && expander_->faulted()) || points.empty())
        return false;
    FilterCoverage coverage(settings_);
    for (const auto& point : points)
        coverage.include(point.requested_frequency_nhz, point.realized_frequency_nhz);
    const auto candidate = coverage.selection();
    if (candidate == -2)
        return false;
    selected_ = candidate;
    return true;
}
bool FilterSelector::activate() {
    if (!required())
        return true;
    if (!initialized_ || !inactive_ || !outputs_ || selected_ < 0)
        return false;
    inactive_ = false;
    verified_ = outputs_->activate(unsigned(selected_));
    verified_id_ = verified_ ? settings_.outputs[selected_].id : execution::selector_unknown;
    return verified_;
}
bool FilterSelector::verify() const {
    if (uses_expander())
        return expander_ && !expander_->faulted() &&
               (required() ? selected_ >= 0 && expander_->verify(target_byte()) : expander_->known_idle());
    return !required() ||
           (outputs_ && verified_ && selected_ >= 0 && outputs_->verify(unsigned(selected_)));
}
} // namespace wsprrypico::rf
