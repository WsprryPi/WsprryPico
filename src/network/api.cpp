#include "network/api.hpp"
#include "standalone/solar_document.hpp"
#include "standalone/solar_record.hpp"

#include "application/config_update.hpp"
#include "application/frequency_policy.hpp"
#include "application/resources.hpp"
#include "encoding/wspr.hpp"
#include "hardware/pins.hpp"
#include "hardware/si5351_qualification.hpp"
#include "network/assets.hpp"
#include "network/control.hpp"
#include "network/identity.hpp"
#include "network/test_tone_query.hpp"
#include "rf/calibration.hpp"
#include "rf/waveform.hpp"
#include "runtime/memory_budget.hpp"
#include "rf/observation.hpp"

namespace wsprrypico::network {
using namespace execution;
namespace {
std::string hex(std::span<const std::uint8_t> bytes) {
    std::string result;
    for (auto b : bytes) {
        result += "0123456789abcdef"[b >> 4];
        result += "0123456789abcdef"[b & 15];
    }
    return result;
}
HttpResponse ok(std::string body) {
    return {200, std::move(body), "application/json", {}};
}
// Count frozen fragments before allocating output; no complete intermediate
// document or geometric response-string growth is needed.
HttpResponse ok_parts(std::initializer_list<std::string_view> parts) {
    constexpr std::string_view contract = "\"contract\":\"Wsprry-Control/1\",";
    std::size_t bytes = contract.size();
    for (const auto part : parts)
        bytes += part.size();
    HttpResponse result{200, {}, "application/json", {}};
    if (!memory_admitted(bytes + 1024) || !result.buffered_body.reserve(bytes))
        return http_error(503, "resource_exhausted");
    bool first = true;
    for (auto part : parts) {
        if (first) {
            if (part.empty() || part.front() != '{' ||
                !result.buffered_body.append(execution::InputView("{").at(0)) ||
                !result.buffered_body.append(execution::InputView(contract).at(0)))
                return http_error(503, "resource_exhausted");
            part.remove_prefix(1);
            first = false;
        }
        if (!result.buffered_body.append(
                {reinterpret_cast<const std::uint8_t*>(part.data()), part.size()}))
            return http_error(503, "resource_exhausted");
    }
    result.control_wrapped = true;
    return result;
}
} // namespace
HttpResponse BrowserApi::public_status() {
    if (!memory_admitted(4096))
        return http_error(503, "resource_exhausted");
    if (!scheduler_.active_filters().i2c)
        service_.poll();
    const auto activity = service_.activity();
    const auto clock = service_.clock_snapshot();
    const char* clocks[] = {"unsynchronized", "synchronized", "holdover"};
    return ok("{\"schema\":\"public-status\",\"device_id\":" + json::quote(device_) +
              ",\"boot_id\":" + json::quote(service_.status().boot_id) +
              ",\"state\":" + json::quote(state_name(activity.state)) +
              ",\"output_active\":" + (activity.output_active ? "true" : "false") +
              ",\"owned\":" + (activity.owned ? "true" : "false") + ",\"clock_state\":" +
              json::quote(clocks[static_cast<unsigned>(clock.state)]) + ",\"utc_now_ns\":" +
              (clock.state == ClockState::Unsynchronized
                   ? "null"
                   : json::quote(std::to_string(clock.utc_now_ns))) +
              ",\"uncertainty_ns\":" + json::quote(std::to_string(clock.uncertainty_ns)) +
              ",\"engine\":" + json::quote(service_.config().capability_engine) + "}");
}
HttpResponse BrowserApi::schedule_stop_resource(const HttpRequest& r) {
    const auto readback = [&] {
        const auto activity = service_.activity();
        const bool wspr = store_.config() && store_.config()->enabled;
        const bool message = store_.message_schedule() && store_.message_schedule()->enabled;
        auto response = ok("{\"schema\":\"schedule-stop\",\"target\":" +
            application::target(device_, service_.status().boot_id) +
            ",\"wspr_enabled\":" + (wspr ? "true" : "false") +
            ",\"message_enabled\":" + (message ? "true" : "false") +
            ",\"owned\":" + (activity.owned ? "true" : "false") +
            ",\"output_active\":" + (activity.output_active ? "true" : "false") +
            (scheduler_.disable_pending() ? ",\"disable_pending\":true" : "") +
            ",\"stopped\":" +
            (store_.healthy() && !scheduler_.disable_pending() && scheduler_.idle() && !wspr && !message ? "true}" : "false}"));
        response.etag = revision();
        return response;
    };
    if (r.method == "GET")
        return readback();
    if (r.method != "POST")
        return http_error(404, "not_found");
    if (r.body_view().size() > 512)
        return http_error(413, "resource_body_too_large");
    if (r.header("if-match").empty())
        return http_error(428, "revision_required");
    if (r.header("if-match") != revision())
        return http_error(412, "revision_conflict");
    const auto root = json::parse(r.body_view());
    if (!root)
        return http_error(400, "invalid_json");
    const auto envelope = application::validate_envelope(*root, "schedule-stop", "stop",
        device_, service_.status().boot_id);
    const bool finish = envelope == application::Envelope::Valid &&
                        root->get("stop")->raw == "\"after_current\"";
    if (envelope != application::Envelope::Valid || (!finish && root->get("stop")->raw != "true"))
        return http_error(envelope == application::Envelope::TargetMismatch ? 409 : 400,
                          envelope == application::Envelope::TargetMismatch ? "target_mismatch" : "invalid_schedule_stop");
    // A pending restart or network acknowledgement owns no RF permission.
    // Leave its transaction token intact and service the safety request now.
    if (finish) {
        if (!scheduler_.disable_schedules())
            return http_error(503, "schedule_disable_unconfirmed");
        ++network_revision_;
        return readback();
    }
    const auto stopped = scheduler_.stop_schedules();
    const auto result = json::parse(stopped);
    if (!result || !result->get("ok") || result->get("ok")->raw != "true")
        return http_error(503, "schedule_stop_unconfirmed");
    ++network_revision_;
    return readback();
}
HttpResponse BrowserApi::message_schedule_resource(const HttpRequest& r) {
    const bool pause = r.path == "/api/control/v1/message-schedule/pause";
    const auto readback = [&] {
        auto body = scheduler_.message_status();
        auto result =
            ok("{\"schema\":\"message-schedule\",\"target\":" +
               application::target(device_, service_.status().boot_id) +
               ",\"writable\":" + (scheduler_.idle() && !pending_transaction_ ? "true" : "false") +
               ",\"preparation_lead_ns\":" + json::quote(std::to_string(scheduler_.message_lead_ns())) +
               ",\"selection\":" + store_.signal_selection_json() +
               ",\"profiles\":" + store_.cw_profiles_json() +
               ",\"drafts\":" + store_.cw_profiles_json(true) + "," + body.substr(1));
        result.etag = revision();
        return result;
    };
    if (!store_.healthy())
        return http_error(503, "storage_fault");
    if (!memory_admitted(4096))
        return http_error(503, "resource_exhausted");
    if (r.method == "GET" && !pause)
        return readback();
    if ((!pause && r.method != "PUT") || (pause && r.method != "POST"))
        return http_error(404, "not_found");
    if (r.body_view().size() > 2048)
        return http_error(413, "resource_body_too_large");
    if (r.header("if-match").empty())
        return http_error(428, "revision_required");
    if (r.header("if-match") != revision())
        return http_error(412, "revision_conflict");
    if (pending_transaction_)
        return http_error(409, "network_change_pending");
    const auto root = json::parse(r.body_view());
    if (!root)
        return http_error(400, "invalid_json");
    const bool select = !pause && root->get("select").has_value();
    const bool draft = !pause && root->get("draft").has_value();
    const auto envelope =
        application::validate_envelope(*root, "message-schedule", pause ? "pause" : select ? "select" : draft ? "draft" : "schedule",
                                       device_, service_.status().boot_id);
    if (envelope != application::Envelope::Valid)
        return http_error(envelope == application::Envelope::TargetMismatch ? 409 : 400,
                          envelope == application::Envelope::TargetMismatch ? "target_mismatch"
                                                                            : "invalid_resource");
    if (select) {
        const auto change = *root->get("select");
        if (!json::fields(change, {"mode","stop"}) || change.get("mode")->type() != '"' ||
            (change.get("stop")->raw != "true" && change.get("stop")->raw != "false"))
            return http_error(400, "invalid_selection");
        const auto mode = change.get("mode")->string();
        if (!store_.can_select(mode) || scheduler_.message_recovery_required() ||
            scheduler_.message_pause_pending() || scheduler_.disable_pending())
            return http_error(409, "selection_unavailable");
        const bool enabled = (store_.config() && store_.config()->enabled) ||
                             (store_.message_schedule() && store_.message_schedule()->enabled);
        if (change.get("stop")->boolean() != enabled || (!enabled && !scheduler_.idle()))
            return http_error(409, "selection_guard_required");
        if (enabled) {
            const auto stopped = scheduler_.stop_schedules();
            const auto result = json::parse(stopped);
            if (!result || !result->get("ok") || result->get("ok")->raw != "true")
                return http_error(503, "schedule_stop_unconfirmed");
        }
        if (!scheduler_.idle() || service_.activity().owned || service_.activity().output_active ||
            !store_.select_signal(mode))
            return http_error(503, "selection_unconfirmed");
        scheduler_.message_saved();
        ++network_revision_;
        return readback();
    }
    if (pause) {
        if (root->get("pause")->raw != "true")
            return http_error(400, "invalid_pause");
        if (!scheduler_.pause_message())
            return http_error(503, "message_pause_unconfirmed");
        ++network_revision_;
        auto result = readback();
        if (scheduler_.message_pause_pending())
            result.status = 202;
        return result;
    }
    if (!scheduler_.idle())
        return http_error(409, "busy");
    auto schedule = standalone::parse_message_schedule(*root->get(draft ? "draft" : "schedule"));
    if (!schedule)
        return http_error(400, "invalid_message_schedule");
    if (store_.signal_layout() && !draft && store_.message_schedule() && store_.message_schedule()->enabled)
        return http_error(409, "message_schedule_enabled");
    if ((schedule->enabled || (store_.signal_layout() && !draft)) && store_.config() && store_.config()->enabled)
        return http_error(409, "wspr_schedule_enabled");
    if ((store_.signal_layout() || schedule->enabled) && scheduler_.message_recovery_required())
        return http_error(409, "message_recovery_required");
    const auto measured = encoding::measure_message(schedule->message, service_.config().max_events,
                                                    service_.config().max_job_duration_ns);
    const auto period = schedule->interval_ns();
    if (!measured.error.empty() || scheduler_.message_lead_ns() > period ||
        measured.calculated_duration_ns > period - scheduler_.message_lead_ns())
        return http_error(400, "repeat_interval_too_short");
    const auto allowed = [&](std::uint64_t frequency) {
        const auto& config = store_.config();
        return frequency >= service_.config().minimum_frequency_nhz &&
               frequency <= service_.config().maximum_frequency_nhz &&
               application::frequency_allowed(frequency,
                                              config && config->allow_unqualified_frequency,
                                              config && config->allow_non_amateur_frequency);
    };
    if (!allowed(schedule->message.mark_frequency_nhz) ||
        (schedule->message.mode != "qrss" && !allowed(schedule->message.space_frequency_nhz)))
        return http_error(400, "frequency_not_allowed");
    if (draft) {
        if (schedule->enabled || !store_.signal_layout())
            return http_error(400, "invalid_message_draft");
        if (store_.message_schedule() && store_.message_schedule()->enabled &&
            store_.message_schedule()->message.mode == schedule->message.mode)
            return http_error(409, "message_schedule_enabled");
        if (!scheduler_.save_cw_draft(*schedule)) return http_error(503, "draft_unconfirmed");
        return readback();
    }
    if (!store_.message_schedule_fits(schedule))
        return http_error(413, "saved_settings_too_large");
    if (!store_.save_message_schedule(schedule))
        return http_error(503, "message_schedule_unconfirmed");
    if (!schedule->enabled && !store_.clear_message_flight())
        return http_error(503, "message_pause_unconfirmed");
    scheduler_.message_saved(schedule->enabled);
    return readback();
}
std::optional<standalone::Config> BrowserApi::effective_config() const {
    const auto settings = saved_settings();
    // Applied WSPR station authority is separate from persisted RF settings.
    if (!settings || (consumer_runtime_ && consumer_runtime_->network_profile()) ||
        !encoding::valid_station_details(settings->callsign, settings->locator,
                                         settings->power_dbm))
        return {};
    return settings;
}
// A Signal reset retains a disabled hardware record. Use it only as a
// station edit baseline, never as an applied identity or schedule authority.
std::optional<standalone::Config> BrowserApi::station_baseline() const {
    if (store_.signal_layout() && store_.config() && !store_.config()->enabled &&
        store_.config()->callsign.empty() && store_.config()->locator.empty() &&
        !(consumer_runtime_ && consumer_runtime_->network_profile()))
        return saved_settings();
    return effective_config();
}
// Hardware readbacks must survive a Signal reset without granting station authority.
std::optional<standalone::Config> BrowserApi::saved_settings() const {
    if (!store_.healthy() ||
        (consumer_runtime_ && consumer_runtime_->source() == provisioning::RuntimeSource::Fault))
        return {};
    if (consumer_runtime_ && consumer_runtime_->network_profile()) {
        if (!store_.config())
            return {};
        auto settings = *store_.config();
        const auto& profile = *consumer_runtime_->network_profile();
        settings.ssid = profile.ssid;
        settings.password = profile.password;
        settings.ntp_ipv4 = profile.time_server;
        return settings; // Settings do not establish WSPR station completeness.
    }
    if (consumer_runtime_ && consumer_runtime_->consumer_profile()) {
        // A USB profile can save a name/network before a complete runnable
        // station exists. Do not manufacture an empty station or generation 0.
        if (consumer_runtime_->consumer_profile()->usb_managed && !store_.config())
            return {};
        return consumer_runtime_->overlay(
            (store_.config() ? *store_.config() : standalone::factory_config()));
    }
    return store_.config();
}
standalone::Config BrowserApi::drive_baseline() const {
    if (const auto saved = saved_settings())
        return *saved;
    auto base = standalone::factory_config();
    base.pins = scheduler_.active_pins();
    base.gpio_drive_ma = scheduler_.active_gpio_drive_ma();
    if (consumer_runtime_) {
        if (const auto overlaid = consumer_runtime_->overlay(base))
            base = *overlaid;
    }
    if (consumer_runtime_ && consumer_runtime_->network_profile()) {
        const auto& profile = *consumer_runtime_->network_profile();
        base.ssid = profile.ssid;
        base.password = profile.password;
        base.ntp_ipv4 = profile.time_server;
    }
    return base;
}
std::string BrowserApi::revision() const {
    const auto config = effective_config();
    const auto data =
        device_ + ":" + service_.status().boot_id + ":" + std::to_string(network_revision_) +
        ":tone:" + std::to_string(test_tone_.admission_sequence()) + ":" +
        std::to_string(store_.config_sequence()) + ":" +
        (config ? standalone::serialize_config(*config) : "null") +
        (hostname_settings_ ? hostname_settings_->revision_context() : "") +
        (local_settings_ ? local_settings_->revision_context() : "") +
        (progress_ ? ":progress:" + std::to_string(progress_->sequence()) + ":profile:" +
                         std::to_string(consumer_runtime_ ? consumer_runtime_->generation() : 0)
                   : "") +
        (consumer_runtime_ &&
                 (consumer_runtime_->consumer_profile() || consumer_runtime_->network_profile())
             ? ":consumer:" + std::to_string(consumer_runtime_->generation())
             : "");
    const auto digest =
        sha256(std::span(reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
    return '"' + hex(digest) + '"';
}
std::string BrowserApi::saved_station_json() const {
    const auto saved = effective_config();
    return saved && encoding::valid_station_details(saved->callsign, saved->locator,
                                                    saved->power_dbm)
               ? application::station(*saved)
               : "null";
}
HttpResponse BrowserApi::progress_readback(bool station_only, bool drive, bool amplifier) const {
    if (!progress_)
        return http_error(404, "not_found");
    if (!store_.healthy() || !progress_->healthy())
        return http_error(503, "storage_fault");
    auto applied = station_only && consumer_runtime_ && !consumer_runtime_->consumer_profile()
                       ? std::optional<standalone::Config>{}
                       : saved_settings();
    if (consumer_runtime_ && consumer_runtime_->network_profile() && applied &&
        (!applied->callsign.empty() || !applied->locator.empty()))
        applied.reset();
    bool complete, matches_applied;
    {
        const auto candidate = progress_->candidate(applied, "all", drive, amplifier);
        complete = candidate.has_value();
        matches_applied = candidate && applied && *candidate == *applied &&
                          (!drive || progress_->drive_matches(applied->gpio_drive_ma));
    }
    std::string plan = "null";
    bool station_complete;
    {
        const auto station = progress_->station_candidate(applied);
        station_complete = station.has_value();
        if (station)
            plan = application::wspr_plan(*station);
    }
    const bool station_ready = progress_->candidate(applied, "station").has_value();
    const bool network_ready = progress_->candidate(applied, "network").has_value();
    const bool radio_ready = progress_->candidate(applied, "radio", drive, amplifier).has_value();
    const bool drive_ready = drive && progress_->candidate(std::optional{drive_baseline()},
                                                          "drive", true).has_value();
    // Keep the backing scheduler status string alive while reading its views.
    const auto status_text = scheduler_.status();
    const auto status = json::parse(status_text);
    const auto boolean = [](bool value) { return value ? "true" : "false"; };
    std::string body = "{\"schema\":\"progress\",\"target\":";
    body += application::target(device_, service_.status().boot_id);
    body += ",\"draft_revision\":" + json::quote(std::to_string(progress_->sequence()));
    body += ",\"config_revision\":" + json::quote(std::to_string(store_.config_sequence()));
    body += ",\"profile_revision\":" +
            json::quote(std::to_string(consumer_runtime_ ? consumer_runtime_->generation() : 0));
    body += ",\"fields\":" + progress_->fields(true, station_only, drive, amplifier);
    body += ",\"last_receipt\":";
    body += station_only ? "null" : progress_->receipt();
    body += ",\"last_outcomes\":" + progress_->outcomes(station_only, drive);
    body += ",\"applied_station\":";
    body += applied && encoding::valid_station_details(applied->callsign, applied->locator,
                                                       applied->power_dbm)
                ? application::station(*applied)
                : "null";
    body += ",\"station\":" + progress_->station_fields(applied);
    body += ",\"station_complete\":";
    body += boolean(station_complete);
    body += ",\"complete\":";
    body += boolean(complete);
    body += ",\"apply_domains\":{\"station\":";
    body += boolean(station_ready);
    body += ",\"network\":";
    body += boolean(network_ready);
    body += ",\"radio\":";
    body += boolean(radio_ready);
    if (drive) {
        body += ",\"drive\":";
        body += boolean(drive_ready);
    }
    body += ",\"all\":";
    body += boolean(complete);
    body += "},\"wspr_plan\":" + plan;
    body += ",\"schedule_enabled\":";
    body += station_only ? "null" : std::string(status->get("enabled")->raw);
    body += ",\"schedule_suspended\":";
    body += station_only ? "null" : std::string(status->get("suspended")->raw);
    body += ",\"matches_applied\":";
    body += boolean(matches_applied);
    body += '}';
    auto result = ok(std::move(body));
    result.etag = revision();
    return result;
}
bool BrowserApi::progress_station_matches(std::string_view call, std::string_view locator,
                                          unsigned power) const {
    if (!progress_ || !store_.healthy())
        return false;
    const auto applied = consumer_runtime_ && !consumer_runtime_->consumer_profile()
                             ? std::optional<standalone::Config>{}
                             : effective_config();
    const auto station = progress_->station_candidate(applied);
    return station && station->callsign == call && station->locator == locator &&
           station->power_dbm == power;
}
HttpResponse BrowserApi::save_progress(const HttpRequest& r, bool station_only, bool drive,
                                       bool amplifier) {
    if (!progress_)
        return http_error(404, "not_found");
    if (r.body_view().size() > 2048)
        return http_error(413, "resource_body_too_large");
    if (!store_.healthy() || !progress_->healthy())
        return http_error(503, "storage_fault");
    if (r.header("if-match").empty())
        return http_error(428, "revision_required");
    if (r.header("if-match") != revision())
        return http_error(412, "revision_conflict");
    if (!scheduler_.idle() || pending_transaction_)
        return http_error(409, "busy");
    const auto root = json::parse(r.body_view());
    if (!root || !json::fields(*root, {"schema", "target", "request_id", "fields"}) ||
        root->get("schema")->type() != '"' ||
        root->get("schema")->string() != (amplifier ? "progress"
                                          : drive   ? "progress"
                                                    : "progress") ||
        !json::identifier(*root->get("request_id")) ||
        !json::fields(*root->get("target"), {"scope", "device_id", "boot_id"}))
        return http_error(400, "invalid_progress");
    const auto target = *root->get("target");
    for (const auto field : {"scope", "device_id", "boot_id"})
        if (target.get(field)->type() != '"')
            return http_error(400, "invalid_progress");
    if (target.get("scope")->string() != "member" || target.get("device_id")->string() != device_ ||
        target.get("boot_id")->string() != service_.status().boot_id)
        return http_error(409, "target_mismatch");
    auto fields = *root->get("fields");
    std::string normalized_pins;
    if (const auto pins = fields.get("pins"); pins && pins->raw != "null") {
        auto plan = hardware::parse_plan(std::string(pins->raw));
        // Pins/polarity form one atomic unit. Malformed amplifier data must
        // never advance a journal or save otherwise-valid sibling fields.
        if (!plan || !hardware::operational(*plan) ||
            !hardware::validate_filters(store_.filters(), *plan).empty() ||
            (!amplifier &&
             (pins->get("amplifier_active_high") || hardware::requires_amplifier_view(*plan))))
            return http_error(400, "invalid_pin_plan");
        if (amplifier && !pins->get("amplifier_active_high")) {
            const auto previous_text = progress_->fields(false);
            const auto previous = json::parse(previous_text);
            const auto draft = previous->get("pins");
            if (draft && draft->raw != "null")
                plan->amplifier_active_high =
                    hardware::parse_plan(std::string(draft->raw))->amplifier_active_high;
            else if (const auto applied = saved_settings())
                plan->amplifier_active_high = applied->pins.amplifier_active_high;
            normalized_pins = std::string(fields.raw);
            normalized_pins.replace(pins->raw.offset() - fields.raw.offset(), pins->raw.size(),
                                    hardware::serialize_plan(*plan, true));
            fields = *json::parse(normalized_pins);
        }
    }
    if (const auto value = fields.get("gpio_drive_ma");
        value && (!drive || !standalone::valid_gpio_drive_token(*value)))
        return http_error(400, "invalid_gpio_drive");
    if (!json::fields(
            fields, {},
            station_only
                ? std::initializer_list<std::string_view>{"callsign", "locator", "power_dbm"}
                : std::initializer_list<std::string_view>{"callsign", "locator", "power_dbm",
                                                          "enabled", "schedules", "expires_utc_s",
                                                          "pins", "frequency_policy", "wifi",
                                                          "ntp_ipv4", "gpio_drive_ma"}) ||
        json::fields(fields, {}))
        return http_error(400, "invalid_progress");
    auto receipt_text = std::string(r.control_wire_body ? *r.control_wire_body : r.body_view());
    ControlStringWiper wipe_receipt(receipt_text);
    const auto digest = sha256(
        std::span(reinterpret_cast<const std::uint8_t*>(receipt_text.data()), receipt_text.size()));
    std::string resolved;
    if (!station_only) {
        const auto wifi = fields.get("wifi");
        const auto applied = effective_config();
        const auto draft_text = progress_->fields(false);
        const auto draft = json::parse(draft_text);
        const auto saved_wifi = draft->get("wifi");
        const auto password = saved_wifi && saved_wifi->raw != "null"
                                  ? std::optional{saved_wifi->get("password")->string()}
                              : !saved_wifi && applied ? std::optional{applied->password}
                                                       : std::nullopt;
        if (wifi && password && json::fields(*wifi, {"ssid", "password"}) &&
            wifi->get("password")->raw == "null") {
            resolved = std::string(fields.raw);
            const auto secret = wifi->get("password")->raw;
            resolved.replace(secret.offset() - fields.raw.offset(), secret.size(),
                             json::quote(*password));
            const auto parsed = json::parse(resolved);
            if (!parsed)
                return http_error(400, "invalid_progress");
            fields = *parsed;
        }
    }
    const auto outcomes = progress_->save(fields, hex(digest));
    if (!outcomes)
        return http_error(progress_->healthy() ? 413 : 503,
                          progress_->healthy() ? "progress_too_large" : "storage_fault");
    auto result = progress_readback(station_only, drive, amplifier);
    if (result.status != 200)
        return result;
    result.body.pop_back();
    result.body += ",\"outcomes\":" + *outcomes +
                   ",\"request_id\":" + std::string(root->get("request_id")->raw) + '}';
    return result;
}
HttpResponse BrowserApi::config() const {
    constexpr bool drive = true;
    std::string body = "null";
    auto config = saved_settings();
    if (consumer_runtime_ && consumer_runtime_->network_profile() && config &&
        (!config->callsign.empty() || !config->locator.empty()))
        config.reset();
    if (config) {
        auto redacted = *config;
        redacted.password.clear();
        redacted.manual_correction_ppb = 0;
        redacted.ntp_rf_calibration = false;
        redacted.wspr_dial_frequency_hz.reset();
        redacted.ntp_timeout_s = standalone::default_ntp_timeout_s;
        redacted.amplifier_timing = {};
        body = standalone::serialize_config(redacted, true);
        const auto storage_version = body.find("\"version\":");
        if (storage_version != std::string::npos)
            body.erase(storage_version, body.find(',', storage_version) - storage_version + 1);
        if (drive && redacted.gpio_drive_ma == 4) {
            body.pop_back();
            body += ",\"gpio_drive_ma\":4}";
        }
        const auto pos = body.find("\"password\":\"\"");
        body.replace(pos, 13, "\"password\":null");
    }
    auto result = ok("{\"config\":" + body + "}");
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::station_config() const {
    constexpr bool extended = true;
    const auto config = effective_config();
    if (!extended && config) {
        const auto plan = encoding::wspr_plan(config->callsign, config->locator, config->power_dbm);
        if (config->callsign.starts_with('<') ||
            (plan && plan->frames[0].type != encoding::WsprType::Type1))
            return http_error(409, "unsupported_station_encoding");
    }
    const bool saved = config && encoding::valid_station_details(config->callsign, config->locator,
                                                                 config->power_dbm);
    auto result =
        ok("{\"schema\":" + json::quote(extended ? "station" : application::station_schema) +
           ",\"target\":" + application::target(device_, service_.status().boot_id) +
           ",\"station\":" + (saved ? application::station(*config) : "null") +
           ",\"saved_generation\":" +
           (saved ? json::quote(std::to_string(store_.config_sequence())) : "null") +
           ",\"storage_healthy\":" + (store_.healthy() ? "true}" : "false}"));
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::standalone_frequency() const {
    const auto config = effective_config();
    auto result = ok(
        "{\"schema\":\"standalone-frequency\",\"target\":" +
        application::target(device_, service_.status().boot_id) + ",\"frequency_hz\":" +
        (config && config->wspr_dial_frequency_hz ? std::to_string(*config->wspr_dial_frequency_hz)
                                                  : "null") +
        ",\"configured\":" + (config && config->wspr_dial_frequency_hz ? "true" : "false") +
        ",\"allowed\":" +
        (config && standalone::wspr_frequency_allowed(*config,
                                                      service_.config().minimum_frequency_nhz,
                                                      service_.config().maximum_frequency_nhz)
             ? "true"
             : "false") +
        ",\"storage_healthy\":" + (store_.healthy() ? "true" : "false") + "}");
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::rf_calibration() const {
    const auto config = saved_settings();
    auto result = ok(
        "{\"schema\":\"rf-calibration\",\"target\":" +
        application::target(device_, service_.status().boot_id) + ",\"saved\":" +
        (config ? "{\"manual_ppm\":" + json::quote(rf::format_ppm(config->manual_correction_ppb)) +
                      ",\"mode\":" + json::quote("manual") + "}"
                : "null") +
        ",\"selection\":" + service_.calibration_status() +
        ",\"execution_engine\":" + json::quote(service_.config().capability_engine) +
        ",\"storage_healthy\":" + (store_.healthy() ? "true" : "false") + "}");
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::solar() const {
    const auto config = effective_config();
    const auto healthy = store_.healthy() && progress_ && progress_->healthy();
    const auto* draft = healthy && config ? progress_->solar_draft(store_.config_sequence()) : nullptr;
    const auto applied = healthy && config
        ? standalone::solar_document(store_.solar() ? *store_.solar() : standalone::SolarSettings::migrate(*config))
        : "null";
    auto result = ok_parts({"{\"schema\":\"solar\",\"target\":",
        application::target(device_, service_.status().boot_id), ",\"applied\":", applied,
        ",\"draft\":", draft ? standalone::solar_document(*draft) : "null",
        ",\"storage_healthy\":", healthy ? "true" : "false",
        ",\"selection\":", json::quote(scheduler_.solar_selection()), "}"});
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::solar_edit(json::Value root) {
    const auto check = application::validate_envelope(root, "solar", "edit", device_,
                                                       service_.status().boot_id);
    if (check != application::Envelope::Valid)
        return http_error(check == application::Envelope::TargetMismatch ? 409 : 400, "invalid_solar_target");
    if (!progress_ || !progress_->healthy() || !store_.healthy())
        return http_error(503, "storage_fault");
    if (!effective_config() || !store_.config())
        return http_error(409, "not_configured");
    const auto edit = *root.get("edit");
    if (!json::fields(edit, {"action","settings"}) ||
        (edit.get("action")->raw != "\"stage\"" && edit.get("action")->raw != "\"apply\"" &&
         edit.get("action")->raw != "\"restore_unconfigured\""))
        return http_error(400, "invalid_solar_action");
    const auto settings = standalone::parse_solar_document(*edit.get("settings"));
    if (!settings)
        return http_error(400, "invalid_solar_settings");
    const auto packed = standalone::SolarRecord::encode(*settings);
    if (!packed)
        return http_error(413, "solar_settings_too_large");
    auto c = *store_.config();
    const auto& policy = service_.config();
    for (const auto& list : settings->lists) {
        for (auto hz : list.hz) {
            if (!hz)
                continue;
            c.wspr_dial_frequency_hz = hz;
            if (!standalone::wspr_frequency_allowed(c, policy.minimum_frequency_nhz,
                                                    policy.maximum_frequency_nhz))
                return http_error(400, "frequency_not_allowed");
        }
    }
    for (auto frequency : {settings->day_message_nhz, settings->night_message_nhz}) {
        if (frequency && (*frequency < policy.minimum_frequency_nhz ||
                          *frequency > policy.maximum_frequency_nhz ||
                          !application::frequency_allowed(*frequency, c.allow_unqualified_frequency,
                                                         c.allow_non_amateur_frequency)))
            return http_error(400, "frequency_not_allowed");
    }
    c.gray_line = settings->windows;
    if (!standalone::gray_line_frequency_update_allowed(c, nullptr, policy.minimum_frequency_nhz,
                                                        policy.maximum_frequency_nhz))
        return http_error(400, "frequency_not_allowed");
    const auto seq = store_.config_sequence();
    const auto* saved = progress_->solar_draft(seq);
    const bool same = saved && standalone::SolarRecord::encode(*saved) == packed;
    if (edit.get("action")->raw == "\"stage\"") {
        if (!same && !progress_->stage_solar(*settings, seq))
            return http_error(503, "solar_stage_unconfirmed");
    } else {
        if (!same || scheduler_.message_recovery_required())
            return http_error(409, "solar_review_required");
        const bool restore = edit.get("action")->raw == "\"restore_unconfigured\"";
        if (restore && (!scheduler_.idle() || scheduler_.message_pause_pending() || pending_transaction_))
            return http_error(409, "busy");
        if (restore && !store_.can_restore_solar(*settings))
            return http_error(422, "candidate_invalid");
        if (restore ? !store_.restore_solar(*settings) : !store_.apply_solar(*settings))
            return http_error(503, "solar_apply_unconfirmed");
    }
    return solar();
}
HttpResponse BrowserApi::gray_line() const {
    const auto config = effective_config();
    auto result = ok(
        "{\"schema\":\"gray-line\",\"target\":" +
        application::target(device_, service_.status().boot_id) + ",\"saved\":" +
        (store_.healthy() && config ? standalone::serialize_gray_line(config->gray_line) : "null") +
        ",\"storage_healthy\":" + std::string(store_.healthy() ? "true" : "false") +
        ",\"runtime\":" + scheduler_.gray_line_status() + "}");
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::ntp_timeout() const {
    const auto config = saved_settings();
    const auto saved = config ? config->ntp_timeout_s : standalone::default_ntp_timeout_s;
    const auto active = scheduler_.active_ntp_timeout_s();
    auto result = ok("{\"schema\":\"ntp-timeout\",\"target\":" +
                     application::target(device_, service_.status().boot_id) +
                     ",\"saved_timeout_s\":" + std::to_string(saved) +
                     ",\"active_timeout_s\":" + std::to_string(active) +
                     ",\"pending_restart\":" + (saved != active ? "true" : "false") +
                     ",\"storage_healthy\":" + (store_.healthy() ? "true}" : "false}"));
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::amplifier_timing() const {
    const auto config = saved_settings();
    const auto values = [](rf::AmplifierTiming t) {
        return "{\"lead_ms\":" + std::to_string(t.lead_ms) +
               ",\"tail_ms\":" + std::to_string(t.tail_ms) + "}";
    };
    const auto observation = service_.rf_chain_observation();
    const char* phase = "inactive";
    switch (observation.chain_phase) {
    case execution::ChainPhase::Waiting:
    case execution::ChainPhase::Selecting:
        phase = "waiting";
        break;
    case execution::ChainPhase::Lead:
        phase = "lead";
        break;
    case execution::ChainPhase::Rf:
        phase = "rf";
        break;
    case execution::ChainPhase::Tail:
        phase = "tail";
        break;
    case execution::ChainPhase::Fault:
        phase = "fault";
        break;
    default:
        if (observation.output_active || observation.state == execution::EngineState::Failed)
            phase = "fault";
        break;
    }
    auto result =
        ok("{\"schema\":\"amplifier-timing\",\"target\":" +
           application::target(device_, service_.status().boot_id) + ",\"saved\":" +
           (config ? values(config->amplifier_timing) : "null") + ",\"boot_active\":" +
           (store_.healthy() ? values(scheduler_.active_amplifier_timing()) : "null") +
           ",\"pending_restart\":" + (scheduler_.hardware_restart_required() ? "true" : "false") +
           ",\"phase\":" + json::quote(phase) +
           ",\"output_active\":" + (observation.output_active ? "true" : "false") +
           ",\"rf_active\":" + (observation.chain_phase == execution::ChainPhase::Rf ? "true" : "false") +
           ",\"storage_healthy\":" + (store_.healthy() ? "true}" : "false}"));
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::filter_selector() const {
    const auto observation = service_.rf_chain_observation();
    const auto selected = observation.filter_selector;
    const auto config = saved_settings();
    const auto pins = config ? config->pins : hardware::PinPlan{};
    auto owners = config && config->si5351 && pins.engine == hardware::PinPlan::Engine::I2c
                            ? hardware::validate_si5351(pins, *config->si5351).pins.owners
                            : hardware::validate(pins).owners;
    if (config && config->gps && config->gps->enabled) {
        const auto& gps = *config->gps;
        owners[gps.rx_gp] = "gps_rx";
        owners[gps.pps_gp] = "gps_pps";
        if (gps.tx_gp) owners[*gps.tx_gp] = "gps_tx";
    }
    std::string runtime = "null";
    if (store_.healthy()) {
        if (scheduler_.active_filters().i2c) {
            const auto state = observation.expander.value_or(execution::ExpanderObservation{});
            const auto byte = [](auto n) { return n ? std::to_string(*n) : "null"; };
            const char* stage = "unknown";
            switch (state.stage) {
            case execution::SelectorStage::Idle: stage = "idle"; break;
            case execution::SelectorStage::Intermediate: stage = "intermediate"; break;
            case execution::SelectorStage::Selected: stage = "selected"; break;
            default: break;
            }
            runtime = "{\"backend\":\"i2c\",\"stage\":" + json::quote(stage) +
                ",\"logical\":" + byte(state.logical) + ",\"last_ack\":" + byte(state.last_ack) +
                ",\"fault\":" + (!observation.expander || state.fault ? "true}" : "false}");
        } else {
            runtime = "{\"backend\":\"gpio\",\"stage\":" +
                json::quote(selected > 0 ? "selected" : selected == -1 ? "idle" : "unknown") +
                ",\"id\":" + (selected > 0 ? std::to_string(selected) : "null") + "}";
        }
    }
    std::string reserved = "[";
    for (unsigned gp = 0; gp < owners.size(); ++gp) {
        if (owners[gp].empty())
            continue;
        if (reserved.size() > 1)
            reserved += ',';
        reserved += "{\"gp\":" + std::to_string(gp) + ",\"role\":" + json::quote(owners[gp]) + "}";
    }
    reserved += ']';
    // Size the contiguous reply once, including the current control wrapper.
    // Observers can retain both boot and saved settings during another commit.
    const auto exact_reply = [](std::initializer_list<std::string_view> parts) {
        std::size_t bytes = std::string_view("\"contract\":\"Wsprry-Control/1\",").size();
        for (const auto part : parts) bytes += part.size();
        std::string body;
        body.reserve(bytes);
        for (const auto part : parts) body.append(part);
        return ok(std::move(body));
    };
    auto result = exact_reply({
        "{\"schema\":\"filter-selector\",\"target\":",
        application::target(device_, service_.boot_id()), ",\"saved\":",
        (store_.healthy() ? hardware::selector_document(store_.filters()) : "null"),
        ",\"boot_active\":",
        (store_.healthy() ? hardware::selector_document(scheduler_.active_filters()) : "null"),
        ",\"pending_restart\":", (scheduler_.hardware_restart_required() ? "true" : "false"),
        ",\"runtime\":", runtime,
        ",\"cleanup_pending\":", (observation.chain_phase == execution::ChainPhase::Cleanup ? "true" : "false"),
        ",\"admission_error\":",
        (service_.engine_diagnostic() == "filter_coverage_required" ? "\"filter_coverage_required\""
                                                                    : "null"),
        ",\"output_active\":", (observation.output_active ? "true" : "false"),
        ",\"rf_active\":", (observation.chain_phase == execution::ChainPhase::Rf ? "true" : "false"),
        ",\"storage_healthy\":", (store_.healthy() ? "true" : "false"),
        ",\"reserved\":", reserved, "}"});
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::gpio_drive() const {
    const auto config = saved_settings();
    const int pad = drive_observer_ ? drive_observer_() : -1;
    auto result =
        ok("{\"schema\":\"gpio-drive\",\"target\":" +
           application::target(device_, service_.status().boot_id) + ",\"saved\":" +
           (config ? std::to_string(config->gpio_drive_ma) : "null") + ",\"boot_active\":" +
           (store_.healthy() ? std::to_string(scheduler_.active_gpio_drive_ma()) : "null") +
           ",\"pad_readback\":" + (pad > 0 ? std::to_string(pad) : "null") +
           ",\"pending_restart\":" + (scheduler_.hardware_restart_required() ? "true" : "false") +
           ",\"application_error\":" +
           (scheduler_.hardware_application_failed() ? "\"output_disable_failed\""
            : pad == -2                              ? "\"pad_application_failed\""
                                                     : "null") +
           ",\"rf_gp\":" +
           (scheduler_.active_pins().rf ? std::to_string(*scheduler_.active_pins().rf) : "null") +
           ",\"execution_engine\":" + json::quote(service_.config().capability_engine) +
           ",\"storage_healthy\":" + (store_.healthy() ? "true}" : "false}"));
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::si5351() const {
    const auto config = saved_settings();
    const auto& boot = scheduler_.active_si5351();
    const bool qualified =
        scheduler_.boot_configured() && boot &&
        (service_.config().capability_engine == "si5351" ||
         service_.config().capability_engine == "si5351-engineering") &&
        hardware::si5351_profile_matches(scheduler_.active_pins(), *boot, rf::sample_rate,
                                            scheduler_.active_filters());
    const auto qualification =
        qualified ? "{\"profile_id\":" + json::quote(hardware::si5351_support::id) +
                        ",\"system_clock_hz\":" +
                        std::to_string(hardware::si5351_support::system_clock_hz) +
                        ",\"i2c_pair\":" + std::to_string(hardware::si5351_support::i2c_pair) + "}"
                  : std::string("null");
    const auto saved = store_.healthy() && config && config->si5351
                           ? hardware::serialize_si5351(*config->si5351)
                           : "null";
    auto result =
        ok("{\"schema\":\"si5351\",\"target\":" +
           application::target(device_, service_.status().boot_id) + ",\"saved\":" + saved +
           ",\"boot_active\":" +
           (scheduler_.boot_configured() &&
                    scheduler_.active_pins().engine == hardware::PinPlan::Engine::I2c && boot
                ? hardware::serialize_si5351(*boot)
                : "null") +
           ",\"pending_restart\":" + (scheduler_.hardware_restart_required() ? "true" : "false") +
           ",\"physically_qualified\":" + (qualified ? "true" : "false") +
           ",\"qualification\":" + qualification +
           ",\"execution_engine\":" + json::quote(service_.config().capability_engine) +
           ",\"runtime\":" + (si5351_observer_ ? si5351_observer_(si5351_context_) : "null") +
           ",\"storage_healthy\":" + (store_.healthy() ? "true}" : "false}"));
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::gps() const {
    const auto config = saved_settings();
    const auto& boot = scheduler_.active_gps();
    auto result = ok("{\"schema\":\"gps\",\"target\":" +
        application::target(device_, service_.status().boot_id) +
        ",\"saved\":" + (store_.healthy() && config && config->gps
            ? hardware::serialize_gps(*config->gps) : "null") +
        ",\"boot_active\":" + (scheduler_.boot_configured() && boot
            ? hardware::serialize_gps(*boot) : "null") +
        ",\"pending_restart\":" + (scheduler_.hardware_restart_required() ? "true" : "false") +
        ",\"storage_healthy\":" + (store_.healthy() ? "true" : "false") +
        ",\"runtime\":" + (scheduler_.boot_configured() && boot && boot->enabled && gps_observer_
            ? gps_observer_(gps_context_) : "null") + "}");
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::hardware_config() const {
    constexpr bool drive = true, amplifier = true;
    const bool saved = store_.healthy() && store_.config().has_value();
    auto active_plan = scheduler_.active_pins();
    auto saved_plan = saved ? store_.config()->pins : hardware::PinPlan{};
    const auto active = hardware::serialize_plan(active_plan, amplifier);
    const auto boot = service_.status().boot_id;
    const auto data = device_ + ':' + boot + ":hardware:" + active +
                      (drive ? ":drive:" + std::to_string(scheduler_.active_gpio_drive_ma()) : "");
    const auto digest =
        sha256(std::span(reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
    auto result =
        ok("{\"schema\":" +
           json::quote(amplifier ? "hardware"
                       : drive   ? "hardware"
                                 : application::hardware_schema) +
           ",\"target\":" + application::target(device_, boot) +
           ",\"saved\":" + (saved ? hardware::serialize_plan(saved_plan, amplifier) : "null") +
           ",\"saved_generation\":" +
           (saved ? json::quote(std::to_string(store_.config_sequence())) : "null") +
           ",\"active\":" + (scheduler_.boot_configured() ? active : "null") +
           ",\"active_revision\":" +
           (scheduler_.boot_configured() ? json::quote(hex(digest)) : "null") +
           ",\"pending_restart\":" + (scheduler_.hardware_restart_required() ? "true" : "false") +
           ",\"application_error\":" +
           (scheduler_.hardware_application_failed() ? "\"output_disable_failed\"" : "null") +
           ",\"execution_engine\":" + json::quote(service_.config().capability_engine) +
           ",\"storage_healthy\":" + (store_.healthy() ? "true}" : "false}"));
    if (drive) {
        result.body.pop_back();
        result.body += ",\"gpio_drive\":" + gpio_drive().body + "}";
    }
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::application_config() const {
    auto result = [&]() -> HttpResponse {
        auto station = station_config();
        if (station.status != 200)
            return station;
        auto hardware = hardware_config();
        if (hardware.status != 200)
            return hardware;
        const auto status = scheduler_.status();
        const auto value = json::parse(status);
        if (!value)
            return http_error(503, "resource_exhausted");
        std::string recurrence = "{\"authority\":\"member\"";
        for (const auto field : {"enabled", "suspended", "schedules"})
            recurrence += ',' + json::quote(field) + ':' + std::string(value->get(field)->raw);
        // Legacy application resources require a decimal string. Zero means
        // unconfigured; the independent frequency resource reports explicit null.
        recurrence += ",\"schedule_dial_frequency_nhz\":" +
                      (value->get("schedule_dial_frequency_nhz")->raw == "null"
                           ? std::string("\"0\"")
                           : std::string(value->get("schedule_dial_frequency_nhz")->raw));
        recurrence +=
            ",\"expires_utc_s\":" + json::quote(std::string(value->get("expires_utc_s")->raw));
        recurrence += '}';
        const auto caps = application::capabilities();
        const auto target = application::target(device_, service_.status().boot_id);
        const auto config = effective_config();
        const auto plan = config ? application::wspr_plan(*config) : "null";
        auto result = ok_parts(
            {"{\"schema\":\"application\",\"target\":", target, ",\"station\":", station.body,
             ",\"hardware\":", hardware.body, ",\"recurrence\":", recurrence,
             ",\"capabilities\":", caps, ",\"wspr_plan\":", plan,
             ",\"reboot_required\":", scheduler_.reboot_required() ? "true}" : "false}"});
        return result;
    }();
    if (result.status == 200)
        result.etag = revision();
    return result;
}
HttpResponse BrowserApi::logging_resource(const HttpRequest& r) {
    if (!logger_)
        return http_error(404, "unsupported_logging");
    if (!store_.healthy())
        return http_error(503, "logging_storage_fault");
    if (r.method == "PUT") {
        if (r.body_view().size() > 512)
            return http_error(413, "body_too_large");
        if (r.header("if-match").empty())
            return http_error(428, "revision_required");
        if (r.header("if-match") != revision())
            return http_error(412, "revision_conflict");
        if (!scheduler_.idle() || pending_transaction_)
            return http_error(409, "busy");
        const auto root = json::parse(r.body_view());
        if (!root)
            return http_error(400, "invalid_json");
        const auto envelope = application::validate_envelope(*root, "logging", "logging", device_,
                                                             service_.status().boot_id);
        if (envelope != application::Envelope::Valid)
            return http_error(envelope == application::Envelope::TargetMismatch ? 409 : 400,
                              "invalid_logging_target_or_resource");
        const auto settings = *root->get("logging");
        if (!json::fields(settings, {"enabled", "maximum_severity"}))
            return http_error(400, "invalid_logging_settings");
        const auto severity = *settings.get("maximum_severity");
        if ((settings.get("enabled")->raw != "true" && settings.get("enabled")->raw != "false") ||
            severity.raw.size() != 1 || severity.type() < '0' || severity.type() > '7')
            return http_error(400, "invalid_logging_settings");
        const logging::Settings value{settings.get("enabled")->raw == "true",
                                      static_cast<unsigned>(severity.integer())};
        if (!store_.save_logging(value))
            return http_error(503, "logging_save_unconfirmed");
        logger_->settings(value);
    } else if (r.method != "GET")
        return http_error(405, "method_not_allowed");
    const auto saved = store_.logging_settings();
    auto result =
        ok("{\"schema\":\"logging\",\"target\":{\"scope\":\"member\",\"device_id\":" +
           json::quote(device_) + ",\"boot_id\":" + json::quote(service_.status().boot_id) +
           "},\"saved\":{\"enabled\":" + (saved.enabled ? "true" : "false") +
           ",\"maximum_severity\":" + std::to_string(saved.maximum_severity) +
           "},\"active\":" + logger_->status() + "}");
    result.etag = revision();
    return result;
}
HttpResponse BrowserApi::handle(const HttpRequest& request, std::string_view principal,
                                std::string_view authority, std::uint64_t transaction,
                                ManagementCarrier carrier,
                                const application::TestToneAuthority* tone_authority) {
    if (request.method == "GET" && web_asset(request.path))
        return handle_current(request, principal, authority, transaction, carrier, tone_authority);
    if (!request.path.starts_with(control_prefix) && !request.path.starts_with("/api/usb/v1/"))
        return control_response(http_error(404, "unsupported_control_contract"));
    if (request.path.starts_with(control_prefix) &&
        !control_route(request.path.substr(control_prefix.size()), request.method) &&
        !test_tone_status_path(request.method, request.path) &&
        !(request.method == "PUT" && request.path == "/api/control/v1/config"))
        return control_response(http_error(404, "not_found"));
    if (request.method == "PUT" && request.path == "/api/control/v1/config")
        return control_response(http_error(405, "use_configuration_update"));
    if (request.method != "GET" && request.path.starts_with(control_prefix) &&
        request.body_view().size() >
            control_request_limit(request.path.substr(control_prefix.size())))
        return control_response(http_error(413, "resource_body_too_large"));
    HttpRequest current;
    ControlStringWiper wipe_payload(current.body);
    current.method = request.method;
    current.path = request.path;
    current.headers = request.headers;
    current.buffered_body = request.buffered_body;
    current.selected_body = request.body_view();
    const auto control_wire_body = request.body_view();
    current.control_wire_body = &control_wire_body;
    if (request.method != "GET") {
        if (!memory_admitted(control_workspace_bytes(request.body_view())))
            return control_response(http_error(503, "resource_exhausted"));
        auto payload = control_payload(request.body_view());
        if (!payload)
            return control_response(http_error(400, "unsupported_control_contract"));
        current.body = std::move(*payload);
        current.buffered_body.reset();
        current.selected_body.reset();
    }
    store_.clear_capacity_refusal();
    auto response =
        handle_current(current, principal, authority, transaction, carrier, tone_authority);
    if (response.status >= 400 && store_.commit_workspace_refused())
        return control_response(http_error(503, "saved_settings_workspace_unavailable"));
    if (response.status >= 400 && store_.capacity_refusal()) {
        response = {413, "{\"error\":{\"code\":\"saved_settings_too_large\",\"required_bytes\":" +
                    std::to_string(*store_.capacity_refusal()) + ",\"available_bytes\":" +
                    std::to_string(store_.max_state_bytes) + "}}", "application/json", {}};
    }
    return control_response(std::move(response));
}
std::optional<HttpResponse> BrowserApi::admission_error(const HttpRequest& r,
                                                        std::string_view principal,
                                                        std::string_view authority,
                                                        ManagementCarrier carrier) {
    if (service_.maintenance() && r.method != "GET" && !r.path.starts_with("/api/control/v1/test-tone/"))
        return http_error(409, "usb_maintenance_pending");
    // The parser already owns the complete HTTP body. Outer JSON whitespace
    // neither enters the internal envelope nor creates decoded fields; account
    // for additional working storage without reserving that padding twice.
    const auto body = r.body_view();
    const auto whitespace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    std::size_t first = 0, last = body.size();
    while (first < last && whitespace(body[first]))
        ++first;
    while (last > first && whitespace(body[last - 1]))
        --last;
    const auto working_bytes = last - first;
    // Status is the browser's read-only authority view during RF. Its empty
    // request body and bounded response do not need the mutation/parser scratch
    // reserved by other endpoints. Keep the independent 32 KiB authority/RF
    // reserve unchanged while avoiding a false 503 under an established TLS
    // observer and a resident RF plan.
    const bool status_read = r.method == "GET" && (r.path == "/api/control/v1/status" ||
                                                   r.path == "/api/control/v1/operations");
    const auto request_scratch = status_read ? 8192 : working_bytes * 2 + 16384;
    if (!execution::memory_admitted(request_scratch))
        return http_error(503, "resource_exhausted");
    if (body.size() > max_http_body)
        return http_error(413, "body_too_large");
    if (principal.empty())
        return http_error(401, "authentication_required");
    const bool local_usb = carrier == ManagementCarrier::UsbPhysical;
    if (!local_usb) {
        const auto host = canonical_authority(r.header("host"));
        const auto current = canonical_authority(authority);
        const auto named = canonical_authority(hostname_authority_);
        const auto allowed = [&](const std::optional<std::string>& value) {
            return value && ((current && *value == *current) || (named && *value == *named));
        };
        if (!allowed(host))
            return http_error(403, "invalid_host");
        const bool mutation = r.method != "GET";
        const auto origin = r.header("origin");
        if (mutation || r.headers.contains("origin")) {
            const auto origin_authority = origin.starts_with("https://")
                                              ? canonical_authority(origin.substr(8))
                                              : std::nullopt;
            if (!allowed(origin_authority) || *origin_authority != *host)
                return http_error(403, "origin_or_content_type");
        }
        if (mutation && (r.header("x-wsprrypico-request") != "1" ||
                         r.header("content-type") != "application/json"))
            return http_error(403, "origin_or_content_type");
        if (!r.header("sec-fetch-site").empty() && r.header("sec-fetch-site") != "same-origin" &&
            r.header("sec-fetch-site") != "none")
            return http_error(403, "cross_site_request");
    }
    // The standalone loop owns lifecycle progress. An I2C boot must never
    // dispatch a selector transfer as a side effect of a read or save.
    if (!scheduler_.active_filters().i2c) {
        service_.poll();
        if (r.path != "/api/control/v1/test-tone/review")
            test_tone_.poll();
    }
    return {};
}

// Finish constructing the internal PUT before entering the configuration writer.
// Keeping the draft, validator and writer frames live together exceeds MSPLIM
// on the authenticated native HTTP path.
std::optional<HttpResponse> BrowserApi::prepare_progress(const HttpRequest& r, HttpRequest& apply,
                                                         bool& shared_progress) {
    constexpr bool amplifier = true, drive = true;
    if (!progress_)
        return http_error(404, "not_found");
    if (r.body_view().size() > 512)
        return http_error(413, "resource_body_too_large");
    if (r.header("if-match").empty())
        return http_error(428, "revision_required");
    if (r.header("if-match") != revision())
        return http_error(412, "revision_conflict");
    const auto root = json::parse(r.body_view());
    if (!root ||
        application::validate_envelope(*root,
                                       amplifier ? "progress"
                                       : drive   ? "progress"
                                                 : "progress",
                                       "application", device_, service_.status().boot_id) !=
            application::Envelope::Valid ||
        !json::fields(*root->get("application"), {"draft_revision", "domain"}) ||
        root->get("application")->get("domain")->type() != '"' ||
        root->get("application")->get("draft_revision")->type() != '"' ||
        root->get("application")->get("draft_revision")->string() !=
            std::to_string(progress_->sequence()) ||
        !progress_->sequence())
        return http_error(400, "invalid_progress_application");
    const auto requested_domain = root->get("application")->get("domain")->string();
    auto applied = saved_settings();
    if (consumer_runtime_ && consumer_runtime_->network_profile() && applied &&
        (!applied->callsign.empty() || !applied->locator.empty()))
        applied.reset();
    auto candidate = progress_->candidate(
        requested_domain == "drive" ? std::optional{drive_baseline()} : applied,
        requested_domain, drive, amplifier);
    if (!candidate)
        return http_error(409, "incomplete_progress");
    const auto domain = root->get("application")->get("domain")->string();
    if (!amplifier && progress_->amplifier_view_required() &&
        (domain == "radio" || domain == "all"))
        return http_error(409, "amplifier_view_required");
    if (domain == "drive") {
        apply = r;
        apply.method = "PUT";
        apply.path = "/api/control/v1/gpio-drive";
        apply.body = "{\"schema\":\"gpio-drive\",\"target\":" +
                     application::target(device_, service_.status().boot_id) +
                     ",\"gpio_drive_ma\":" + std::to_string(candidate->gpio_drive_ma) + "}";
        apply.buffered_body.reset();
        apply.selected_body = {};
        return {};
    }
    // Re-enter complete idle/profile/encoding/restart authority. The scheduler
    // and legacy CONFIG/PUT never read this draft or implicitly promote it.
    apply = r;
    apply.method = "PUT";
    apply.path = "/api/control/v1/config";
    auto& compatible = *candidate;
    // A draft can outlive Stop, including across boots. Only an explicit
    // enable request against the applied configuration can restore permission.
    if (store_.signal_layout() && compatible.enabled &&
        (!store_.config() || !store_.config()->enabled))
        return http_error(409, "apply_disabled_first");
    // Progress has no calibration authority. The synthesized config PUT
    // preserves these omitted settings through the central config merger.
    compatible.manual_correction_ppb = 0;
    compatible.ntp_rf_calibration = false;
    compatible.wspr_dial_frequency_hz.reset();
    compatible.ntp_timeout_s = standalone::default_ntp_timeout_s;
    compatible.amplifier_timing = {};
    apply.body = standalone::serialize_config(compatible, true);
    const auto storage_version = apply.body.find("\"version\":");
    if (storage_version != std::string::npos)
        apply.body.erase(storage_version,
                         apply.body.find(',', storage_version) - storage_version + 1);
    apply.buffered_body.reset();
    apply.selected_body = {};
    // The synthesized full config includes inherited fields. Only the
    // requested draft can supply plan intent, except initial commissioning.
    const bool commissioning = (requested_domain == "station" || requested_domain == "all") &&
                               !store_.cw_selected() && !store_.can_select("wspr");
    const bool plan = (requested_domain == "radio" || requested_domain == "all") &&
                      progress_->has_wspr_plan();
    shared_progress = !commissioning && !plan;
    return {};
}

HttpResponse BrowserApi::handle_current(const HttpRequest& r, std::string_view principal,
                                        std::string_view authority, std::uint64_t transaction,
                                        ManagementCarrier carrier,
                                        const application::TestToneAuthority* tone_authority) {
    if (auto error = admission_error(r, principal, authority, carrier))
        return std::move(*error);
    // A draft Apply and a drive-only config patch each synthesize one PUT.
    // Unwind the originating handler before rechecking admission and writing.
    HttpRequest apply;
    ControlStringWiper wipe_payload(apply.body);
    const bool progress = r.path == "/api/control/v1/progress/apply" && r.method == "POST";
    bool shared_progress = false;
    if (progress) {
        if (auto error = prepare_progress(r, apply, shared_progress))
            return std::move(*error);
    } else {
        auto result = handle_resource(r, principal, transaction, carrier, tone_authority, false, &apply);
        if (result.status != 200 || apply.path.empty())
            return result;
    }
    if (auto error = admission_error(apply, principal, authority, carrier))
        return std::move(*error);
    auto result = handle_resource(apply, principal, transaction, carrier, tone_authority,
                                  shared_progress, nullptr);
    if (result.status != 200 || apply.path != "/api/control/v1/gpio-drive")
        return result;
    if (progress)
        return progress_readback(false, true, true);
    result = config();
    result.body.pop_back();
    result.body += std::string(",\"reboot_required\":") +
                   (scheduler_.reboot_required() ? "true}" : "false}");
    return result;
}

HttpResponse BrowserApi::handle_resource(const HttpRequest& r, std::string_view principal,
                                         std::uint64_t transaction, ManagementCarrier carrier,
                                         const application::TestToneAuthority* tone_authority,
                                         bool shared_progress, HttpRequest* drive_update) {
    const bool local_usb = carrier == ManagementCarrier::UsbPhysical;
    if (r.path.starts_with("/api/control/v1/test-tone/")) {
        application::TestToneAuthority authenticated;
        if (carrier == ManagementCarrier::UsbPhysical)
            authenticated = {application::TestToneAuthority::Scope::Usb, "usb-physical", 0, 0};
        else if (carrier == ManagementCarrier::EngineeringField && tone_authority &&
                 tone_authority->scope == application::TestToneAuthority::Scope::Field &&
                 tone_authority->credential_epoch)
            authenticated = *tone_authority;
        else if (carrier == ManagementCarrier::EngineeringStation)
            authenticated = {application::TestToneAuthority::Scope::Engineering,
                             std::string(principal), 0, 0};
        else if ((carrier == ManagementCarrier::ConsumerStation ||
                  carrier == ManagementCarrier::ConsumerAp) &&
                 tone_authority &&
                 tone_authority->scope == application::TestToneAuthority::Scope::Consumer)
            authenticated = *tone_authority;
        if (!authenticated.valid())
            return http_error(403, "test_tone_authority_required");
        return test_tone_resource(r, authenticated);
    }
    if (r.path == "/api/control/v1/udp-logging" ||
        r.path == "/api/control/v1/udp-logging/capabilities" ||
        r.path == "/api/control/v1/udp-logging/test" ||
        r.path == "/api/control/v1/udp-logging/test/capabilities")
        return udp_logging_resource(r);
    if (r.path == "/api/control/v1/logging")
        return logging_resource(r);
    if (r.path == "/api/control/v1/message-schedule" ||
        r.path == "/api/control/v1/message-schedule/pause")
        return message_schedule_resource(r);
    if (r.path == "/api/control/v1/schedules/stop")
        return schedule_stop_resource(r);
    if (local_usb && local_settings_ && r.path == "/api/usb/v1/wifi") {
        if (!local_settings_->healthy())
            return http_error(503, "storage_fault");
        if (r.method == "GET") {
            auto result = ok(local_settings_->wifi_readback(service_.status().boot_id));
            result.etag = revision();
            return result;
        }
        if (r.method != "PUT" && r.method != "DELETE")
            return http_error(404, "not_found");
        if (r.body_view().size() > 1024)
            return http_error(413, "resource_body_too_large");
        if (r.header("if-match").empty())
            return http_error(428, "revision_required");
        if (r.header("if-match") != revision())
            return http_error(412, "revision_conflict");
        if (!scheduler_.idle() || pending_transaction_)
            return http_error(409, "busy");
        const auto root = json::parse(r.body_view());
        if (!root)
            return http_error(400, "invalid_json");
        const auto envelope = application::validate_envelope(*root, "wifi", "wifi", device_,
                                                             service_.status().boot_id);
        if (envelope != application::Envelope::Valid)
            return http_error(envelope == application::Envelope::TargetMismatch ? 409 : 400,
                              envelope == application::Envelope::TargetMismatch
                                  ? "target_mismatch"
                                  : "invalid_resource");
        const auto wifi = *root->get("wifi");
        if ((r.method == "DELETE") != (wifi.raw == "null"))
            return http_error(400, "invalid_wifi");
        const auto error = local_settings_->wifi_save(wifi);
        if (!error.empty())
            return http_error(error == "invalid_wifi" || error == "password_required" ? 400 : 503,
                              error);
        scheduler_.require_network_restart();
        auto result = ok(local_settings_->wifi_readback(service_.status().boot_id));
        result.etag = revision();
        return result;
    }
    if (r.method == "GET") {
        if (auto asset = web_asset(r.path)) {
            // Generated assets live in flash for the process lifetime. Stream
            // the immutable bytes directly rather than copying a full page
            // into heap while execution and RF state are resident. Preserve bounded
            // transport/header scratch plus the independent authority reserve.
            if (!memory_admitted(4096))
                return http_error(503, "resource_exhausted");
            return {200, {}, std::string(asset->type), {}, {}, asset->body, asset->parts};
        }
        if (r.path == "/api/control/v1/management")
            return ok(
                management_contract(management_, carrier, device_, service_.status().boot_id));
        if (r.path == "/api/control/v1/capabilities") {
            if (!memory_admitted(application::max_capabilities_bytes))
                return http_error(503, "resource_exhausted");
            const auto descriptor = [](std::string_view name) {
                return std::string(control_descriptor(name));
            };
            const auto resources = descriptor("application_resources");
            auto message = descriptor("message_schedule");
            message.pop_back();
            message += ",\"preparation_lead_ns\":" +
                       json::quote(std::to_string(scheduler_.message_lead_ns())) + "}";
            const auto execution = application::execution_capabilities(service_.config());
            const auto tone = test_tone_capability();
            const auto amplifier = application::amplifier_capabilities(
                service_.config().capability_engine == "pio-dma-gp2" ||
                service_.config().capability_engine == "si5351-engineering" ||
                service_.config().capability_engine == "si5351");
            const auto features =
                ",\"features\":{\"config\":true,\"schedules\":true,\"network\":true,"
                "\"application\":true,\"station\":true,\"hardware\":true,\"consumer_setup_"
                "identity\":" +
                std::string(consumer_runtime_ && (consumer_runtime_->consumer_profile() ||
                                                  consumer_runtime_->network_profile())
                                ? "true"
                                : "false") +
                ",\"station_live_apply\":" +
                std::string(consumer_runtime_ && consumer_runtime_->consumer_profile() &&
                                    local_settings_ && station_baseline()
                                ? "true"
                                : "false") +
                ",\"softap\":true,\"ble\":true,\"restart\":" + (restart_ ? "true" : "false") + "}";
            const auto connections = ",\"active_execution_connections\":" +
                                     std::string(active_job_connections_ ? "true" : "false");
            auto result = ok_parts(
                {"{\"execution\":",
                 execution,
                 ",\"logging\":",
                 control_descriptor("logging"),
                 consumer_runtime_ ? ",\"field_access\":" : "",
                 consumer_runtime_ ? control_descriptor("field_access") : "",
                 ",\"ntp_observations\":",
                 control_descriptor("ntp_observations"),
                 ",\"standalone_frequency\":",
                 control_descriptor("standalone_frequency"),
                 ",\"rf_calibration\":",
                 control_descriptor("rf_calibration"),
                 ",\"filter_selector\":",
                 control_descriptor("filter_selector"),
                 ",\"amplifier_timing\":",
                 control_descriptor("amplifier_timing"),
                 ",\"gpio_drive\":",
                 control_descriptor("gpio_drive"),
                 ",\"si5351\":",
                 control_descriptor("si5351"),
                 ",\"gray_line\":",
                 control_descriptor("gray_line"),
                 ",\"solar\":", control_descriptor("solar"),
                 ",\"gps\":",
                 control_descriptor("gps"),
                 carrier != ManagementCarrier::EngineeringField ? ",\"operations_status\":" : "",
                 carrier != ManagementCarrier::EngineeringField
                     ? control_descriptor("operations_status")
                     : "",
                 ",\"amplifier_enable\":",
                 amplifier,
                 ",\"message_limits\":{\"max_characters\":32,\"tail_"
                 "ns\":\"1000\",\"max_repeat_count\":512,\"modes\":[\"qrss\",\"fskcw\",\"dfcw\"]}",
                 ",\"message_schedule\":",
                 message,
                 ",\"test_tone\":",
                 tone,
                 ",\"schedule_stop\":",
                 control_descriptor("schedule_stop"),
                 features,
                 ",\"application_resources\":",
                 resources,
                 ",\"configuration_updates\":",
                 control_descriptor("configuration_updates"),
                 ",\"management_carriers\":",
                 control_descriptor("management_carriers"),
                 connections,
                 progress_ ? ",\"saved_progress\":" : "",
                 progress_ ? control_descriptor("saved_progress") : "",
                 ",\"max_network_connections\":2,\"max_pending_"
                 "connections\":1,\"max_handshakes\":1,\"max_body_bytes\":32768}"});
            if (result.body_size() > application::max_capabilities_bytes)
                return http_error(503, "capabilities_too_large");
            return result;
        }
        if (r.path == "/api/control/v1/operations") {
            if (carrier == ManagementCarrier::EngineeringField)
                return http_error(403, "operation_not_permitted");
            const auto observed = service_.status(false);
            const auto next = scheduler_.next_wspr_start();
            auto result =
                ok("{\"schema\":\"operations\",\"target\":" +
                   application::target(device_, observed.boot_id) + ",\"job\":" +
                   status_json(observed) + ",\"accepted\":" + service_.presentation_json() +
                   ",\"standalone\":" + scheduler_.status(&observed) + ",\"message_schedule\":" +
                   scheduler_.message_status() + ",\"next_wspr_start_utc_ns\":" +
                   (next ? json::quote(std::to_string(*next)) : "null") +
                   ",\"correction\":" + service_.calibration_status() + ",\"reset_allowed\":" +
                   (restart_ && restart_safe() && !pending_transaction_ ? "true" : "false") +
                   ",\"network\":" + network_.operations_status() + ",\"transport\":null}");
            result.etag = revision();
            return result;
        }
        if (r.path == "/api/control/v1/status")
            return ok("{\"job\":" + status_json(service_.status()) + ",\"standalone\":" +
                      scheduler_.status() + ",\"network\":" + network_.operations_status() +
                      ",\"transport\":" + (transport_ ? transport_(transport_context_) : "null") +
                      "}");
        if (r.path == "/api/control/v1/ntp-observations") {
            const auto clock = service_.clock_snapshot();
            const auto active =
                time_arbiter_ ? time_arbiter_->status() : time::ControllerTimeStatus{};
            const char* sources[] = {"none", "sntp", "controller", "browser", "gps", "disagreement"};
            return ok(
                "{\"schema\":\"ntp-observations\",\"target\":" +
                application::target(device_, service_.status().boot_id) +
                ",\"firmware\":" + json::quote(firmware_) +
                ",\"active_source\":" + json::quote(sources[static_cast<unsigned>(active.source)]) +
                ",\"source_disagreement\":" + (active.disagreement ? "true" : "false") +
                ",\"source_revision\":" + json::quote(source_revision_) +
                ",\"nominal_sample_hz\":" + std::to_string(nominal_sample_hz_) +
                ",\"image_hash_binding\":\"external_manifest\"" + ",\"clock_generation\":\"" +
                std::to_string(clock.model_generation) +
                "\",\"utc_rate_ppb\":" + std::to_string(clock.rate_ppb) + ",\"sync_age_ns\":\"" +
                std::to_string(clock.sync_age_ns) + "\",\"network\":" + network_.status() + "}");
        }
        if (r.path == "/api/control/v1/rf-calibration")
            return rf_calibration();
        if (r.path == "/api/control/v1/standalone-frequency")
            return standalone_frequency();
        if (r.path == "/api/control/v1/amplifier-timing")
            return amplifier_timing();
        if (r.path == "/api/control/v1/filter-selector")
            return filter_selector();
        if (r.path == "/api/control/v1/gpio-drive")
            return gpio_drive();
        if (r.path == "/api/control/v1/si5351")
            return si5351();
        if (r.path == "/api/control/v1/solar")
            return solar();
        if (r.path == "/api/control/v1/gray-line")
            return gray_line();
        if (r.path == "/api/control/v1/gps")
            return gps();
        if (r.path == "/api/control/v1/ntp-timeout")
            return ntp_timeout();
        if (r.path == "/api/control/v1/config")
            return config();
        if (r.path == "/api/control/v1/hardware")
            return hardware_config();
        if (r.path == "/api/control/v1/application")
            return application_config();
        if (r.path == "/api/control/v1/progress")
            return progress_readback(false, true, true);
        if (r.path == "/api/control/v1/station")
            return station_config();
        if (r.path == "/api/control/v1/pins") {
            return ok("{\"choices\":" + hardware::choices(true) + ",\"active\":" +
                      hardware::serialize_plan(scheduler_.active_pins(), true) + "}");
        }
        if (r.path == "/api/control/v1/network") {
            auto result = ok(network_.status());
            result.etag = revision();
            return result;
        }
        if (r.path == "/api/control/v1/hostname" && hostname_settings_) {
            auto result = ok(hostname_settings_->readback(service_.status().boot_id, local_usb));
            result.etag = revision();
            return result;
        }
        if (r.path == "/api/control/v1/schedules") {
            const auto status = scheduler_.status();
            auto value = json::parse(status);
            auto result = ok("{\"schedules\":" + std::string(value->get("schedules")->raw) + "}");
            result.etag = revision();
            return result;
        }
        return http_error(404, "not_found");
    }
    // Side-effect-free authoritative WSPR planning, under normal carrier auth.
    if (r.path == "/api/control/v1/progress/update" && r.method == "POST")
        return save_progress(r, false, true, true);
    if (r.path == "/api/control/v1/wspr-plan" && r.method == "POST") {
        if (r.body_view().size() > application::max_update_bytes)
            return http_error(413, "resource_body_too_large");
        const auto value = json::parse(r.body_view());
        if (!value || !json::fields(*value, {"callsign", "locator", "power_dbm"}) ||
            value->get("callsign")->type() != '"' || value->get("locator")->type() != '"')
            return http_error(400, "invalid_station");
        const auto power_text = std::string(value->get("power_dbm")->raw);
        if (power_text.empty() || power_text.size() > 2 ||
            power_text.find_first_not_of("0123456789") != std::string::npos)
            return http_error(400, "invalid_station");
        const auto power = value->get("power_dbm")->integer();
        standalone::Config config;
        config.callsign = value->get("callsign")->string();
        config.locator = value->get("locator")->string();
        config.power_dbm = static_cast<unsigned>(power);
        if (const auto saved = saved_settings()) config.gps = saved->gps;
        const auto station = scheduler_.station_snapshot(config);
        if (!station) return http_error(409, "gps_position_unavailable");
        if (!encoding::valid_station_details(config.callsign, config.locator, config.power_dbm))
            return http_error(400, "invalid_station");
        return ok(application::wspr_plan(*station));
    }
    // Review candidates without changing Store, scheduler, engine or GPIO state.
    if (r.path == "/api/control/v1/pins/validate" && r.method == "POST") {
        const auto plan = hardware::parse_plan(std::string(r.body_view()));
        if (!plan)
            return http_error(400, "invalid_pin_plan");
        return ok(hardware::describe(*plan));
    }
    const bool restart = r.method == "POST" && r.path == "/api/control/v1/restart";
    const bool amplifier_config =
        r.path == "/api/control/v1/config" || r.path == "/api/control/v1/config/update";
    const bool drive_config = amplifier_config;
    const bool calibration_resource = r.path == "/api/control/v1/rf-calibration";
    const bool solar_resource = r.path == "/api/control/v1/solar";
    const bool gray_resource = r.path == "/api/control/v1/gray-line";
    const bool frequency_resource = r.path == "/api/control/v1/standalone-frequency";
    const bool timing_resource = r.path == "/api/control/v1/amplifier-timing";
    const bool filter_resource = r.path == "/api/control/v1/filter-selector";
    const bool drive_resource = r.path == "/api/control/v1/gpio-drive";
    const bool unlimited_ntp_resource = r.path == "/api/control/v1/ntp-timeout";
    const bool ntp_resource = unlimited_ntp_resource;
    const bool extended_config = amplifier_config;
    const bool config_update = r.method == "POST" && r.path == "/api/control/v1/config/update";
    const bool extended_station = r.path == "/api/control/v1/station";
    const bool station_resource = extended_station;
    const bool amplifier_resource = r.path == "/api/control/v1/hardware";
    const bool hardware_resource = amplifier_resource;
    const bool scoped_resource = station_resource || hardware_resource;
    const bool hostname = r.path == "/api/control/v1/hostname" && r.method == "PUT";
    if (!restart && !config_update && !hostname &&
        (r.method != "PUT" ||
         (r.path != "/api/control/v1/config" && !drive_resource && !timing_resource &&
          !filter_resource && !calibration_resource && !frequency_resource && !gray_resource && !solar_resource &&
          !ntp_resource && r.path != "/api/control/v1/schedules" &&
          r.path != "/api/control/v1/network" && !scoped_resource)))
        return http_error(404, "not_found");
    if ((scoped_resource || timing_resource || drive_resource || calibration_resource ||
         frequency_resource || gray_resource || ntp_resource) &&
        r.body_view().size() > application::max_update_bytes)
        return http_error(413, "resource_body_too_large");
    if (config_update && r.body_view().size() > application::max_config_update_bytes)
        return http_error(413, "resource_body_too_large");
    if ((r.path == "/api/control/v1/config") && r.body_view().size() > standalone::max_config_bytes)
        return http_error(400, "invalid_config");
    if (r.header("if-match").empty())
        return http_error(428, "revision_required");
    if (r.header("if-match") != revision())
        return http_error(412, "revision_conflict");
    if (!scheduler_.idle())
        return http_error(409, "busy");
    auto root = json::parse(r.body_view());
    if (!root)
        return http_error(400, "invalid_json");
    if (pending_transaction_)
        return http_error(409, "network_change_pending");
    if (solar_resource)
        return solar_edit(*root);
    if (filter_resource) {
        if (r.body_view().size() > hardware::FilterSettings::maximum_document_bytes + 256)
            return http_error(413, "resource_body_too_large");
        const auto envelope = application::validate_envelope(*root, "filter-selector", "settings",
                                                             device_, service_.status().boot_id);
        if (envelope != application::Envelope::Valid)
            return http_error(envelope == application::Envelope::TargetMismatch ? 409 : 400,
                              "invalid_filter_resource");
        const auto settings = hardware::parse_selector_document(std::string(root->get("settings")->raw));
        if (!settings)
            return http_error(400, "invalid_filter_settings");
        if (const auto error = scheduler_.save_filters(*settings); !error.empty())
            return http_error(error == "storage_fault" || error == "output_disable_failed" ? 503
                              : error == "busy"                                            ? 409
                                                                                           : 400,
                              error);
        return filter_selector();
    }
    if (hostname) {
        if (!hostname_settings_)
            return http_error(404, "not_found");
        if (r.body_view().size() > 512)
            return http_error(413, "resource_body_too_large");
        switch (application::validate_envelope(*root, "hostname", "hostname", device_,
                                               service_.status().boot_id)) {
        case application::Envelope::Invalid:
            return http_error(400, "invalid_resource");
        case application::Envelope::UnsupportedSchema:
            return http_error(400, "unsupported_resource_schema");
        case application::Envelope::TargetMismatch:
            return http_error(409, "target_mismatch");
        case application::Envelope::Valid:
            break;
        }
        const auto field = root->get("hostname");
        if (field->type() != '"' && field->raw != "null")
            return http_error(400, "invalid_hostname");
        if (field->type() == '"' && !canonical_local_hostname(field->string()))
            return http_error(400, "invalid_hostname");
        if (local_usb && local_settings_) {
            const auto error = local_settings_->ensure_local_profile();
            if (!error.empty())
                return http_error(error == "credential_bound_deployment" ? 409 : 503, error);
        }
        const auto error = hostname_settings_->save(
            field->type() == '"' ? std::optional{field->string()} : std::nullopt, local_usb);
        if (!error.empty())
            return http_error(error == "invalid_hostname" ? 400
                              : error == "storage_fault" || error == "hostname_reconcile_required"
                                  ? 503
                                  : 409,
                              error);
        auto result = ok(hostname_settings_->readback(service_.status().boot_id, local_usb));
        result.etag = revision();
        return result;
    }
    if (restart) {
        if (!json::fields(*root, {}))
            return http_error(400, "invalid_restart");
        if (!restart_)
            return http_error(503, "restart_unavailable");
        if (!restart_safe())
            return http_error(409, "restart_blocked");
        pending_restart_ = true;
        pending_transaction_ = transaction;
        ++network_revision_; // Consume the revision; never replay an ambiguous reset.
        auto result = ok("{\"restart_requested\":true}");
        result.status = 202;
        result.etag = revision();
        return result;
    }
    if (r.path == "/api/control/v1/network") {
        if (!json::fields(*root, {"enabled"}) ||
            (root->get("enabled")->raw != "true" && root->get("enabled")->raw != "false"))
            return http_error(400, "invalid_network");
        if (!network_.request_enabled(root->get("enabled")->boolean()))
            return http_error(503, "network_unavailable");
        pending_transaction_ = transaction;
        ++network_revision_;
        auto result = ok(network_.status());
        result.etag = revision();
        return result;
    }
    std::string candidate;
    if (gray_resource) {
        const auto checked = application::validate_envelope(*root, "gray-line", "settings", device_,
                                                            service_.status().boot_id);
        if (checked != application::Envelope::Valid)
            return http_error(checked == application::Envelope::TargetMismatch ? 409 : 400,
                              "invalid_gray_line_resource");
        const auto settings = standalone::parse_gray_line(*root->get("settings"));
        if (!settings)
            return http_error(400, "invalid_gray_line");
        if (!effective_config())
            return http_error(409, "not_configured");
        auto updated = *effective_config();
        updated.gray_line = *settings;
        candidate = standalone::serialize_config(updated);
        // Explicit defaults must replace a previously saved nondefault policy.
        if (updated.gray_line == standalone::GrayLine{}) {
            candidate.pop_back();
            candidate += ",\"gray_line\":" + standalone::serialize_gray_line(*settings) + "}";
        }
    } else if (frequency_resource) {
        const auto checked = application::validate_envelope(
            *root, "standalone-frequency", "frequency_hz", device_, service_.status().boot_id);
        if (checked != application::Envelope::Valid)
            return http_error(checked == application::Envelope::TargetMismatch ? 409 : 400,
                              "invalid_frequency_resource");
        if (!standalone::valid_wspr_frequency_token(*root->get("frequency_hz")))
            return http_error(400, "invalid_wspr_frequency");
        if (!effective_config())
            return http_error(409, "not_configured");
        auto updated = *effective_config();
        if (!updated.wspr_dial_frequency_hz)
            updated.enabled = false; // A first selection cannot resume an inherited schedule.
        updated.wspr_dial_frequency_hz = std::uint32_t(root->get("frequency_hz")->integer());
        if (!standalone::wspr_frequency_allowed(updated, service_.config().minimum_frequency_nhz,
                                                service_.config().maximum_frequency_nhz))
            return http_error(400, "frequency_not_allowed");
        candidate = standalone::serialize_config(updated);
    } else if (calibration_resource) {
        if (scheduler_.active_pins().engine != hardware::PinPlan::Engine::Direct)
            return http_error(409, "inactive_direct_engine");
        const auto checked = application::validate_envelope(*root, "rf-calibration", "calibration",
                                                            device_, service_.status().boot_id);
        if (checked != application::Envelope::Valid)
            return http_error(checked == application::Envelope::TargetMismatch ? 409 : 400,
                              "invalid_calibration_resource");
        const auto value = *root->get("calibration");
        if (!json::fields(value, {"manual_ppm", "mode"}) ||
            value.get("manual_ppm")->type() != '\"' || value.get("mode")->type() != '\"')
            return http_error(400, "invalid_calibration");
        const auto ppb = rf::parse_ppm(value.get("manual_ppm")->string());
        const auto mode = value.get("mode")->string();
        if (!ppb || (mode != "manual" && mode != "ntp"))
            return http_error(400, "invalid_calibration");
        if (mode == "ntp")
            return http_error(400, "ntp_rf_rejected");
        if (!effective_config())
            return http_error(409, "not_configured");
        auto updated = *effective_config();
        // Explicit fields distinguish a deliberate zero/manual from omission.
        updated.manual_correction_ppb = 0;
        updated.ntp_rf_calibration = false;
        candidate = standalone::serialize_config(updated);
        candidate.pop_back();
        candidate +=
            ",\"manual_correction_ppb\":" + std::to_string(*ppb) + ",\"ntp_rf_calibration\":false}";
    } else if (timing_resource) {
        const auto checked = application::validate_envelope(*root, "amplifier-timing", "timing",
                                                            device_, service_.status().boot_id);
        if (checked != application::Envelope::Valid)
            return http_error(checked == application::Envelope::TargetMismatch ? 409 : 400,
                              "invalid_amplifier_timing_resource");
        const auto value = *root->get("timing");
        if (!json::fields(value, {"lead_ms", "tail_ms"}))
            return http_error(400, "invalid_amplifier_timing");
        for (const auto key : {"lead_ms", "tail_ms"}) {
            const auto v = *value.get(key);
            if (v.type() < '0' || v.type() > '9' || v.raw.size() > 4 ||
                std::to_string(v.integer()) != v.raw ||
                v.integer() > int(rf::AmplifierTiming::maximum_ms))
                return http_error(400, "invalid_amplifier_timing");
        }
        if (!effective_config())
            return http_error(409, "not_configured");
        auto updated = *effective_config();
        updated.amplifier_timing = {unsigned(value.get("lead_ms")->integer()),
                                    unsigned(value.get("tail_ms")->integer())};
        candidate = standalone::serialize_config(updated);
        if (updated.amplifier_timing == rf::AmplifierTiming{}) {
            candidate.pop_back();
            candidate += ",\"amplifier_timing\":{\"lead_ms\":200,\"tail_ms\":200}}";
        }
    } else if (ntp_resource) {
        const auto checked = application::validate_envelope(
            *root, unlimited_ntp_resource ? "ntp-timeout" : "ntp-timeout", "timeout_s", device_,
            service_.status().boot_id);
        if (checked != application::Envelope::Valid)
            return http_error(checked == application::Envelope::TargetMismatch ? 409 : 400,
                              "invalid_ntp_timeout_resource");
        if (!standalone::valid_ntp_timeout_token(*root->get("timeout_s"), unlimited_ntp_resource))
            return http_error(400, "invalid_ntp_timeout");
        if (!unlimited_ntp_resource && scheduler_.active_ntp_timeout_s() == 0)
            return http_error(409, "ntp_timeout_version_required");
        if (!effective_config())
            return http_error(409, "not_configured");
        auto updated = *effective_config();
        updated.ntp_timeout_s = unsigned(root->get("timeout_s")->integer());
        candidate = standalone::serialize_config(updated);
        if (updated.ntp_timeout_s == standalone::default_ntp_timeout_s) {
            candidate.pop_back();
            candidate += ",\"ntp_timeout_s\":" + std::to_string(updated.ntp_timeout_s) + "}";
        }
    } else if (drive_resource) {
        if (scheduler_.active_pins().engine != hardware::PinPlan::Engine::Direct)
            return http_error(409, "inactive_direct_engine");
        const auto checked = application::validate_envelope(*root, "gpio-drive", "gpio_drive_ma",
                                                            device_, service_.status().boot_id);
        if (checked != application::Envelope::Valid)
            return http_error(checked == application::Envelope::TargetMismatch ? 409 : 400,
                              "invalid_drive_resource");
        if (!standalone::valid_gpio_drive_token(*root->get("gpio_drive_ma")))
            return http_error(400, "invalid_gpio_drive");
        if (!store_.healthy() || (consumer_runtime_ && consumer_runtime_->source() ==
                                                           provisioning::RuntimeSource::Fault))
            return http_error(503, "storage_fault");
        auto updated = drive_baseline();
        updated.gpio_drive_ma = unsigned(root->get("gpio_drive_ma")->integer());
        candidate = standalone::serialize_config(updated);
    } else if (scoped_resource) {
        const auto field = station_resource ? "station" : "pins";
        const auto schema = station_resource
                                ? (extended_station ? "station" : application::station_schema)
                            : amplifier_resource ? "hardware"
                                                 : application::hardware_schema;
        switch (application::validate_envelope(*root, schema, field, device_,
                                               service_.status().boot_id)) {
        case application::Envelope::Invalid:
            return http_error(400, "invalid_resource");
        case application::Envelope::UnsupportedSchema:
            return http_error(400, "unsupported_resource_schema");
        case application::Envelope::TargetMismatch:
            return http_error(409, "target_mismatch");
        case application::Envelope::Valid:
            break;
        }
        if (!store_.healthy())
            return http_error(503, "storage_fault");
        const auto applied = station_resource ? station_baseline() : effective_config();
        if (!store_.config() || !applied)
            return http_error(409, "not_configured");
        auto updated = *applied;
        if (hardware_resource) {
            if (!amplifier_resource && hardware::requires_amplifier_view(updated.pins))
                return http_error(409, "amplifier_view_required");
            const auto pins = hardware::parse_plan(std::string(root->get(field)->raw));
            if (!pins)
                return http_error(400, "invalid_pin_plan");
            if (!amplifier_resource && (hardware::requires_amplifier_view(*pins) ||
                                        root->get(field)->get("amplifier_active_high")))
                return http_error(400, "unsupported_pin_adapter");
            if (!hardware::validate(*pins).valid())
                return {400, hardware::describe(*pins), "application/json", {}};
            if (!hardware::operational(*pins))
                return http_error(400, "unsupported_pin_adapter");
            updated.pins = *pins;
            if (!amplifier_resource)
                updated.pins.amplifier = applied->pins.amplifier;
            if (!root->get(field)->get("amplifier_active_high"))
                updated.pins.amplifier_active_high = applied->pins.amplifier_active_high;
        }
        candidate = standalone::serialize_config(updated);
        if (station_resource) {
            const auto current = json::parse(candidate);
            const auto station = current->get("station")->raw;
            candidate.replace(station.offset(), station.size(), std::string(root->get(field)->raw));
        }
    } else if (r.path == "/api/control/v1/config" || drive_config || config_update) {
        if (!store_.healthy())
            return http_error(503, "storage_fault");
        auto supplied = *root;
        auto mode = application::ConfigWrite::Legacy;
        if (config_update) {
            switch (application::validate_config_update(*root, device_, service_.status().boot_id,
                                                        drive_config, amplifier_config)) {
            case application::Envelope::Invalid:
                return http_error(400, "invalid_resource");
            case application::Envelope::UnsupportedSchema:
                return http_error(400, "unsupported_resource_schema");
            case application::Envelope::TargetMismatch:
                return http_error(409, "target_mismatch");
            case application::Envelope::Valid:
                break;
            }
            supplied = *root->get("config");
            // A Si5351 hardware patch can use persisted settings without
            // granting an absent WSPR station any execution authority.
            const bool synthesis_settings = supplied.get("si5351") && saved_settings() &&
                                            json::fields(supplied, {}, {"pins", "si5351"});
            const bool station_patch = json::fields(supplied, {"station"}) && station_baseline();
            mode = effective_config() || synthesis_settings || station_patch
                       ? application::ConfigWrite::Merge
                       : application::ConfigWrite::Legacy;
        }
        if (config_update && json::fields(supplied, {"gpio_drive_ma"})) {
            if (!drive_update)
                return http_error(400, "invalid_drive_resource");
            auto& apply = *drive_update;
            apply = r;
            apply.method = "PUT";
            apply.path = "/api/control/v1/gpio-drive";
            apply.body = "{\"schema\":\"gpio-drive\",\"target\":" +
                         application::target(device_, service_.status().boot_id) +
                         ",\"gpio_drive_ma\":" + std::string(supplied.get("gpio_drive_ma")->raw) +
                         "}";
            apply.buffered_body.reset();
            apply.selected_body = {};
            return {};
        }
        auto wifi = supplied.get("wifi");
        auto password = wifi ? wifi->get("password") : std::nullopt;
        const auto current_config = effective_config();
        if (password && password->raw == "null" && !current_config)
            return http_error(400, "password_required");
        const auto built = application::config_candidate(supplied, saved_settings(), mode,
                                                         drive_config, amplifier_config);
        if (!built)
            return http_error(400, "invalid_config");
        candidate = *built;
    } else {
        const auto applied = effective_config();
        if (!store_.config() || !applied || !json::fields(*root, {"schedules"}))
            return http_error(400, "invalid_schedules");
        candidate = standalone::serialize_config(*applied);
        auto current = json::parse(candidate);
        auto schedules = current->get("schedules")->raw;
        candidate.replace(schedules.offset(), schedules.size(),
                          static_cast<std::string>(root->get("schedules")->raw));
    }
    if (const auto config_root = json::parse(candidate)) {
        if (const auto pins = config_root->get("pins")) {
            auto plan = hardware::parse_plan(std::string(pins->raw));
            if (!plan)
                return http_error(400, "invalid_pin_plan");
            if (!hardware::validate(*plan).valid())
                return {400, hardware::describe(*plan), "application/json", {}};
            if (!hardware::operational(*plan))
                return http_error(400, "unsupported_pin_adapter");
        }
    }
    const auto validated = standalone::parse_config(candidate);
    if (!validated)
        return http_error(400, "invalid_config");
    if (!standalone::gray_line_frequency_update_allowed(
            *validated, store_.config() ? &*store_.config() : nullptr,
            service_.config().minimum_frequency_nhz, service_.config().maximum_frequency_nhz))
        return http_error(400, "frequency_not_allowed");
    if (const auto conflict = standalone::validate_rf_configuration(*validated, store_.filters());
        !conflict.empty())
        return http_error(400, conflict);
    if (!store_.config_fits(*validated))
        return http_error(413, "saved_settings_too_large");
    // Only a closed hardware patch can preserve an existing recurrence whose
    // prerequisites are absent (for example a legacy enabled schedule without
    // a dial). Validate the entire hardware candidate; never activate recurrence.
    const auto existing = effective_config();
    const bool synthesis_settings = config_update && root->get("config")->get("si5351") &&
                                    json::fields(*root->get("config"), {}, {"pins", "si5351"});
    const auto hardware_existing = existing             ? existing
                                   : synthesis_settings ? saved_settings()
                                                        : std::nullopt;
    const bool hardware_write =
        store_.config() && hardware_existing &&
        (hardware_resource ||
         (config_update && json::fields(*root->get("config"), {}, {"pins", "si5351", "gps"})));
    if (hardware_write) {
        auto unchanged = *validated;
        unchanged.pins = hardware_existing->pins;
        unchanged.si5351 = hardware_existing->si5351;
        unchanged.gps = hardware_existing->gps;
        if (unchanged != *hardware_existing)
            return http_error(400, "invalid_hardware_update");
    }
    if (!hardware_write && !drive_resource && validated->enabled &&
        scheduler_.message_recovery_required())
        return http_error(409, "message_recovery_required");
    if (!hardware_write && !drive_resource && validated->enabled && store_.message_schedule() &&
        store_.message_schedule()->enabled)
        return http_error(409, "message_schedule_enabled");
    if (!hardware_write && !drive_resource && validated->enabled &&
        !store_.solar() && !validated->wspr_dial_frequency_hz)
        return http_error(400, "standalone_frequency_required");
    const bool absent_station = validated->callsign.empty() && validated->locator.empty();
    if (!drive_resource && absent_station &&
        (station_resource || (config_update && root->get("config")->get("station")) ||
         r.path == "/api/control/v1/config"))
        return http_error(400, "invalid_station");
    const bool station_changed =
        !drive_resource && ((!existing && !absent_station) ||
                            (existing && (existing->callsign != validated->callsign ||
                                          existing->locator != validated->locator ||
                                          existing->power_dbm != validated->power_dbm)));
    if (station_changed &&
        !encoding::wspr_plan(validated->callsign, validated->locator, validated->power_dbm))
        return http_error(400, "unsupported_station_encoding");
    if (station_changed && !extended_config && !extended_station &&
        !encoding::wspr_type1_from_station(validated->callsign, validated->locator,
                                           validated->power_dbm))
        return http_error(400, "unsupported_station_encoding");
    if (!drive_resource && local_usb && local_settings_ && consumer_runtime_ &&
        !consumer_runtime_->profile() &&
        consumer_runtime_->source() != provisioning::RuntimeSource::Factory) {
        // Do not create a blank USB profile only to refuse the station write
        // because its retained network differs from that new profile.
        if (station_changed && !consumer_runtime_->consumer_profile() &&
            !consumer_runtime_->network_profile() &&
            (!validated->ssid.empty() || !validated->password.empty() ||
             validated->ntp_ipv4 != standalone::default_time_server))
            return http_error(409, "use_usb_wifi_resource");
        const auto error = local_settings_->ensure_local_profile();
        if (!error.empty())
            return http_error(503, error);
    }
    const bool consumer_station_write =
        (carrier == ManagementCarrier::ConsumerStation ||
         carrier == ManagementCarrier::ConsumerAp) &&
        consumer_runtime_ && consumer_runtime_->consumer_profile() && local_settings_;
    if (consumer_station_write && station_changed && !existing) {
        // First Apply may set only the identity. The progress endpoint re-enters
        // here with a full config, so check inherited fields after merging.
        auto baseline = station_baseline();
        if (!baseline || validated->enabled)
            return http_error(409, "consumer_setup_identity_required");
        baseline->callsign = validated->callsign;
        baseline->locator = validated->locator;
        baseline->power_dbm = validated->power_dbm;
        if (*baseline != *validated)
            return http_error(409, "consumer_setup_identity_required");
    }
    if (!local_usb && !consumer_station_write && station_changed && consumer_runtime_ &&
        (consumer_runtime_->consumer_profile() || consumer_runtime_->network_profile()))
        return http_error(409, "consumer_setup_identity_required");
    if ((local_usb || consumer_station_write) && local_settings_ && consumer_runtime_ &&
        consumer_runtime_->consumer_profile() && station_changed) {
        // Network credentials use the explicit USB Wi-Fi resource, so station
        // promotion cannot silently overwrite the profile-owned network.
        const auto* profile = consumer_runtime_->consumer_profile();
        if (validated->ssid != profile->ssid || validated->password != profile->password ||
            validated->ntp_ipv4 != profile->time_server)
            return http_error(409, local_usb ? "use_usb_wifi_resource"
                                             : "consumer_setup_identity_required");
        const auto error = local_settings_->station_save(*validated);
        if (!error.empty())
            return http_error(503, error);
    }
    if (consumer_runtime_ && consumer_runtime_->consumer_profile()) {
        const auto effective = consumer_runtime_->overlay(*validated);
        if (!effective || effective->ssid != validated->ssid ||
            effective->password != validated->password ||
            effective->ntp_ipv4 != validated->ntp_ipv4 ||
            effective->callsign != validated->callsign ||
            effective->locator != validated->locator ||
            effective->power_dbm != validated->power_dbm)
            return http_error(409, "consumer_setup_identity_required");
    }
    if (station_resource &&
        (extended_station
             ? !encoding::wspr_plan(validated->callsign, validated->locator, validated->power_dbm)
             : !encoding::wspr_type1_from_station(validated->callsign, validated->locator,
                                                  validated->power_dbm)))
        return http_error(400, "unsupported_station_encoding");
    if (store_.solar() && existing &&
        (validated->wspr_dial_frequency_hz != existing->wspr_dial_frequency_hz ||
         validated->gray_line != existing->gray_line ||
         validated->gps.value_or(hardware::GpsSettings{}).daylight !=
             existing->gps.value_or(hardware::GpsSettings{}).daylight))
        return http_error(409, "use_solar_settings");
    // Only a complete plan or an explicit recurrence edit applies WSPR.
    // All other resources, including new ones, preserve the selected profile.
    const bool apply_wspr =
        (r.path == "/api/control/v1/config" && !shared_progress) ||
        r.path == "/api/control/v1/schedules" ||
        (config_update && (root->get("config")->get("schedules") ||
                           root->get("config")->get("expires_utc_s")));
    using Purpose = standalone::Scheduler::ConfigPurpose;
    auto response = scheduler_.command(
        "CONFIG " + candidate, drive_resource   ? Purpose::Drive
                               : hardware_write ? Purpose::Hardware
                               : apply_wspr     ? Purpose::ApplyWspr
                                                : Purpose::Shared);
    auto value = json::parse(response);
    if (!value || value->get("ok")->raw != "true") {
        if (value && value->get("error") &&
            value->get("error")->string() == "output_disable_failed")
            return http_error(503, "output_disable_failed");
        return http_error(503, "storage_fault");
    }
    ++network_revision_; // Consume even an effective no-op without rewriting flash.
    if (config_update && root->get("config")->get("enabled") &&
        root->get("config")->get("enabled")->raw == "true")
        scheduler_.resume_wspr_schedule();
    if (calibration_resource)
        return rf_calibration();
    if (gray_resource)
        return gray_line();
    if (frequency_resource)
        return standalone_frequency();
    if (timing_resource)
        return amplifier_timing();
    if (drive_resource)
        return gpio_drive();
    if (ntp_resource)
        return ntp_timeout();
    if (station_resource)
        return station_config();
    if (hardware_resource)
        return hardware_config();
    auto result = config();
    result.body.pop_back();
    result.body +=
        std::string(",\"reboot_required\":") + (scheduler_.reboot_required() ? "true}" : "false}");
    return result;
}
} // namespace wsprrypico::network
