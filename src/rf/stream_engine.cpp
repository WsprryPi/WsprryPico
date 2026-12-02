#include "rf/stream_engine.hpp"

#include "rf/filter_selector.hpp"
#include "time/mapping.hpp"

#include <algorithm>
#include <limits>

namespace wsprrypico::rf {
std::uint64_t StreamEngine::filter_preparation_ns() const {
    return filters_ && filters_->required() ? filters_->preparation_ns() + 1 : 0;
}

bool StreamEngine::schedule(const execution::Job& job, std::uint64_t start_ns,
                            const execution::LocalStartConditions& conditions) {
    if (!schedules_locally() || !conditions.clock || state_ != execution::EngineState::Idle) {
        return false;
    }
    start_conditions_ = conditions;
    const auto resolution = start_resolution_ns();
    if (resolution == 0)
        return false;
    start_conditions_.start_adjustment_ns = (resolution - start_ns % resolution) % resolution;
    const auto window = execution::start_window_ns(conditions.start_utc_ns);
    const auto limit = std::numeric_limits<std::uint64_t>::max();
    const auto realized_duration =
        (plan_.total_samples * 1000 + sample_rate / 1'000'000 / 2) / (sample_rate / 1'000'000);
    const auto duration = std::max(job.total_duration_ns, realized_duration);
    if (start_ns > limit - window || conditions.start_utc_ns > limit - window ||
        start_conditions_.start_adjustment_ns >= window || duration > limit - (start_ns + window) ||
        duration > limit - (conditions.start_utc_ns + window))
        return false;
    const auto now = conditions.clock->snapshot();
    if (!time::inverse(now, conditions.start_utc_ns + window, launch_deadline_ns_))
        return false;
    std::uint64_t rounding_utc{}, future_growth{};
    if (start_ns < now.monotonic_now_ns ||
        !time::growth(start_ns - now.monotonic_now_ns, now.rate_uncertainty_ppb, future_growth) ||
        !time::elapsed_utc(start_conditions_.start_adjustment_ns + (now.rate_ppb != 0),
                           now.rate_ppb, rounding_utc, true))
        return false;
    if (now.uncertainty_ns > conditions.maximum_uncertainty_ns ||
        future_growth > conditions.maximum_uncertainty_ns - now.uncertainty_ns ||
        rounding_utc > conditions.maximum_uncertainty_ns - now.uncertainty_ns - future_growth)
        return false;
    return begin(job, start_ns + start_conditions_.start_adjustment_ns);
}

LaunchTarget StreamEngine::project_clock(void* context) {
    const auto& self = *static_cast<StreamEngine*>(context);
    const auto& conditions = self.start_conditions_;
    const auto now = conditions.clock->snapshot();
    if (!self.job_ || now.monotonic_now_ns >= self.launch_deadline_ns_ ||
        now.uncertainty_ns > conditions.maximum_uncertainty_ns ||
        !(now.state == execution::ClockState::Synchronized ||
          (now.state == execution::ClockState::Holdover && conditions.maximum_holdover_age_ns > 0 &&
           now.sync_age_ns <= conditions.maximum_holdover_age_ns))) {
        return {};
    }
    const auto duration = self.end_ns_ - self.start_ns_;
    const auto limit = std::numeric_limits<std::uint64_t>::max();
    const auto window = execution::start_window_ns(conditions.start_utc_ns);
    if (conditions.start_utc_ns > limit - window ||
        now.utc_now_ns >= conditions.start_utc_ns + window ||
        conditions.start_utc_ns > limit - duration) {
        return {};
    }
    auto target = now.monotonic_now_ns;
    if (now.utc_now_ns < conditions.start_utc_ns &&
        !time::inverse(now, conditions.start_utc_ns, target))
        return {};
    // Reproject the immutable UTC request in both directions. If refinement
    // shows that its instant has already passed, target now and take the
    // permitted late launch inside the originally admitted UTC second.
    const auto resolution = self.start_resolution_ns();
    if (!resolution)
        return {};
    const auto rounding = (resolution - target % resolution) % resolution;
    if (target > limit - rounding)
        return {};
    target += rounding;
    const auto pending =
        now.leap == execution::LeapState::InsertPending || now.leap == execution::LeapState::DeletePending;
    std::uint64_t rounding_utc{}, future_growth{}, realized_utc{};
    if (!time::project(now, target, realized_utc) ||
        realized_utc >= conditions.start_utc_ns + window ||
        !time::elapsed_utc(rounding + (now.rate_ppb != 0), now.rate_ppb, rounding_utc, true) ||
        !time::growth(target - now.monotonic_now_ns, now.rate_uncertainty_ppb, future_growth) ||
        target >= self.launch_deadline_ns_ ||
        future_growth > conditions.maximum_uncertainty_ns - now.uncertainty_ns ||
        rounding_utc > conditions.maximum_uncertainty_ns - now.uncertainty_ns - future_growth ||
        now.leap == execution::LeapState::Unknown || pending != now.leap_transition_utc_ns.has_value()) {
        return {};
    }
    std::uint64_t horizon_duration{};
    const auto horizon_latest = conditions.start_utc_ns + window - 1;
    if (!time::duration_utc_bound(duration, now, horizon_duration) ||
        horizon_latest >= now.valid_until_utc_ns ||
        horizon_duration >= now.valid_until_utc_ns - horizon_latest)
        return {};
    if (now.leap_transition_utc_ns) {
        const auto leap = *now.leap_transition_utc_ns;
        const auto low = leap > 1'000'000'000 ? leap - 1'000'000'000 : 0;
        const auto high = leap > limit - 1'000'000'000 ? limit : leap + 1'000'000'000;
        const auto latest_start =
            conditions.start_utc_ns + execution::start_window_ns(conditions.start_utc_ns) - 1;
        std::uint64_t utc_duration{};
        if (!time::duration_utc_bound(duration, now, utc_duration) ||
            !(conditions.start_utc_ns > high ||
              (latest_start <= limit - utc_duration && latest_start + utc_duration < low)))
            return {};
    }
    return {true, target};
}

bool StreamEngine::set_frequency_correction_ppb(std::int32_t ppb) {
    if (state_ != execution::EngineState::Idle || job_ || output_active() || ppb < -max_correction_ppb ||
        ppb > max_correction_ppb)
        return false;
    correction_ppb_ = ppb;
    return true;
}

std::size_t StreamEngine::preparation_memory_bytes(const execution::Job& job) const {
    const auto marks = std::count_if(job.events.begin(), job.events.end(),
                                     [](const auto& event) { return event.rf_on; });
    // Plan segments and one exactly reserved adjustment vector coexist. The
    // compact retained list may coexist with that vector as well. Fixed slack
    // covers its shared metadata, allocator bookkeeping and bounded job fields.
    return 4096 + job.events.size() * sizeof(Segment) +
           marks * (sizeof(execution::FrequencyAdjustment) + sizeof(std::uint16_t));
}

execution::PrepareResult StreamEngine::prepare(const execution::Job& job) {
    if (state_ != execution::EngineState::Idle || output_active()) {
        return {};
    }
    auto candidate = plan_job(job, correction_ppb_);
    if (!candidate) {
        return {};
    }
    if (filters_ && !filters_->prepare(job, *candidate)) {
        failure_ = "filter_coverage_required";
        return {};
    }
    execution::PrepareResult result{true, {}};
    const auto adjustments = std::count_if(
        candidate->segments.begin(), candidate->segments.end(), [&](const auto& segment) {
            const auto index = &segment - candidate->segments.data();
            return segment.increment &&
                   realized_nhz(segment.increment) != *job.events[index].frequency_nhz;
        });
    result.adjustments.reserve(adjustments);
    for (std::size_t i = 0; i < candidate->count; ++i) {
        if (candidate->segments[i].increment != 0) {
            const auto realized = realized_nhz(candidate->segments[i].increment);
            if (realized != *job.events[i].frequency_nhz) {
                result.adjustments.push_back({i, *job.events[i].frequency_nhz, realized});
            }
        }
    }
    failure_ = "";
    job_ = execution::job_digest(job);
    plan_ = std::move(*candidate);
    result.correction = {correction_ppb_, 0, execution::CorrectionBackend::Direct};
    waveform_.reset(plan_);
    valid_[0] = waveform_.render(buffers_[0]);
    valid_[1] = waveform_.render(buffers_[1]);
    return result;
}

bool StreamEngine::submit_next(std::size_t slot) {
    if (valid_[slot] == 0) {
        return true;
    }
    const auto words = static_cast<std::size_t>((valid_[slot] + 31) / 32);
    if (!sink_.submit(epoch_, submitted_, std::span(buffers_[slot]).first(words), valid_[slot])) {
        const auto reason = sink_.diagnostic();
        failure_ = reason.empty() ? "sink_rejected" : reason.data();
        return false;
    }
    ++submitted_;
    return true;
}

bool StreamEngine::begin(const execution::Job& job, std::uint64_t start_monotonic_ns) {
    // Compare lifecycle progress with the same realized sample timeline used
    // by the sink, including nearest-sample RF boundaries and low tail padding.
    const auto realized_duration_ns =
        (plan_.total_samples * 1000 + sample_rate / 1'000'000 / 2) / (sample_rate / 1'000'000);
    if (state_ != execution::EngineState::Idle || !job_ || *job_ != execution::job_digest(job) ||
        epoch_ == std::numeric_limits<std::uint64_t>::max() ||
        start_monotonic_ns > std::numeric_limits<std::uint64_t>::max() -
                                 std::max(job.total_duration_ns, realized_duration_ns) -
                                 amplifier_tail_ns() - maximum_completion_acknowledgement_ns) {
        return false;
    }
    if (!sink_.stop(start_monotonic_ns) || output_active()) {
        state_ = execution::EngineState::Failed;
        filter_observation_ = -2;
        return false;
    }
    ++epoch_;
    submitted_ = completed_ = consumed_ = 0;
    start_ns_ = start_monotonic_ns;
    end_ns_ = start_ns_ + realized_duration_ns;
    last_poll_ns_ = 0;
    launch_ns_.reset();
    if (!submit_next(0) || !submit_next(1) ||
        !sink_.arm(epoch_, start_ns_, plan_.total_samples,
                   start_conditions_.clock ? LaunchGuard{project_clock, this, launch_deadline_ns_, start_conditions_.cleanup_timeout_ns}
                                           : LaunchGuard{})) {
        (void)fail(start_ns_, failure_);
        return false;
    }
    state_ = execution::EngineState::Armed;
    return true;
}

execution::EngineReport StreamEngine::fail(std::uint64_t now_ns, const char* reason) {
    failure_ = reason;
    state_ = execution::EngineState::Failed;
    // Even when stop fails, never recycle buffers or restart without successful disable.
    const auto until = filters_ && filters_->uses_expander()
                           ? I2cController::deadline(now_ns, start_conditions_.cleanup_timeout_ns)
                           : now_ns;
    filter_observation_ = sink_.stop(until) ? -1 : -2;
    return {state_, output_active()};
}

execution::EngineReport StreamEngine::poll(std::uint64_t now_ns) {
    auto result = poll_impl(now_ns);
    result.filter_selector = filter_observation_;
    result.expander = expander_observation_;
    if (result.state == execution::EngineState::Complete)
        result.frame_selector = filters_ ? filters_->frame_selector() : execution::selector_unused;
    observed_ = result;
    return result;
}
execution::EngineReport StreamEngine::observe(std::uint64_t) {
    if (state_ == execution::EngineState::Idle || state_ == execution::EngineState::Failed) {
        execution::EngineReport result{state_, output_active()};
        result.filter_selector = filters_ ? filters_->observation() : -1;
        if (filters_ && filters_->expander()) result.expander = filters_->expander()->observation();
        return result;
    }
    return observed_;
}
execution::EngineReport StreamEngine::poll_impl(std::uint64_t now_ns) {
    if (state_ != execution::EngineState::Armed && state_ != execution::EngineState::Running) {
        if (filters_ && filters_->expander()) expander_observation_ = filters_->expander()->observation();
        return {state_, output_active()};
    }
    const auto report = sink_.poll(now_ns);
    expander_observation_ = report.expander;
    filter_observation_ = report.filter_selector;
    if (report.observed_monotonic_ns) {
        if (*report.observed_monotonic_ns < now_ns) {
            return fail(now_ns, "invalid_progress");
        }
        now_ns = *report.observed_monotonic_ns;
    }
    if (report.launch_monotonic_ns) {
        if ((launch_ns_ && launch_ns_ != report.launch_monotonic_ns) ||
            *report.launch_monotonic_ns > now_ns ||
            (!launch_ns_ && start_conditions_.clock &&
             *report.launch_monotonic_ns >= launch_deadline_ns_))
            return fail(now_ns, "invalid_launch_observation");
        if (!launch_ns_) {
            const auto duration = end_ns_ - start_ns_;
            if (*report.launch_monotonic_ns > std::numeric_limits<std::uint64_t>::max() - duration)
                return fail(now_ns, "launch_end_overflow");
            launch_ns_ = report.launch_monotonic_ns;
            start_ns_ = *launch_ns_;
            end_ns_ = start_ns_ + duration;
        }
    }
    // Do not compare a locked pre-launch snapshot against post-unlock IRQ state.
    const bool active =
        report.observed_output_active ? *report.observed_output_active : output_active();
    if (now_ns < last_poll_ns_ || report.epoch != epoch_ || report.completed_blocks < completed_ ||
        report.completed_blocks > submitted_ || report.consumed_samples < consumed_ ||
        report.consumed_samples > plan_.total_samples ||
        report.consumed_samples <
            std::min(report.completed_blocks * block_samples, plan_.total_samples) ||
        report.consumed_samples >
            std::min((report.completed_blocks + 1) * block_samples, plan_.total_samples)) {
        return fail(now_ns, "progress_counters");
    }
    // An alarm may be serviced late within the accepted second. A finite
    // waveform's duration is measured only once its launch is observed.
    if (report.state == execution::EngineState::Armed && start_conditions_.clock &&
        report.consumed_samples == 0 && report.completed_blocks == 0 &&
        (!active || report.chain_phase == execution::ChainPhase::Lead ||
         report.chain_phase == execution::ChainPhase::Selecting)) {
        last_poll_ns_ = now_ns;
        if (now_ns < launch_deadline_ns_)
            return {execution::EngineState::Armed, active, {}, report.chain_phase};
        if (!sink_.stop(now_ns) || output_active())
            return fail(now_ns, "missed_disable_failed");
        state_ = execution::EngineState::Missed;
        return {state_, false};
    }
    const auto expected_completed =
        report.consumed_samples / block_samples + (report.consumed_samples == plan_.total_samples &&
                                                   plan_.total_samples % block_samples != 0);
    const auto elapsed = now_ns > start_ns_ ? std::min(now_ns - start_ns_, end_ns_ - start_ns_) : 0;
    const auto expected_samples =
        now_ns >= end_ns_ ? plan_.total_samples : (elapsed * (sample_rate / 1000000) + 500) / 1000;
    if (report.completed_blocks != expected_completed ||
        report.consumed_samples > expected_samples) {
        return fail(now_ns, "progress_time");
    }
    last_poll_ns_ = now_ns;
    if (report.state == execution::EngineState::Missed) {
        if (report.consumed_samples != 0 || active) {
            return fail(now_ns);
        }
        const auto reason = sink_.diagnostic();
        failure_ = reason.empty() ? "missed_launch" : reason.data();
        state_ = execution::EngineState::Missed;
        return {state_, false, launch_ns_};
    }
    if (report.state == execution::EngineState::Complete) {
        if (now_ns < end_ns_ || report.consumed_samples != plan_.total_samples ||
            report.completed_blocks != submitted_ || waveform_.position() != plan_.total_samples ||
            active) {
            return fail(now_ns, "invalid_completion");
        }
        state_ = execution::EngineState::Complete;
        return {state_, false, launch_ns_};
    }
    if (report.chain_phase == execution::ChainPhase::Cleanup && launch_ns_ && now_ns >= end_ns_ &&
        report.state == execution::EngineState::Running && report.tail_deadline_monotonic_ns &&
        *report.tail_deadline_monotonic_ns > now_ns && report.consumed_samples == plan_.total_samples &&
        report.completed_blocks == submitted_ && waveform_.position() == plan_.total_samples) {
        return {execution::EngineState::Running, active, launch_ns_, report.chain_phase,
                report.tail_deadline_monotonic_ns};
    }
    if (report.chain_phase == execution::ChainPhase::Tail && report.state == execution::EngineState::Running &&
        launch_ns_ && now_ns >= end_ns_ && report.tail_deadline_monotonic_ns &&
        *report.tail_deadline_monotonic_ns > now_ns &&
        *report.tail_deadline_monotonic_ns - now_ns <= amplifier_tail_ns() &&
        report.consumed_samples == plan_.total_samples && report.completed_blocks == submitted_ &&
        waveform_.position() == plan_.total_samples && active) {
        state_ = execution::EngineState::Running;
        completed_ = report.completed_blocks;
        consumed_ = report.consumed_samples;
        return {state_, true, launch_ns_, execution::ChainPhase::Tail, report.tail_deadline_monotonic_ns};
    }
    // Final data and zero-tail IRQ acknowledgements can both lag the hardware.
    // Allow only the final submitted block to be unacknowledged, for at most
    // 100 us after the nominal end. This does not generate extra RF samples.
    const bool awaiting_tail =
        report.state == execution::EngineState::Running && waveform_.position() == plan_.total_samples &&
        submitted_ == (plan_.total_samples + block_samples - 1) / block_samples &&
        report.consumed_samples >= (submitted_ - 1) * block_samples && now_ns >= end_ns_ &&
        now_ns - end_ns_ <= maximum_completion_acknowledgement_ns;
    if ((now_ns < start_ns_ &&
         (report.state != execution::EngineState::Armed || report.consumed_samples != 0 || active)) ||
        (now_ns >= start_ns_ && report.state != execution::EngineState::Running) ||
        (now_ns >= end_ns_ && !awaiting_tail) || report.completed_blocks == submitted_) {
        return fail(now_ns, now_ns >= end_ns_ ? "completion_deadline" : "sink_state");
    }
    for (auto sequence = completed_; sequence < report.completed_blocks; ++sequence) {
        const auto slot = static_cast<std::size_t>(sequence % 2);
        valid_[slot] = waveform_.render(buffers_[slot]);
        if (!submit_next(slot)) {
            return fail(now_ns, failure_);
        }
    }
    completed_ = report.completed_blocks;
    consumed_ = report.consumed_samples;
    state_ = report.state;
    return {state_, active, launch_ns_, report.chain_phase};
}

bool StreamEngine::disable(std::uint64_t deadline_monotonic_ns) {
    if (!sink_.stop(deadline_monotonic_ns) || output_active()) {
        state_ = execution::EngineState::Failed;
        filter_observation_ = -2;
        return false;
    }
    state_ = execution::EngineState::Idle;
    filter_observation_ = -1;
    job_.reset();
    plan_ = {};
    start_conditions_ = {};
    valid_ = {};
    return true;
}

} // namespace wsprrypico::rf
