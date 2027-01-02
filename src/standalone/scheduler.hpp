#pragma once
#include "encoding/wspr.hpp"
#include "standalone/storage.hpp"
#include "rf/job_service.hpp"
#include "rf/feedback_handoff.hpp"
#include "time/gps_calibration.hpp"

namespace wsprrypico::standalone {
class Scheduler {
  public:
    Scheduler(Store& store, execution::JobService& service);
    void poll();
    void cancel_feedback() {
        if (feedback_) feedback_->cancel();
        feedback_ = nullptr;
    }
    void feedback(rf::FeedbackHandoff& owner, rf::FeedbackHandoff::Progress progress) {
        feedback_ = &owner;
        feedback_progress_ = progress;
    }
    void gps_position(std::optional<time::gps::Position> position) { gps_position_ = position; }
    std::optional<Config> station_snapshot(const Config&) const;
    bool idle() const;
    std::uint64_t message_lead_ns() const;
    std::optional<std::uint64_t> next_message_start() const;
    std::string message_status() const;
    std::string gray_line_status() const;
    std::optional<std::uint64_t> next_wspr_start() const;
    bool save_cw_draft(const MessageSchedule& draft);
    bool pause_message();
    std::string_view solar_selection() const;
    // Explicit authenticated native stop: suspend, reconcile scheduler-owned
    // output, then durably disable both schedules. No foreign-owner takeover.
    std::string stop_schedules();
    bool disable_schedules();
    bool disable_pending() const { return disable_pending_; }
    void resume_wspr_schedule() {
        if (native_stop_suspended_ && store_.config() && store_.config()->enabled && idle() && !message_recovery_required()) {
            suspended_ = false;
            native_stop_suspended_ = false;
        }
    }
    bool message_pause_pending() const {
        return message_pause_pending_;
    }
    bool message_recovery_required() const {
        return message_recovery_required_ || (store_.message_in_flight() && !message_job_);
    }
    void message_saved(bool resume = false) {
        message_candidate_.reset();
        message_pause_pending_ = false;
        message_recovery_required_ = false;
        message_error_ = execution::ErrorCode::None;
        if (resume) {
            suspended_ = false;
            native_stop_suspended_ = false;
        }
    }

    bool reset_permitted() const;
    bool suspended() const {
        return suspended_;
    }
    std::size_t last_load_free_before() const {
        return last_load_free_before_;
    }
    std::size_t last_load_free_after() const {
        return last_load_free_after_;
    }
    unsigned last_load_stage() const {
        return last_load_stage_;
    }
    const hardware::PinPlan& active_pins() const {
        return active_pins_;
    }
    const std::optional<hardware::Si5351Settings>& active_si5351() const {
        return active_si5351_;
    }
    const std::optional<hardware::GpsSettings>& active_gps() const { return active_gps_; }
    rf::AmplifierTiming active_amplifier_timing() const {
        return active_amplifier_timing_;
    }
    const hardware::FilterSettings& active_filters() const {
        return active_filters_;
    }
    std::string save_filters(const hardware::FilterSettings&);
    unsigned active_gpio_drive_ma() const {
        return active_gpio_drive_ma_;
    }
    unsigned active_ntp_timeout_s() const {
        return active_ntp_timeout_s_;
    }
    bool reboot_required() const {
        return reboot_required_;
    }
    // An independently committed network profile is a boot snapshot. Keep its
    // restart latch through subsequent Config saves, preserving STOP and pins.
    void require_network_restart() {
        external_network_restart_required_ = true;
        reboot_required_ = true;
    }
    bool hardware_restart_required() const {
        return pin_restart_required_;
    }
    bool boot_configured() const {
        return boot_configured_;
    }
    bool hardware_application_failed() const {
        return hardware_application_failed_;
    }
    // Hardware intent is internal to the validated shared configuration writer.
    // Console CONFIG and all transmission-setting writes retain full prerequisites.
    enum class ConfigPurpose { Shared, Hardware, Drive, ApplyWspr };
    std::string command(std::string_view line, ConfigPurpose purpose = ConfigPurpose::Shared);
    std::string status(const execution::ServiceStatus* observation = nullptr) const;

  private:
    std::uint64_t previous_feedback_slot_ = 0;
    rf::FeedbackHandoff* feedback_ = nullptr;
    rf::FeedbackHandoff::Progress feedback_progress_{};
    std::optional<Period> solar_period(std::uint64_t utc, std::uint64_t raw,
                                       std::string_view* hold = nullptr) const;
    std::optional<DialChoice> solar_choice(std::uint64_t utc, std::uint64_t raw) const;
    void poll_skip();
    bool poll_message();
    bool finish_message_pause();
    bool prepare_frame(const encoding::WsprFrame& frame, std::uint64_t slot,
                       const std::array<std::uint64_t, 4>& tones, execution::NativeFrame context);
    void cancel_pair(execution::ErrorCode reason);
    void poll_pair();
    enum class GraySelection { Ordinary, Morning, Evening, LocationUnavailable, TimeUnavailable };
    GraySelection gray_selection(std::uint64_t utc_ns, std::uint64_t raw_ns) const;
    const GrayLinePeriod* gray_period(GraySelection) const;
    std::optional<encoding::MorseMessage> selected_message(std::uint64_t utc,
                                                           std::uint64_t raw) const;
    bool occurrence_allowed(std::uint64_t first, std::uint64_t last, std::uint64_t raw) const;
    enum class BeaconWindow { Open, Closed, FixUnavailable };
    BeaconWindow beacon_window(std::uint64_t utc_ns, std::uint64_t raw_ns) const;
    bool daylight_allowed(std::uint64_t utc_ns, std::uint64_t raw_ns) const {
        return beacon_window(utc_ns, raw_ns) == BeaconWindow::Open;
    }
    std::optional<std::uint64_t> next_message_candidate(const execution::ClockSnapshot&) const;
    std::optional<time::gps::Position> gps_position_;
    struct Pair {
        encoding::WsprPlan plan;
        std::uint64_t second_slot, config_sequence, renew_at, anchor_utc, anchor_monotonic,
            anchor_uncertainty;
        execution::ClockSnapshot mapping;
        std::array<std::uint64_t, 4> tones;
        execution::NativeFrame context;
        unsigned frame = 0;
    };
    std::optional<Pair> pair_;
    unsigned last_frame_ = 0, last_frame_count_ = 0;
    std::size_t last_load_free_before_ = 0, last_load_free_after_ = 0;
    unsigned last_load_stage_ = 0;
    execution::Response request(std::string_view operation, execution::RequestBody body = {});
    Store& store_;
    execution::JobService& service_;
    std::uint64_t sequence_ = 0;
    execution::ErrorCode last_error_ = execution::ErrorCode::None;
    std::string last_job_;
    // Poll owns the pending occurrence. Status reads cannot re-anchor it.
    std::optional<std::uint64_t> message_candidate_;
    std::uint64_t candidate_revision_ = 0;
    std::optional<std::string> message_job_;
    std::string last_message_job_, last_message_result_;
    bool message_pause_pending_ = false, message_recovery_required_ = false;
    execution::ErrorCode message_error_ = execution::ErrorCode::None;
    bool reboot_required_ = false, suspended_ = false, pin_restart_required_ = false;
    bool disable_pending_ = false;
    bool native_stop_suspended_ = false;
    bool external_network_restart_required_ = false;
    bool boot_configured_ = false;
    bool hardware_application_failed_ = false;
    std::optional<execution::PayloadDigest> active_network_;
    hardware::PinPlan active_pins_ = factory_config().pins;
    std::optional<hardware::Si5351Settings> active_si5351_;
    std::optional<hardware::GpsSettings> active_gps_;
    rf::AmplifierTiming active_amplifier_timing_;
    hardware::FilterSettings active_filters_;
    unsigned active_gpio_drive_ma_ = factory_config().gpio_drive_ma;
    unsigned active_ntp_timeout_s_ = default_ntp_timeout_s;
};
} // namespace wsprrypico::standalone
