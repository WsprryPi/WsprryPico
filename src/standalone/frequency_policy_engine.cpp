#include "standalone/frequency_policy_engine.hpp"

#include "application/frequency_policy.hpp"
#include "hardware/si5351_qualification_profile.hpp"
#include "rf/calibration.hpp"
#include "runtime/json.hpp"

#include <cmath>

namespace wsprrypico::standalone {
namespace {
// Conducted finite tone at 8 mA with the ordinary profile's hardware settings.
// See engineering/development/si5351-band-support.json.
constexpr std::uint64_t qualified_test_tone_nhz = 144'490'500'000'000'000;
} // namespace

bool FrequencyPolicyEngine::qualified_test_tone_carrier(std::uint64_t requested_nhz) const {
    return boot_ordinary_si5351_ && boot_engine_ == hardware::PinPlan::Engine::I2c &&
           boot_si5351_ && boot_si5351_->synthesis.reference == rf::si5351::Reference::ExternalXa &&
           boot_si5351_->synthesis.reference_hz == hardware::si5351_support::reference_hz &&
           requested_nhz == qualified_test_tone_nhz;
}

const char* FrequencyPolicyEngine::frequency_refusal(std::uint64_t frequency,
                                                     bool qualified_test_tone) const {
    if (frequency < minimum_ || frequency > maximum_)
        return "frequency_out_of_range";
    if (qualified_test_tone)
        return nullptr;
    const auto& config = store_.config();
    const bool unqualified = config && config->allow_unqualified_frequency;
    const bool non_amateur = config && config->allow_non_amateur_frequency;
    if (application::frequency_allowed(frequency, unqualified, non_amateur))
        return nullptr;
    return application::frequency_disposition(frequency) ==
                   application::FrequencyDisposition::NonAmateur
               ? "non_amateur_frequency_not_permitted"
               : "unqualified_frequency_not_permitted";
}
FrequencyPolicyEngine::ToneAssessment
FrequencyPolicyEngine::assess_direct_tone(std::uint64_t frequency) const {
    ToneAssessment result;
    if (!store_.healthy()) {
        result.refusal = "storage_fault";
        return result;
    }
    if (boot_engine_ != hardware::PinPlan::Engine::Direct) {
        result.refusal = "inactive_direct_engine";
        return result;
    }
    const auto selected = selection();
    if (!selected.valid) {
        result.refusal = "gps_calibration_required";
        return result;
    }
    result.correction = CorrectionSnapshot{selected.ppb, selected.automatic, selected.generation,
                                           selected.observed_raw_ns, selected.uncertainty_ppb};
    result.increment = rf::frequency_increment(frequency, selected.ppb);
    if (result.increment)
        result.programmed_nhz = rf::realized_nhz(*result.increment);
    if (const auto refusal = frequency_refusal(frequency))
        result.refusal = refusal;
    else if (!result.programmed_nhz)
        result.refusal = "frequency_not_realizable";
    else if (const auto refusal = frequency_refusal(*result.programmed_nhz))
        result.refusal = refusal;
    else {
        rf::FilterCoverage coverage(boot_filters_);
        coverage.include(frequency, *result.programmed_nhz);
        if (coverage.selection() == -2)
            result.refusal = "filter_coverage_required";
    }
    return result;
}
FrequencyPolicyEngine::SynthesisToneAssessment
FrequencyPolicyEngine::assess_si5351_tone(std::uint64_t frequency, unsigned drive) const {
    SynthesisToneAssessment result;
    if (!store_.healthy()) {
        result.refusal = "storage_fault";
        return result;
    }
    if (boot_engine_ != hardware::PinPlan::Engine::I2c || !boot_si5351_) {
        result.refusal = "inactive_si5351_engine";
        return result;
    }
    const auto selected = selection();
    if (!selected.valid) {
        result.refusal = "gps_calibration_required";
        return result;
    }
    auto configuration = boot_si5351_->synthesis;
    configuration.drive_ma = drive;
    const std::array frequencies{frequency};
    const auto candidate = rf::si5351::plan(configuration, frequencies, selected.ppb,
                                             rf::si5351::execution_frequency_error_hz);
    if (!candidate.plan) {
        result.refusal = candidate.error;
        return result;
    }
    const auto& tone = candidate.plan->tones().front();
    result.correction = CorrectionSnapshot{selected.ppb, selected.automatic, selected.generation,
                                           selected.observed_raw_ns, selected.uncertainty_ppb};
    // Match the production engine's unsigned rounding, including its target
    // floating-point reporting guard. No hardware or calibration freeze.
    result.programmed_nhz = tone.realized_nhz();
    constexpr auto guard = rf::si5351::frequency_reporting_guard_nhz;
    result.numerical_bound_nhz =
        static_cast<std::uint64_t>(std::ceil(std::fabs(tone.error_hz) * 1e9L)) + guard;
    const bool qualified = qualified_test_tone_carrier(frequency);
    if (const auto refusal = frequency_refusal(frequency, qualified))
        result.refusal = refusal;
    else if (const auto refusal = frequency_refusal(*result.programmed_nhz, qualified))
        result.refusal = refusal;
    else {
        rf::FilterCoverage coverage(boot_filters_);
        coverage.include(frequency, *result.programmed_nhz - guard);
        coverage.include(frequency, *result.programmed_nhz + guard);
        if (coverage.selection() == -2)
            result.refusal = "filter_coverage_required";
    }
    return result;
}
execution::PrepareResult FrequencyPolicyEngine::prepare(const execution::Job& job) {
    return prepare_job(job, false);
}

execution::PrepareResult FrequencyPolicyEngine::prepare_native_test_tone(const execution::Job& job) {
    if (job.mode != "tone" || job.events.size() != 1)
        return prepare(job);
    const auto& event = job.events[0];
    const bool qualified = event.rf_on && event.offset_ns == 0 &&
                           event.duration_ns == job.total_duration_ns &&
                           qualified_test_tone_carrier(event.frequency_nhz.value_or(0));
    return prepare_job(job, qualified);
}

execution::PrepareResult FrequencyPolicyEngine::prepare_job(const execution::Job& job,
                                                       bool qualified_test_tone) {
    failure_ = nullptr;
    // Storage faults revoke all new execution, including qualified bands that
    // need no saved experimental permissions.
    if (!store_.healthy())
        return {};
    for (const auto& event : job.events) {
        if (event.rf_on &&
            (!event.frequency_nhz || frequency_refusal(*event.frequency_nhz, qualified_test_tone)))
            return {};
    }
    const bool reuse = pair_frozen_ && frozen_;
    const auto selected = reuse ? *frozen_ : selection();
    if (trace_ && job.mode == "wspr")
        trace_(job, selected.generation, selected.ppb, reuse, false);
    if (!selected.valid) { failure_ = "gps_calibration_required"; return {}; }
    if ((selected.ppb && !job.allow_frequency_adjustment) ||
        (programmed_ != selected.ppb && !engine_.set_frequency_correction_ppb(selected.ppb)))
        return {};
    programmed_ = selected.ppb;
    auto prepared = engine_.prepare(job);
    if (!prepared.accepted)
        return prepared;
    rf::FilterCoverage coverage(boot_filters_);
    for (std::size_t i = 0; i < job.events.size(); ++i) {
        const auto& event = job.events[i];
        if (!event.rf_on || !event.frequency_nhz)
            continue;
        auto programmed = *event.frequency_nhz;
        for (const auto& adjustment : prepared.adjustments)
            if (adjustment.event_index == i)
                programmed = adjustment.realized_frequency_nhz;
        coverage.include(*event.frequency_nhz, programmed);
    }
    if (coverage.selection() == -2) {
        failure_ = "filter_coverage_required";
        return {};
    }
    // Apply the point qualification only to the Si5351 plan's adjustment for
    // that event. Every realized frequency still needs to fit the engine range.
    for (const auto& adjustment : prepared.adjustments) {
        const bool qualified_adjustment =
            qualified_test_tone && adjustment.event_index == 0 &&
            adjustment.requested_frequency_nhz == qualified_test_tone_nhz;
        if (frequency_refusal(adjustment.realized_frequency_nhz, qualified_adjustment))
            return {};
    }
    const auto expected_backend = boot_engine_ == hardware::PinPlan::Engine::Direct
        ? execution::CorrectionBackend::Direct : execution::CorrectionBackend::Si5351;
    if (prepared.correction.backend == expected_backend && prepared.correction.effective_ppb == selected.ppb) {
        prepared.correction.source = selected.automatic ? execution::CorrectionSource::Pps
                                                       : execution::CorrectionSource::Manual;
        prepared.correction.manual_ppb = selected.manual_ppb;
    }
    frozen_ = selected;
    prepared_job_id_ = job.job_id;
    if (trace_ && job.mode == "wspr")
        trace_(job, selected.generation, prepared.correction.effective_ppb, reuse, true);
    return prepared;
}
FrequencyPolicyEngine::Selection FrequencyPolicyEngine::selection() const {
    Selection result;
    if (store_.config()) {
        result.ppb =
            boot_engine_ == hardware::PinPlan::Engine::Direct
                ? store_.config()->manual_correction_ppb
                : (store_.config()->si5351 ? store_.config()->si5351->manual_correction_ppb : 0);
        result.generation = store_.config_sequence();
        result.manual_ppb = result.ppb;
        const auto& gps = store_.config()->gps;
        const bool automatic = boot_engine_ == hardware::PinPlan::Engine::Direct
            ? gps && gps->automatic_rf_calibration
            : store_.config()->si5351 && store_.config()->si5351->automatic_calibration;
        if (automatic) {
            result.automatic = true;
            if (!gps || !gps->enabled || !gps->pairing_qualified || !gps_clock_bound_ || gps_disagreement_ || !gps_calibration_ ||
                (gps_calibration_->pio_count && (!engineering_feedback_ ||
                    boot_engine_ != hardware::PinPlan::Engine::I2c)) ||
                !gps_calibration_->fresh(gps_now_, gps->calibration_maximum_age_s * time::gps::second)) {
                result.valid = false; return result;
            }
            const auto corrected = time::gps::compose_correction(
                gps_calibration_->oscillator_error_ppb, result.ppb);
            if (!corrected) { result.valid = false; return result; }
            result.ppb = *corrected;
            result.input = *gps_calibration_;
            result.selected_raw_ns = gps_now_;
            result.generation = gps_calibration_->generation;
            result.observed_raw_ns = gps_calibration_->observed_raw_ns;
            result.uncertainty_ppb = gps_calibration_->uncertainty_at(gps_now_);
        }
    }
    return result;
}
std::string FrequencyPolicyEngine::calibration_status(std::uint64_t) const {
    const auto next = selection();
    std::string prepared_input = "null";
    if (frozen_ && frozen_->automatic && frozen_->input) {
        const auto& input = *frozen_->input;
        prepared_input = "{\"job_id\":" + execution::json::quote(prepared_job_id_) +
            ",\"manual_correction_ppb\":" + std::to_string(frozen_->manual_ppb) +
            ",\"oscillator_error_ppb\":" + std::to_string(input.oscillator_error_ppb) +
            ",\"uncertainty_ppb\":" + std::to_string(input.uncertainty_ppb) +
            ",\"observed_raw_ns\":\"" + std::to_string(input.observed_raw_ns) +
            "\",\"span_ns\":\"" + std::to_string(input.span_ns) +
            "\",\"generation\":\"" + std::to_string(input.generation) +
            "\",\"selected_raw_ns\":\"" + std::to_string(frozen_->selected_raw_ns) + "\"}";
    }
    // Retain the v1 diagnostic shape, with no runnable or qualified NTP input.
    time::RateEstimate rejected;
    rejected.reason = "ntp_rf_rejected";
    return "{\"candidate\":" + time::rate_json(rejected) +
           ",\"candidate_correction_ppb\":null,\"candidate_uncertainty_ppb\":0,"
           "\"saved_ntp_available\":false,\"saved_ntp\":null,\"candidate_age_ns\":\"0\","
           "\"topology_supported\":false,\"independent_rf_verified\":false,"
           "\"ntp_rf_supported\":false,\"next_ppb\":" +
           std::to_string(next.ppb) + ",\"next_generation\":\"" + std::to_string(next.generation) +
           "\"" + ",\"next_source\":" + execution::json::quote(next.automatic ? "gps" : "manual") +
           ",\"reason\":" + execution::json::quote(!next.valid ? "gps_calibration_required" :
               next.automatic ? "gps_calibrated" : "manual_mode") + ",\"prepared_ppb\":" +
           (frozen_ ? std::to_string(frozen_->ppb) : "null") +
           ",\"prepared_source\":" + (frozen_ ? execution::json::quote(frozen_->automatic ? "gps" : "manual") : "null") +
           ",\"prepared_generation\":" +
           (frozen_ ? execution::json::quote(std::to_string(frozen_->generation)) : "null") +
           ",\"prepared_input\":" + prepared_input + "}";
}
} // namespace wsprrypico::standalone
