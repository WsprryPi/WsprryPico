#include "standalone/scheduler.hpp"

#include "application/frequency_policy.hpp"
#include "encoding/wspr.hpp"
#include "time/mapping.hpp"
#include "time/sntp.hpp"
#include "rf/observation.hpp"
#include "runtime/memory_budget.hpp"

#include <algorithm>
#include <cstdio>
#include <limits>

namespace wsprrypico::standalone {
namespace {
constexpr std::uint64_t ns = 1'000'000'000ULL;
constexpr std::uint64_t frame_duration = 110'592'000'000ULL;
constexpr std::uint64_t slot_duration = 120 * ns;
constexpr auto local_id = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
std::string id(std::uint64_t value) {
    char text[33];
    std::snprintf(text, sizeof(text), "eeeeeeeeeeeeeeee%016llx",
                  static_cast<unsigned long long>(value));
    return text;
}
std::string error(std::string_view why) {
    return "{\"ok\":false,\"error\":\"" + std::string(why) + "\"}\n";
}
execution::PayloadDigest network_digest(const Config& config) {
    const auto text = execution::json::quote(config.ssid) + "," + execution::json::quote(config.password) +
                      "," + execution::json::quote(config.ntp_ipv4);
    return execution::sha256(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}
bool clock_ready(const execution::ClockSnapshot& now, const execution::ServiceConfig& config) {
    return now.state != execution::ClockState::Unsynchronized && now.leap == execution::LeapState::Normal &&
           now.uncertainty_ns <= config.maximum_arm_uncertainty_ns &&
           (now.state != execution::ClockState::Holdover ||
            (config.maximum_holdover_age_ns &&
             now.sync_age_ns <= config.maximum_holdover_age_ns)) &&
           now.utc_now_ns >= time::sntp_min_utc_ns && now.utc_now_ns < time::sntp_max_utc_ns;
}
std::optional<time::gps::Position> grid_center(std::string_view grid) {
    if (!encoding::valid_station_locator(grid))
        return {};
    // The first pair selects a 20° × 10° field, the digits select a 2° × 1°
    // square, and the optional last pair divides that square into 24 per axis.
    const auto center = [grid](unsigned axis, std::int32_t width_e7, std::int32_t origin_e7) {
        const auto square = 10 * (grid[axis] - 'A') + (grid[axis + 2] - '0');
        const auto offset = grid.size() == 4
                                ? width_e7 / 2
                                : (2 * (grid[axis + 4] - 'A') + 1) * width_e7 / 48;
        return static_cast<std::int32_t>(origin_e7 + std::int64_t(square) * width_e7 + offset);
    };
    return time::gps::Position{center(1, 10'000'000, -900'000'000),
                               center(0, 20'000'000, -1'800'000'000), 0};
}
} // namespace
Scheduler::Scheduler(Store& store, execution::JobService& service) : store_(store), service_(service) {
    active_filters_ = store_.filters();
    if (store_.config()) {
        active_network_ = network_digest(*store_.config());
        active_pins_ = store_.config()->pins;
        active_si5351_ = store_.config()->si5351;
        active_gps_ = store_.config()->gps;
        active_gpio_drive_ma_ = store_.config()->gpio_drive_ma;
        active_amplifier_timing_ = store_.config()->amplifier_timing;
        active_ntp_timeout_s_ = store_.config()->ntp_timeout_s;
        boot_configured_ = store_.healthy();
    }
}
std::optional<Config> Scheduler::station_snapshot(const Config& saved) const {
    auto result = saved;
    if (!saved.gps || saved.gps->location == hardware::GpsSettings::Location::Manual) return result;
    const auto now = service_.clock_snapshot().monotonic_now_ns;
    if (!saved.gps->enabled || !gps_position_ || now < gps_position_->observed_raw_ns ||
        now - gps_position_->observed_raw_ns > saved.gps->position_maximum_age_s * ns) return {};
    const auto locator = time::gps::locator(*gps_position_);
    if (!locator) return {};
    result.locator = locator->data();
    return result;
}
std::optional<Period> Scheduler::solar_period(std::uint64_t utc, std::uint64_t raw,
                                              std::string_view* hold) const {
    if (!store_.solar() || !store_.config())
        return {};
    const auto& settings = *store_.solar();
    if (!settings.enabled)
        return Period::Basic;
    const auto& c = *store_.config();
    auto position = [&](bool gps) -> std::optional<time::gps::SolarPosition> {
        if (gps && (!c.gps || !c.gps->enabled || !gps_position_ ||
                    raw < gps_position_->observed_raw_ns ||
                    raw - gps_position_->observed_raw_ns > c.gps->position_maximum_age_s * ns))
            return {};
        auto p = gps ? gps_position_ : grid_center(c.locator);
        if (!p || !time::gps::locator(*p))
            return {};
        return time::gps::solar_position(*p, utc);
    };
    const auto ordinary = position(settings.ordinary_gps);
    const auto gray = !settings.windows.enabled() || settings.windows.gps == settings.ordinary_gps
                          ? ordinary : position(settings.windows.gps);
    return settings.select(ordinary, gray, hold);
}
std::optional<DialChoice> Scheduler::solar_choice(std::uint64_t utc, std::uint64_t raw) const {
    const auto period = solar_period(utc, raw);
    if (!period)
        return {};
    return store_.rotation().preview(*store_.solar(), *period);
}
std::string_view Scheduler::solar_selection() const {
    if (!store_.config())
        return "unconfigured";
    if (!store_.solar())
        return "unconfigured";
    const auto now = service_.clock_snapshot();
    if (!clock_ready(now, service_.config()))
        return "waiting_for_time";
    std::string_view hold = "unconfigured";
    const auto period = solar_period(now.utc_now_ns, now.monotonic_now_ns, &hold);
    if (!period)
        return hold;
    const auto choice = store_.rotation().preview(*store_.solar(), *period);
    if (!choice)
        return "missing_dial";
    const auto index = static_cast<unsigned>(*period);
    constexpr std::string_view skips[] = {"basic_skip", "day_skip", "night_skip", "morning_skip",
                                          "evening_skip"};
    if (!choice->hz)
        return skips[index];
    auto selected = *store_.config();
    selected.wspr_dial_frequency_hz = choice->hz;
    if (!wspr_frequency_allowed(selected, service_.config().minimum_frequency_nhz,
                                service_.config().maximum_frequency_nhz))
        return "frequency_refused";
    constexpr std::string_view names[] = {"basic", "day", "night", "morning", "evening"};
    return names[index];
}
void Scheduler::poll_skip() {
    if (!store_.solar() || !store_.healthy() || !store_.config() || !store_.config()->enabled ||
        suspended_ || reboot_required_ || pair_ || message_recovery_required() ||
        (!message_job_ && !idle()))
        return;
    const auto now = service_.clock_snapshot();
    if (!clock_ready(now, service_.config()))
        return;
    // An occurrence is due only within its accepted UTC launch second.
    const auto second = now.utc_now_ns / ns;
    if (second % 120 != 1)
        return;
    const auto& c = *store_.config();
    const auto slot = second * ns;
    if (slot <= store_.wspr_watermark() || (c.expires_utc_s && second >= c.expires_utc_s) ||
        !std::any_of(c.schedules.begin(), c.schedules.end(), [&](const auto& schedule) {
            return schedule.period_s && (second - 1) % schedule.period_s == schedule.phase_s;
        }))
        return;
    const auto choice = solar_choice(slot, now.monotonic_now_ns);
    if (!choice || choice->hz)
        return;
    const auto station = station_snapshot(c);
    if (!station || !encoding::wspr_plan(station->callsign, station->locator, station->power_dbm))
        return;
    const auto confirmed = service_.clock_snapshot();
    if (!clock_ready(confirmed, service_.config()) || confirmed.model_generation != now.model_generation ||
        confirmed.utc_now_ns / ns != second || service_.maintenance() ||
        solar_choice(slot, confirmed.monotonic_now_ns) != choice)
        return;
    if (store_.skip(slot))
        store_.rotation().consume(*store_.solar(), *choice, slot);
}
Scheduler::GraySelection Scheduler::gray_selection(std::uint64_t utc, std::uint64_t raw) const {
    const auto& c = store_.config();
    if (!c || !c->gray_line.enabled())
        return GraySelection::Ordinary;
    std::optional<time::gps::Position> position;
    if (c->gray_line.gps) {
        if (!c->gps || !c->gps->enabled || !gps_position_ || raw < gps_position_->observed_raw_ns ||
            raw - gps_position_->observed_raw_ns > c->gps->position_maximum_age_s * ns)
            return GraySelection::LocationUnavailable;
        position = gps_position_;
    } else
        position = grid_center(c->locator);
    if (!position || !time::gps::locator(*position))
        return GraySelection::LocationUnavailable;
    const auto solar = time::gps::solar_position(*position, utc);
    if (!solar)
        return GraySelection::TimeUnavailable;
    const auto& p = solar->rising ? c->gray_line.morning : c->gray_line.evening;
    if (p.qualifies(solar->elevation_degrees))
        return solar->rising ? GraySelection::Morning : GraySelection::Evening;
    return GraySelection::Ordinary;
}
const GrayLinePeriod* Scheduler::gray_period(GraySelection choice) const {
    if (!store_.config())
        return nullptr;
    if (choice == GraySelection::Morning)
        return &store_.config()->gray_line.morning;
    if (choice == GraySelection::Evening)
        return &store_.config()->gray_line.evening;
    return nullptr;
}
std::optional<encoding::MorseMessage> Scheduler::selected_message(std::uint64_t utc,
                                                                  std::uint64_t raw) const {
    if (!store_.message_schedule())
        return {};
    auto message = store_.message_schedule()->message;
    const GrayLinePeriod* gray = nullptr;
    std::optional<std::uint64_t> mark;
    if (store_.solar()) {
        const auto period = solar_period(utc, raw);
        if (!period)
            return {};
        if (*period == Period::Day) mark = store_.solar()->day_message_nhz;
        if (*period == Period::Night) mark = store_.solar()->night_message_nhz;
        if (*period == Period::Morning)
            gray = &store_.solar()->windows.morning;
        if (*period == Period::Evening)
            gray = &store_.solar()->windows.evening;
    } else {
        gray = gray_period(gray_selection(utc, raw));
    }
    if (gray) mark = gray->message_frequency_nhz;
    if (!mark) return message;
    const auto frequency = *mark;
    if (message.mode == "dfcw") {
        const auto offset = message.space_frequency_nhz - message.mark_frequency_nhz;
        if (frequency > UINT64_MAX - offset)
            return {};
        message.space_frequency_nhz = frequency + offset;
    } else if (message.mode == "fskcw") {
        const auto offset = message.mark_frequency_nhz - message.space_frequency_nhz;
        if (frequency <= offset)
            return {};
        message.space_frequency_nhz = frequency - offset;
    }
    message.mark_frequency_nhz = frequency;
    const auto& c = *store_.config();
    const auto allowed = [&](auto tone) {
        return tone >= service_.config().minimum_frequency_nhz &&
               tone <= service_.config().maximum_frequency_nhz &&
               application::frequency_allowed(tone, c.allow_unqualified_frequency,
                                              c.allow_non_amateur_frequency);
    };
    if (!allowed(message.mark_frequency_nhz) ||
        (message.mode != "qrss" && !allowed(message.space_frequency_nhz)))
        return {};
    return message;
}
bool Scheduler::occurrence_allowed(std::uint64_t first, std::uint64_t last,
                                   std::uint64_t raw) const {
    if (store_.solar()) {
        const auto initial = solar_period(first, raw);
        return initial && initial == solar_period(last, raw);
    }
    return gray_selection(first, raw) == gray_selection(last, raw) &&
           daylight_allowed(first, raw) && daylight_allowed(last, raw);
}
std::string Scheduler::gray_line_status() const {
    const auto now = service_.clock_snapshot();
    auto selection = gray_selection(now.utc_now_ns, now.monotonic_now_ns);
    const bool enabled = store_.config() && store_.config()->gray_line.enabled();
    if (enabled && !clock_ready(now, service_.config()))
        selection = GraySelection::TimeUnavailable;
    const char* name = !enabled                                          ? "disabled"
                       : selection == GraySelection::Morning             ? "morning"
                       : selection == GraySelection::Evening             ? "evening"
                       : selection == GraySelection::LocationUnavailable ? "waiting_for_location"
                       : selection == GraySelection::TimeUnavailable     ? "waiting_for_time"
                                                                         : "ordinary";
    bool prolonged = false;
    if (const auto* period = gray_period(selection)) {
        const auto& c = *store_.config();
        const auto position = c.gray_line.gps ? gps_position_ : grid_center(c.locator);
        const auto solar =
            position ? time::gps::solar_position(*position, now.utc_now_ns) : std::nullopt;
        prolonged = solar && solar->daily_minimum_degrees * 1000 >= period->lower_mdeg &&
                    solar->daily_maximum_degrees * 1000 < period->upper_mdeg;
    }
    return "{\"selection\":" + execution::json::quote(name) +
           ",\"prolonged_window\":" + (prolonged ? "true}" : "false}");
}
Scheduler::BeaconWindow Scheduler::beacon_window(std::uint64_t utc, std::uint64_t raw) const {
    if (store_.solar())
        return solar_period(utc, raw) ? BeaconWindow::Open : BeaconWindow::Closed;
    using Daylight = hardware::GpsSettings::Daylight;
    const auto gray = gray_selection(utc, raw);
    if (gray == GraySelection::Morning || gray == GraySelection::Evening)
        return BeaconWindow::Open;
    if (gray == GraySelection::LocationUnavailable || gray == GraySelection::TimeUnavailable)
        return BeaconWindow::FixUnavailable;
    const auto& config = store_.config();
    if (!config || !config->gps || config->gps->daylight == Daylight::Always)
        return BeaconWindow::Open;
    const auto& gps = *config->gps;
    std::optional<time::gps::Position> position;
    if (gps.daylight_uses_gps()) {
        if (!gps.enabled || !gps_position_ || raw < gps_position_->observed_raw_ns ||
            raw - gps_position_->observed_raw_ns > gps.position_maximum_age_s * ns)
            return BeaconWindow::FixUnavailable;
        position = gps_position_;
    } else {
        position = grid_center(config->locator);
    }
    const auto day = position ? time::gps::daylight(*position, utc) : std::nullopt;
    const bool requires_daylight = gps.daylight == Daylight::Day || gps.daylight == Daylight::DayManual;
    return day && *day == requires_daylight ? BeaconWindow::Open : BeaconWindow::Closed;
}
execution::Response Scheduler::request(std::string_view operation, execution::RequestBody body) {
    execution::Request r;
    r.principal = "standalone-local";
    r.session_id = local_id;
    r.request_id = id(++sequence_);
    r.operation = operation;
    r.body = std::move(body);
    r.payload_digest = execution::sha256(
        std::span(reinterpret_cast<const std::uint8_t*>(r.request_id.data()), r.request_id.size()));
    // Account for this request's identities before checking the LOAD reserve.
    // A check before constructing Request can pass while these allocations
    // leave too little headroom for JobService's identical admission gate.
    // This local producer owns the decoded job, so optional USB buffers may
    // be reclaimed without invalidating its input or reducing either reserve.
    if (operation == "LOAD") {
        last_load_stage_ = 1;
        last_load_free_before_ = execution::available_memory ? execution::available_memory() : SIZE_MAX;
        const auto* job = std::get_if<execution::Job>(&r.body);
        const bool admitted =
            job && execution::authoritative_memory_admitted(service_.preparation_memory_bytes(*job));
        last_load_free_after_ = execution::available_memory ? execution::available_memory() : SIZE_MAX;
        if (!admitted) {
            last_load_stage_ = 2;
            execution::Response response;
            response.error = execution::ErrorCode::InternalError;
            return response;
        }
    }
    auto response = service_.handle_internal(std::move(r));
    if (operation == "LOAD")
        last_load_stage_ = response.ok ? 4 : 3;
    return response;
}
bool Scheduler::idle() const {
    if (active_filters_.i2c) {
        const auto observed = service_.rf_chain_observation();
        if (!observed.expander || observed.expander->fault ||
            observed.expander->stage != execution::SelectorStage::Idle ||
            observed.chain_phase == execution::ChainPhase::Cleanup) return false;
    }
    const auto s = service_.activity();
    return !service_.maintenance() && !hardware_application_failed_ && !s.owned &&
           !s.output_active && s.state != execution::State::Armed && s.state != execution::State::Running &&
           s.state != execution::State::Failed;
}
bool Scheduler::reset_permitted() const {
    if (idle())
        return true;
    const auto s = service_.activity();
    // Explicit Console reset can recover a latched fault only without an owner,
    // RF output, or an enabled autonomous schedule. The caller must still verify
    // engine disable before actually resetting; this does not clear execution state.
    const bool recoverable_fault = s.state == execution::State::Failed ||
                                   (hardware_application_failed_ && service_.output_inhibited());
    return recoverable_fault && !s.owned && !s.output_active && s.state != execution::State::Loaded &&
           s.state != execution::State::Armed && s.state != execution::State::Running && store_.healthy() &&
           store_.config() && !store_.config()->enabled;
}
void Scheduler::poll() {
    // Every early exit cancels the request except a deliberate bounded wait.
    // Once prepared, the engine's own plan guard keeps the monitor paused.
    struct Release {
        rf::FeedbackHandoff* owner;
        ~Release() { if (owner) owner->cancel(); }
    } release{feedback_ && feedback_->qualified() ? feedback_ : nullptr};
    service_.poll();
    if (service_.maintenance())
        return; // No slot/watermark reservation while USB maintenance is pending.
    if (disable_pending_) {
        if (pair_) poll_pair();
        else if (message_job_) (void)poll_message();
        if (!pair_ && !message_job_ && idle() && store_.disable_schedules())
            disable_pending_ = false;
        return;
    }
    poll_skip();
    if (poll_message())
        return;
    if (pair_) {
        poll_pair();
        return;
    }
    if (!store_.healthy() || !store_.config() || !store_.config()->enabled || reboot_required_ ||
        suspended_ || !idle())
        return;
    const auto now = service_.clock_snapshot();
    if (!clock_ready(now, service_.config()))
        return;
    std::uint64_t candidate = std::numeric_limits<std::uint64_t>::max();
    for (const auto& schedule : store_.config()->schedules) {
        const auto period = std::uint64_t{schedule.period_s} * ns;
        const auto phase = std::uint64_t{schedule.phase_s} * ns + ns;
        auto slot = (now.utc_now_ns / period) * period + phase;
        if (slot <= now.utc_now_ns)
            slot += period;
        if (slot > std::max(store_.watermark(), store_.wspr_watermark()))
            candidate = std::min(candidate, slot);
    }
    if (candidate <= now.utc_now_ns || candidate - now.utc_now_ns > 10 * ns ||
        candidate - now.utc_now_ns < 2 * ns)
        return;
    const auto& c = *store_.config();
    const auto choice = solar_choice(candidate, now.monotonic_now_ns);
    if (store_.solar() && (!choice || !choice->hz))
        return;
    if (!choice && !c.wspr_dial_frequency_hz) {
        last_error_ = execution::ErrorCode::FrequencyRejected;
        return;
    }
    const auto* gray = choice ? nullptr : gray_period(gray_selection(candidate, now.monotonic_now_ns));
    const auto dial = choice ? std::optional(choice->hz)
                             : gray && gray->wspr_dial_frequency_hz ? gray->wspr_dial_frequency_hz
                                                                    : c.wspr_dial_frequency_hz;
    const auto tones = wspr_tones(*dial);
    if (!tones || ((choice || (gray && gray->wspr_dial_frequency_hz)) &&
                   !std::all_of(tones->begin(), tones->end(), [&](auto tone) {
                       return tone >= service_.config().minimum_frequency_nhz &&
                              tone <= service_.config().maximum_frequency_nhz &&
                              application::frequency_allowed(tone, c.allow_unqualified_frequency,
                                                             c.allow_non_amateur_frequency);
                   }))) {
        last_error_ = execution::ErrorCode::FrequencyRejected;
        return;
    }
    const auto station = station_snapshot(c);
    if (!station || !daylight_allowed(candidate, now.monotonic_now_ns)) return;
    const auto plan = encoding::wspr_plan(station->callsign, station->locator, station->power_dbm);
    if (!plan) {
        last_error_ = execution::ErrorCode::UnsupportedMode;
        return;
    }
    const auto final_slot = candidate + (plan->count - 1) * slot_duration;
    if (!occurrence_allowed(candidate, final_slot, now.monotonic_now_ns))
        return;
    const auto expiry = c.expires_utc_s * ns;
    // Include the second frame's entire accepted launch second for a pair.
    // Keep the previously accepted single-frame admission policy unchanged.
    std::uint64_t utc_frame_duration{};
    if (!time::duration_utc_bound(frame_duration, now, utc_frame_duration))
        return;
    const auto required_tail = utc_frame_duration + (plan->count == 2 ? ns - 1 : 0);
    if (expiry && (final_slot >= expiry || expiry - final_slot < required_tail))
        return;
    if (plan->count == 2) {
        std::uint64_t complete_raw_end{};
        if (final_slot > time::sntp_max_utc_ns - required_tail ||
            !time::inverse(now, final_slot + required_tail, complete_raw_end))
            return;
    }
    // A future keyed occurrence has priority if this plan would occupy its preparation window.
    if (const auto message = next_message_start();
        message && *message <= final_slot + required_tail + std::max(10 * ns, message_lead_ns() + ns))
        return;
    const bool feedback_job = release.owner && plan->count == 1 &&
        c.pins.engine == hardware::PinPlan::Engine::I2c && active_si5351_ &&
        active_si5351_->automatic_calibration && active_gps_ && active_gps_->enabled &&
        active_gps_->pairing_qualified;
    if (feedback_job && previous_feedback_slot_ + slot_duration == candidate &&
        now.state == execution::ClockState::Synchronized) {
        std::uint64_t start{};
        if (!time::inverse(now, candidate, start)) return;
        const auto action = release.owner->poll(
            {candidate, store_.config_sequence(), now.model_generation, start,
             service_.config().minimum_arm_lead_ns, true}, now.monotonic_now_ns, feedback_progress_);
        if (action == rf::FeedbackHandoff::Action::Wait) {
            release.owner = nullptr;
            return;
        }
        if (action == rf::FeedbackHandoff::Action::Refuse) {
            service_.local_inhibit_output();
            return;
        }
    }
    if (!request("HELLO", execution::HelloBody{{execution::session_version}}).ok)
        return;
    auto response = request("CLAIM", execution::ClaimBody{local_id, plan->count == 2 ? 60000U : 5000U});
    if (!response.ok) {
        last_error_ = response.error;
        return;
    }
    if (choice || feedback_job) {
        const auto commit = service_.clock_snapshot();
        if (service_.maintenance() || !clock_ready(commit, service_.config()) ||
            commit.model_generation != now.model_generation || commit.utc_now_ns >= candidate ||
            candidate - commit.utc_now_ns < 2 * ns ||
            solar_choice(candidate, commit.monotonic_now_ns) != choice ||
            !occurrence_allowed(candidate, final_slot, commit.monotonic_now_ns)) {
            (void)request("RELEASE");
            return;
        }
    }
    // Durable at-most-once reservation BEFORE preparation/arming. A failure
    // after this point skips the occurrence; it never retries an ambiguous job.
    if (!store_.reserve(final_slot)) {
        (void)request("RELEASE");
        return;
    }
    if (choice && !store_.rotation().consume(*store_.solar(), *choice, candidate)) {
        (void)request("RELEASE");
        return;
    }
    last_frame_count_ = plan->count;
    last_frame_ = 1;
    service_.freeze_pair_calibration(plan->count == 2);
    execution::NativeFrame context{};
    // wspr_plan validated these exact station tokens before admission.
    std::copy(station->callsign.begin(), station->callsign.end(), context.call.begin());
    std::copy(station->locator.begin(), station->locator.end(), context.grid.begin());
    context.dial_hz = *dial;
    context.power_dbm = static_cast<std::uint8_t>(station->power_dbm);
    if (plan->count == 2)
        pair_ = Pair{*plan,
                     final_slot,
                     store_.config_sequence(),
                     now.monotonic_now_ns + 30 * ns,
                     now.utc_now_ns,
                     now.monotonic_now_ns,
                     now.uncertainty_ns,
                     now,
                     *tones, context};
    if (!prepare_frame(plan->frames[0], candidate, *tones, context))
        pair_.reset();
    else if (feedback_job)
        previous_feedback_slot_ = candidate;
}
std::uint64_t Scheduler::message_lead_ns() const {
    const auto minimum = service_.config().minimum_arm_lead_ns;
    return minimum > UINT64_MAX - ns ? UINT64_MAX : std::max(message_preparation_ns, minimum + ns);
}
std::optional<std::uint64_t> Scheduler::next_message_start() const {
    const auto now = service_.clock_snapshot();
    const auto candidate = next_message_candidate(now);
    return candidate && daylight_allowed(*candidate, now.monotonic_now_ns) &&
                   selected_message(*candidate, now.monotonic_now_ns)
               ? candidate
               : std::nullopt;
}
std::optional<std::uint64_t> Scheduler::next_message_candidate(const execution::ClockSnapshot& now) const {
    if (!store_.healthy() || !store_.message_schedule() || !store_.message_schedule()->enabled ||
        disable_pending_ || suspended_ || message_pause_pending_ || message_recovery_required() || reboot_required_)
        return {};
    if (!clock_ready(now, service_.config()) || message_lead_ns() > time::sntp_max_utc_ns ||
        now.utc_now_ns > time::sntp_max_utc_ns - message_lead_ns())
        return {};
    const auto& schedule = *store_.message_schedule();
    const auto next = message_candidate_ && candidate_revision_ == store_.config_sequence() &&
                              *message_candidate_ >= now.utc_now_ns + message_lead_ns() &&
                              *message_candidate_ > store_.watermark()
                          ? message_candidate_
                          : next_message_slot(schedule, now.utc_now_ns, store_.watermark(), message_lead_ns());
    if (!next)
        return {};
    const auto measured = encoding::measure_message(schedule.message, service_.config().max_events,
                                                    service_.config().max_job_duration_ns);
    std::uint64_t duration{};
    if (!measured.error.empty() ||
        !time::duration_utc_bound(measured.calculated_duration_ns, now, duration))
        return {};
    if (duration > time::sntp_max_utc_ns - *next)
        return {};
    return next;
}
std::optional<std::uint64_t> Scheduler::next_wspr_start() const {
    const auto now = service_.clock_snapshot();
    if (!store_.healthy() || !store_.config() || !store_.config()->enabled || disable_pending_ || suspended_ ||
        reboot_required_ || !clock_ready(now, service_.config()) || !idle() || pair_ ||
        (store_.message_schedule() && store_.message_schedule()->enabled))
        return {};
    const auto& c = *store_.config();
    if (!store_.solar() && !c.wspr_dial_frequency_hz)
        return {};
    const auto station = station_snapshot(c);
    if (!station) return {};
    const auto plan = encoding::wspr_plan(station->callsign, station->locator, station->power_dbm);
    if (!plan)
        return {};
    auto candidate = std::numeric_limits<std::uint64_t>::max();
    for (const auto& schedule : c.schedules) {
        const auto period = std::uint64_t{schedule.period_s} * ns;
        const auto phase = std::uint64_t{schedule.phase_s} * ns + ns;
        if (!period)
            continue;
        const auto earliest = std::max(now.utc_now_ns + 2 * ns, std::max(store_.watermark(), store_.wspr_watermark()) + 1);
        auto slot = (earliest / period) * period + phase;
        if (slot < earliest)
            slot += period;
        candidate = std::min(candidate, slot);
    }
    std::uint64_t duration{};
    if (candidate == std::numeric_limits<std::uint64_t>::max() ||
        !time::duration_utc_bound(frame_duration, now, duration))
        return {};
    const auto tail =
        (plan->count - 1) * slot_duration + duration + (plan->count == 2 ? ns - 1 : 0);
    if (candidate >= time::sntp_max_utc_ns || tail > time::sntp_max_utc_ns - candidate ||
        (c.expires_utc_s &&
         (candidate >= c.expires_utc_s * ns || tail > c.expires_utc_s * ns - candidate)))
        return {};
    if (!occurrence_allowed(candidate, candidate + (plan->count - 1) * slot_duration,
                            now.monotonic_now_ns))
        return {};
    if (store_.solar()) {
        const auto choice = solar_choice(candidate, now.monotonic_now_ns);
        if (!choice || !choice->hz)
            return {};
        if (const auto message = next_message_start();
            message && *message <= candidate + tail + std::max(10 * ns, message_lead_ns() + ns))
            return {};
        auto selected = c;
        selected.wspr_dial_frequency_hz = choice->hz;
        if (!wspr_frequency_allowed(selected, service_.config().minimum_frequency_nhz,
                                    service_.config().maximum_frequency_nhz))
            return {};
    } else if (const auto* gray = gray_period(gray_selection(candidate, now.monotonic_now_ns));
        gray && gray->wspr_dial_frequency_hz) {
        auto selected = c;
        selected.wspr_dial_frequency_hz = gray->wspr_dial_frequency_hz;
        if (!wspr_frequency_allowed(selected, service_.config().minimum_frequency_nhz,
                                    service_.config().maximum_frequency_nhz))
            return {};
    }
    return candidate;
}
std::string Scheduler::message_status() const {
    const auto& schedule = store_.message_schedule();
    const auto now = service_.clock_snapshot();
    const auto candidate = next_message_candidate(now);
    const auto window = candidate ? beacon_window(*candidate, now.monotonic_now_ns) : BeaconWindow::Open;
    const bool frequency_rejected = candidate && window == BeaconWindow::Open &&
                                    !selected_message(*candidate, now.monotonic_now_ns);
    auto next = window == BeaconWindow::Open && !frequency_rejected ? candidate : std::nullopt;
    if (message_job_ && service_.activity().state == execution::State::Armed)
        next = store_.last_message_start();
    std::string state = "not_configured";
    if (!store_.healthy())
        state = "unavailable";
    else if (message_recovery_required())
        state = "recovery_required";
    else if (message_pause_pending_)
        state = "pausing";
    else if (message_job_)
        state = execution::state_name(service_.activity().state);
    else if (schedule) {
        if (!schedule->enabled)
            state = "paused";
        else if (suspended_)
            state = "suspended";
        else if (reboot_required_)
            state = "restart_required";
        else if (!clock_ready(now, service_.config()))
            state = "waiting_for_time";
        else if (!encoding::measure_message(schedule->message, service_.config().max_events,
                                            service_.config().max_job_duration_ns)
                      .error.empty())
            state = "unavailable";
        else if (!candidate)
            state = "expired";
        else if (window == BeaconWindow::FixUnavailable)
            state = "waiting_for_gps_fix";
        else if (window == BeaconWindow::Closed)
            state = "waiting_for_beacon_window";
        else if (frequency_rejected)
            state = "unavailable";
        else
            state = idle() ? "waiting" : "waiting_for_transmitter";
    }
    return "{\"saved\":" + (schedule ? serialize_message_schedule(*schedule) : "null") +
           ",\"state\":" + execution::json::quote(state) +
           ",\"pause_pending\":" + (message_pause_pending_ ? "true" : "false") +
           ",\"next_start_utc_ns\":" + (next ? execution::json::quote(std::to_string(*next)) : "null") +
           ",\"last_start_utc_ns\":" +
           (store_.last_message_start()
                ? execution::json::quote(std::to_string(store_.last_message_start()))
                : "null") +
           ",\"last_job_id\":" +
           (last_message_job_.empty() ? "null" : execution::json::quote(last_message_job_)) +
           ",\"last_result\":" +
           (last_message_result_.empty() ? "null" : execution::json::quote(last_message_result_)) +
           ",\"last_error\":" +
           (frequency_rejected && !message_job_ && !message_recovery_required()
                ? execution::error_json(execution::ErrorCode::FrequencyRejected)
            : message_error_ == execution::ErrorCode::None ? "null"
                                                     : execution::error_json(message_error_)) +
           "}";
}
bool Scheduler::finish_message_pause() {
    if (!idle() || message_job_)
        return true; // Pending, never interrupt an accepted job.
    // A redundant pause cannot apply the last CW profile over WSPR or clear a draft.
    if (store_.message_schedule() && store_.message_schedule()->enabled) {
        auto paused = *store_.message_schedule();
        paused.enabled = false;
        if (!store_.save_message_schedule(paused))
            return false;
    }
    if (!store_.clear_message_flight())
        return false;
    message_saved();
    return true;
}
bool Scheduler::disable_schedules() {
    disable_pending_ = true;
    if (pair_ || message_job_ || !idle()) return true;
    if (!store_.disable_schedules()) return false;
    disable_pending_ = false;
    return true;
}
std::string Scheduler::stop_schedules() {
    disable_pending_ = true;
    const bool resume_by_enable = !suspended_ || native_stop_suspended_;
    const auto stopped = command("STOP");
    const auto result = execution::json::parse(stopped);
    if (!result || !result->get("ok") || result->get("ok")->raw != "true")
        return stopped;
    native_stop_suspended_ = resume_by_enable;
    service_.freeze_pair_calibration(false);
    // Do not write flash while output cleanup is unresolved. Success below
    // means both inactive/unowned output and a durable disabled readback.
    if (!store_.disable_schedules() ||
        (store_.message_in_flight() && !store_.clear_message_flight()))
        return error("storage_fault");
    disable_pending_ = false;
    message_job_.reset();
    message_saved();
    return status();
}
bool Scheduler::save_cw_draft(const MessageSchedule& draft) {
    const auto before = store_.config_sequence();
    if (!store_.save_cw_draft(draft))
        return false;
    // A draft changes the journal revision but not the applied recurrence.
    // Carry forward only a candidate that was current before this write.
    if (message_candidate_ && candidate_revision_ == before)
        candidate_revision_ = store_.config_sequence();
    return true;
}
bool Scheduler::pause_message() {
    if (!store_.message_schedule() && !store_.message_in_flight())
        return true;
    message_pause_pending_ = true;
    return finish_message_pause();
}
bool Scheduler::poll_message() {
    if (message_job_) {
        auto current = service_.status();
        const auto terminal =
            std::find_if(current.terminal_records.begin(), current.terminal_records.end(),
                         [&](const auto& t) { return t.job_id == *message_job_; });
        if (terminal == current.terminal_records.end()) {
            if (current.job_id == message_job_ &&
                (current.state == execution::State::Armed || current.state == execution::State::Running))
                return true;
            message_recovery_required_ = true;
            message_error_ = execution::ErrorCode::InvalidState;
            message_job_.reset();
            return true;
        }
        last_message_result_ = execution::state_name(terminal->state);
        if (terminal->state != execution::State::Complete || terminal->output_active ||
            terminal->error != execution::ErrorCode::None) {
            message_recovery_required_ = true;
            message_error_ = terminal->error == execution::ErrorCode::None ? execution::ErrorCode::InvalidState
                                                                     : terminal->error;
            message_job_.reset();
            return true;
        }
        if (current.output_active || current.state == execution::State::Armed ||
            current.state == execution::State::Running)
            return true;
        if (current.owner_id == local_id && current.job_id == message_job_) {
            if (!request("RELEASE").ok) {
                message_recovery_required_ = true;
                return true;
            }
        }
        if (!idle())
            return true;
        if (!store_.clear_message_flight()) {
            message_recovery_required_ = true;
            return true;
        }
        message_job_.reset();
        if (message_pause_pending_ && !finish_message_pause())
            message_recovery_required_ = true;
        return true;
    }
    if (message_pause_pending_) {
        if (!finish_message_pause())
            message_recovery_required_ = true;
        return true;
    }
    if (message_recovery_required())
        return true;
    if (!store_.message_schedule() || !store_.message_schedule()->enabled)
        return false;
    if (pair_)
        return false;
    if (!idle() || suspended_ || reboot_required_ || !store_.healthy())
        return true;
    const auto now = service_.clock_snapshot();
    const auto next = next_message_candidate(now);
    if (!next)
        return !store_.solar();
    message_candidate_ = next;
    candidate_revision_ = store_.config_sequence();
    if (!daylight_allowed(*next, now.monotonic_now_ns))
        return !store_.solar();
    if (*next - now.utc_now_ns > std::max(10 * ns, message_lead_ns() + ns))
        return !store_.solar();
    const auto selected = selected_message(*next, now.monotonic_now_ns);
    if (!selected)
        return true;
    auto message = *selected;
    message.job_id = "dddddddddddddddd" + id(*next).substr(16);
    auto compiled = encoding::compile_message(message, service_.config().max_events,
                                              service_.config().max_job_duration_ns);
    if (!compiled.job) {
        message_recovery_required_ = true;
        message_error_ = execution::ErrorCode::InvalidMessage;
        return true;
    }
    if (!request("HELLO", execution::HelloBody{{execution::session_version}}).ok)
        return true;
    const auto claimed = request("CLAIM", execution::ClaimBody{local_id, 5000});
    if (!claimed.ok)
        return true;
    if (store_.solar() && (service_.maintenance() || next_message_start() != next ||
                           service_.clock_snapshot().model_generation != now.model_generation)) {
        (void)request("RELEASE");
        return true;
    }
    if (!store_.reserve_message(*next)) {
        (void)request("RELEASE");
        message_recovery_required_ = true;
        return true;
    }
    message_job_ = message.job_id;
    last_message_job_ = message.job_id;
    last_message_result_.clear();
    auto response = request("LOAD", std::move(*compiled.job));
    if (response.ok)
        response = request("ARM", execution::ArmBody{message.job_id, *next,
                                               service_.config().maximum_arm_uncertainty_ns});
    if (!response.ok) {
        message_error_ = response.error;
        message_recovery_required_ = true;
        const auto current = service_.status();
        if (current.owner_id == local_id && !current.output_active &&
            current.state != execution::State::Armed && current.state != execution::State::Running &&
            current.state != execution::State::Failed)
            (void)request("RELEASE");
        message_job_.reset();
    }
    return true;
}
bool Scheduler::prepare_frame(const encoding::WsprFrame& frame, std::uint64_t slot,
                              const std::array<std::uint64_t, 4>& tones, execution::NativeFrame context) {
    execution::Job job{id(slot), "rf-events/1", "wspr", frame_duration, {}, true};
    const bool second = pair_ && pair_->frame == 1;
    context.first_utc_ns = second ? slot - slot_duration : slot;
    context.index = second ? 2 : 1;
    context.count = pair_ ? 2 : 1;
    context.type = static_cast<std::uint8_t>(frame.type);
    context.payload = frame.payload;
    job.native_frame = context;
    if (!job.events.reserve(162)) {
        last_error_ = execution::ErrorCode::InternalError;
        (void)request("RELEASE");
        return false;
    }
    for (unsigned i = 0; i < frame.symbols.size(); ++i) {
        const auto start = (std::uint64_t{i} * 2'048'000'000ULL + 1) / 3;
        const auto end = (std::uint64_t{i + 1} * 2'048'000'000ULL + 1) / 3;
        if (!job.events.push_back({start, end - start, true, tones[frame.symbols[i]]})) {
            last_error_ = execution::ErrorCode::InternalError;
            (void)request("RELEASE");
            return false;
        }
    }
    last_job_ = job.job_id;
    auto response = request("LOAD", std::move(job));
    if (response.ok)
        response = request(
            "ARM", execution::ArmBody{last_job_, slot, service_.config().maximum_arm_uncertainty_ns});
    last_error_ = response.error;
    if (!response.ok)
        (void)request("RELEASE");
    return response.ok;
}
void Scheduler::cancel_pair(execution::ErrorCode reason) {
    pair_.reset();
    service_.freeze_pair_calibration(false);
    last_error_ = reason;
    const auto s = service_.status();
    if (s.owner_id && *s.owner_id == local_id) {
        if (s.job_id && *s.job_id == last_job_ &&
            (s.state == execution::State::Loaded || s.state == execution::State::Armed ||
             s.state == execution::State::Running)) {
            const auto aborted = request("ABORT", execution::AbortBody{last_job_});
            if (!aborted.ok) {
                last_error_ = aborted.error;
                return; // Retain failed/output-unknown authority for explicit recovery.
            }
        }
        const auto released = request("RELEASE");
        if (!released.ok)
            last_error_ = released.error;
    }
}
void Scheduler::poll_pair() {
    const auto now = service_.clock_snapshot();
    const auto s = service_.status();
    std::uint64_t projected{};
    const bool mapping_valid = time::project(pair_->mapping, now.monotonic_now_ns, projected);
    std::uint64_t prior_growth{};
    const bool growth_valid =
        now.monotonic_now_ns >= pair_->anchor_monotonic &&
        time::growth(now.monotonic_now_ns - pair_->anchor_monotonic,
                     50'000 + pair_->mapping.rate_uncertainty_ppb, prior_growth);
    const auto mapping_error =
        projected > now.utc_now_ns ? projected - now.utc_now_ns : now.utc_now_ns - projected;
    if (!store_.healthy() || !store_.config() || !store_.config()->enabled ||
        store_.config_sequence() != pair_->config_sequence || reboot_required_ || suspended_ ||
        !mapping_valid || !growth_valid || !clock_ready(now, service_.config()) ||
        now.utc_now_ns < pair_->anchor_utc || now.monotonic_now_ns < pair_->anchor_monotonic ||
        (mapping_error > pair_->anchor_uncertainty + prior_growth &&
         mapping_error - pair_->anchor_uncertainty - prior_growth > now.uncertainty_ns) ||
        !s.owner_id || *s.owner_id != local_id || !s.job_id || *s.job_id != last_job_ ||
        (s.state != execution::State::Armed && s.state != execution::State::Running &&
         s.state != execution::State::Complete)) {
        cancel_pair(execution::ErrorCode::InvalidState);
        return;
    }
    if (pair_->frame == 1 && s.state == execution::State::Complete) {
        cancel_pair(execution::ErrorCode::None);
        return;
    }
    if (now.monotonic_now_ns >= pair_->renew_at) {
        const auto renewed = request("RENEW", execution::RenewBody{local_id, 60000});
        if (!renewed.ok) {
            cancel_pair(renewed.error);
            return;
        }
        pair_->renew_at = now.monotonic_now_ns + 30 * ns;
    }
    if (pair_->frame != 0 || s.state != execution::State::Complete)
        return;
    const auto slot = pair_->second_slot;
    if (slot <= now.utc_now_ns || slot - now.utc_now_ns < 2 * ns) {
        cancel_pair(execution::ErrorCode::MissedStart);
        return;
    }
    if (slot - now.utc_now_ns > 10 * ns)
        return;
    last_frame_ = 2;
    pair_->frame = 1;
    if (!prepare_frame(pair_->plan.frames[1], slot, pair_->tones, pair_->context))
        pair_.reset();
}
std::string Scheduler::status(const execution::ServiceStatus* observation) const {
    const auto s = observation ? *observation : service_.status();
    const auto clock = service_.clock_snapshot();
    std::string station = "null", schedules = "[]";
    if (store_.config()) {
        const auto& c = *store_.config();
        if (encoding::valid_station_details(c.callsign, c.locator, c.power_dbm))
            station = "{\"callsign\":" + execution::json::quote(c.callsign) +
                      ",\"locator\":" + execution::json::quote(c.locator) +
                      ",\"power_dbm\":" + std::to_string(c.power_dbm) + "}";
        schedules = "[";
        for (const auto& schedule : c.schedules) {
            if (schedules.size() > 1)
                schedules += ',';
            schedules += "{\"period_s\":" + std::to_string(schedule.period_s) +
                         ",\"phase_s\":" + std::to_string(schedule.phase_s) + "}";
        }
        schedules += ']';
    }
    return "{\"ok\":true,\"configured\":" + std::string(store_.config() ? "true" : "false") +
           ",\"enabled\":" + (store_.config() && store_.config()->enabled ? "true" : "false") +
           ",\"allow_unqualified_frequency\":" +
           (store_.config() && store_.config()->allow_unqualified_frequency ? "true" : "false") +
           ",\"allow_non_amateur_frequency\":" +
           (store_.config() && store_.config()->allow_non_amateur_frequency ? "true" : "false") +
           ",\"gpio_drive_ma\":" +
           std::to_string(store_.config() ? store_.config()->gpio_drive_ma
                                          : factory_config().gpio_drive_ma) +
           ",\"boot_gpio_drive_ma\":" + std::to_string(active_gpio_drive_ma_) +
           ",\"suspended\":" + (suspended_ ? "true" : "false") + ",\"expires_utc_s\":" +
           std::to_string(store_.config() ? store_.config()->expires_utc_s : 0) +
           ",\"owner_id\":" + (s.owner_id ? execution::json::quote(*s.owner_id) : "null") +
           ",\"job_id\":" + (s.job_id ? execution::json::quote(*s.job_id) : "null") +
           ",\"boot_id\":" + execution::json::quote(s.boot_id) + ",\"utc_now_ns\":\"" +
           std::to_string(clock.utc_now_ns) + "\"" + ",\"monotonic_now_ns\":\"" +
           std::to_string(clock.monotonic_now_ns) + "\"" + ",\"sync_age_ns\":\"" +
           std::to_string(clock.sync_age_ns) + "\"" + ",\"station\":" + station +
           ",\"schedules\":" + schedules + ",\"schedule_dial_frequency_nhz\":" +
           (store_.config() && store_.config()->wspr_dial_frequency_hz
                ? execution::json::quote(
                      std::to_string(std::uint64_t{*store_.config()->wspr_dial_frequency_hz} * ns))
                : "null") +
           ",\"frequency_required\":" +
           (store_.config() && store_.config()->wspr_dial_frequency_hz ? "false" : "true") +
           ",\"engine\":" + execution::json::quote(service_.config().capability_engine) +
           ",\"storage_healthy\":" + (store_.healthy() ? "true" : "false") +
           ",\"reboot_required\":" + (reboot_required_ ? "true" : "false") +
           ",\"watermark_utc_ns\":\"" + std::to_string(store_.watermark()) +
           "\",\"clock_state\":\"" +
           (clock.state == execution::ClockState::Synchronized ? "synchronized"
            : clock.state == execution::ClockState::Holdover   ? "holdover"
                                                         : "unsynchronized") +
           "\",\"uncertainty_ns\":\"" + std::to_string(clock.uncertainty_ns) + "\",\"state\":\"" +
           execution::state_name(s.state) + "\",\"last_error\":" +
           (last_error_ == execution::ErrorCode::None ? "null" : execution::error_json(last_error_)) +
           ",\"last_job\":\"" + last_job_ + "\",\"wspr_frame\":" + std::to_string(last_frame_) +
           ",\"wspr_frames\":" + std::to_string(last_frame_count_) +
           ",\"wspr_pair_pending\":" + (pair_ ? "true" : "false") +
           ",\"output_active\":" + (s.output_active ? "true" : "false") + "}\n";
}
std::string Scheduler::command(std::string_view line, ConfigPurpose purpose) {
    if (line == "STATUS")
        return status();
    if (line == "STORAGE")
        return "{\"ok\":true,\"healthy\":" + std::string(store_.healthy() ? "true" : "false") +
               ",\"config\":{\"sequence\":\"" + std::to_string(store_.config_sequence()) +
               "\",\"latest_offset\":" + std::to_string(store_.config_offset()) +
               ",\"record_size\":" + std::to_string(store_.config_record_size()) +
               "},\"watermark\":{\"sequence\":\"" + std::to_string(store_.cursor_sequence()) +
               "\",\"latest_offset\":" + std::to_string(store_.cursor_offset()) +
               ",\"record_size\":" + std::to_string(store_.cursor_record_size()) + "}}\n";
    if (line == "STOP") {
        native_stop_suspended_ = false; // Preserve the separate Console STOP latch.
        suspended_ = true;
        pair_.reset();
        const auto current = service_.status();
        if (current.owner_id) {
            if (*current.owner_id != local_id || !current.job_id ||
                (*current.job_id != last_job_ && current.job_id != message_job_))
                return error("external_owner");
            if (current.state == execution::State::Armed || current.state == execution::State::Running ||
                current.state == execution::State::Loaded) {
                const auto result = request("ABORT", execution::AbortBody{*current.job_id});
                if (!result.ok)
                    return error("stop_failed");
            }
            (void)request("RELEASE");
        }
        if (!idle())
            return error("not_idle");
        return status();
    }
    if (!line.starts_with("CONFIG "))
        return error("unknown_command");
    if (!idle())
        return error("busy");
    auto config = parse_config(line.substr(7));
    if (!config)
        return error("invalid_config");
    const auto supplied = execution::json::parse(line.substr(7));
    if (!store_.config() && supplied) {
        const auto defaults = factory_config();
        if (!supplied->get("gpio_drive_ma") && purpose != ConfigPurpose::Drive)
            config->gpio_drive_ma = defaults.gpio_drive_ma;
        if (!supplied->get("pins"))
            config->pins = defaults.pins;
        else if (!supplied->get("pins")->get("amplifier_active_high"))
            config->pins.amplifier_active_high = defaults.pins.amplifier_active_high;
        if (!supplied->get("wspr_dial_frequency_hz"))
            config->wspr_dial_frequency_hz = defaults.wspr_dial_frequency_hz;
    }
    if (store_.config() && supplied) {
        if (!supplied->get("manual_correction_ppb"))
            config->manual_correction_ppb = store_.config()->manual_correction_ppb;
        if (!supplied->get("ntp_rf_calibration"))
            config->ntp_rf_calibration = store_.config()->ntp_rf_calibration;
        if (!supplied->get("wspr_dial_frequency_hz"))
            config->wspr_dial_frequency_hz = store_.config()->wspr_dial_frequency_hz;
        if (!supplied->get("gray_line"))
            config->gray_line = store_.config()->gray_line;
        if (!supplied->get("amplifier_timing"))
            config->amplifier_timing = store_.config()->amplifier_timing;
        if (!supplied->get("ntp_timeout_s"))
            config->ntp_timeout_s = store_.config()->ntp_timeout_s;
    }
    if (purpose != ConfigPurpose::Drive && supplied->get("wspr_dial_frequency_hz") &&
        (!store_.config() ||
         config->wspr_dial_frequency_hz != store_.config()->wspr_dial_frequency_hz) &&
        !wspr_frequency_allowed(*config, service_.config().minimum_frequency_nhz,
                                service_.config().maximum_frequency_nhz))
        return error("frequency_not_allowed");
    if (!gray_line_frequency_update_allowed(*config, store_.config() ? &*store_.config() : nullptr,
                                            service_.config().minimum_frequency_nhz,
                                            service_.config().maximum_frequency_nhz))
        return error("frequency_not_allowed");
    if (config->wspr_dial_frequency_hz &&
        (!store_.config() || !store_.config()->wspr_dial_frequency_hz))
        config->enabled = false; // First Console selection also requires deliberate enablement.
    const bool drive_write = purpose == ConfigPurpose::Drive;
    const bool synthesis_settings = purpose == ConfigPurpose::Hardware && store_.config() &&
                                    config->pins.engine == hardware::PinPlan::Engine::I2c &&
                                    config->si5351 && !config->enabled;
    if (!drive_write && !synthesis_settings && config->callsign.empty() && config->locator.empty())
        return error("invalid_station");
    const bool hardware_write = purpose == ConfigPurpose::Hardware || drive_write;
    const bool first_drive = drive_write && !store_.config();
    if (hardware_write && !first_drive &&
        (!store_.config() || config->enabled != store_.config()->enabled ||
         config->schedules != store_.config()->schedules ||
         config->gray_line != store_.config()->gray_line ||
         config->expires_utc_s != store_.config()->expires_utc_s ||
         config->wspr_dial_frequency_hz != store_.config()->wspr_dial_frequency_hz))
        return error("invalid_hardware_update");
    if (!hardware_write && config->enabled && !store_.solar() && !config->wspr_dial_frequency_hz)
        return error("standalone_frequency_required");
    if (!hardware_write && config->enabled && message_recovery_required())
        return error("message_recovery_required");
    if (const auto conflict = validate_rf_configuration(*config, store_.filters());
        !conflict.empty())
        return error(conflict);
    if (!store_.config_fits(*config))
        return error("saved_settings_too_large");
    if (!hardware_write && config->enabled && store_.message_schedule() &&
        store_.message_schedule()->enabled)
        return error("message_schedule_enabled");
    // Shared settings retain all normal validation but cannot select WSPR.
    const bool apply_wspr = purpose == ConfigPurpose::ApplyWspr;
    if (!store_.healthy() ||
        ((!store_.config() || *store_.config() != *config ||
          (store_.signal_layout() && apply_wspr && !config->enabled)) &&
         !(apply_wspr ? store_.apply_wspr(*config) : store_.save(*config))))
        return error("storage_fault");
    if (first_drive)
        active_network_ = network_digest(*config);
    // The scheduler reads station/schedules from Store on each new job. Only
    // network and pin settings are boot-initialized. Compare with the active boot, not
    // the previous save: a later station edit cannot conceal a pending change.
    if (active_pins_ != config->pins || active_gpio_drive_ma_ != config->gpio_drive_ma ||
        active_amplifier_timing_ != config->amplifier_timing || active_si5351_ != config->si5351 || active_gps_ != config->gps) {
        pin_restart_required_ = true;
        reboot_required_ = true;
        if (!service_.local_inhibit_output()) {
            hardware_application_failed_ = true;
            return error("output_disable_failed");
        }
    }
    reboot_required_ = external_network_restart_required_ || pin_restart_required_ ||
                       active_ntp_timeout_s_ != config->ntp_timeout_s || !active_network_ ||
                       *active_network_ != network_digest(*config);
    return status();
}
std::string Scheduler::save_filters(const hardware::FilterSettings& settings) {
    if (!idle())
        return "busy";
    if (const auto error = store_.config()
                               ? validate_rf_configuration(*store_.config(), settings)
                               : hardware::validate_filters(settings, hardware::PinPlan{});
        !error.empty())
        return error;
    if (!store_.save_filters(settings)) {
        if (!store_.healthy()) {
            hardware_application_failed_ = pin_restart_required_ = reboot_required_ = true;
            (void)service_.local_inhibit_output();
            return "storage_fault";
        }
        return store_.capacity_refusal() ? "saved_settings_too_large" : "invalid_filter_settings";
    }
    if (active_filters_ != settings) {
        pin_restart_required_ = reboot_required_ = true;
        if (!service_.local_inhibit_output()) {
            hardware_application_failed_ = true;
            return "output_disable_failed";
        }
    }
    return {};
}
} // namespace wsprrypico::standalone
