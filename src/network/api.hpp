#pragma once
#include "application/test_tone.hpp"
#include "logging/udp_settings.hpp"
#include "network/http.hpp"
#include "network/management.hpp"
#include "provisioning/hostname.hpp"
#include "provisioning/local_settings.hpp"
#include "provisioning/runtime.hpp"
#include "standalone/progress.hpp"
#include "standalone/scheduler.hpp"
#include "time/controller_time.hpp"

namespace wsprrypico::network {
class NetworkControl {
  public:
    virtual ~NetworkControl() = default;
    virtual bool udp_destination_allowed(std::string_view value) const {
        return logging::udp_ipv4(value).has_value();
    }
    virtual std::string status() const = 0;
    virtual std::string operations_status() const {
        return status();
    }
    virtual bool set_enabled(bool enabled) = 0;
    virtual bool request_enabled(bool enabled) {
        return set_enabled(enabled);
    }
    virtual void finish_request(bool) {}
};
class BrowserApi {
  public:
    BrowserApi(execution::JobService& service, standalone::Store& store, standalone::Scheduler& scheduler,
               NetworkControl& network, std::string device, std::string firmware)
        : service_(service), store_(store), scheduler_(scheduler), network_(network),
          device_(std::move(device)), firmware_(std::move(firmware)),
          test_tone_(service, store, scheduler) {}
    HttpResponse handle(const HttpRequest& request, std::string_view principal,
                        std::string_view authority, std::uint64_t transaction = 0,
                        ManagementCarrier carrier = ManagementCarrier::EngineeringStation,
                        const application::TestToneAuthority* tone_authority = nullptr);
    std::string revision() const;
    void test_tone_policy(const standalone::FrequencyPolicyEngine& policy) {
        test_tone_.policy(policy);
    }
    void poll_test_tone() {
        test_tone_.poll();
    }
    void logging_service(logging::Logger& logger) {
        logger_ = &logger;
    }
    void udp_logging_service(logging::UdpStore& store, logging::UdpSender& sender) {
        udp_store_ = &store;
        udp_sender_ = &sender;
    }
    // Small read-only projection for the admitted consumer page before login.
    // No job contents, owner identity, settings, history or transport details.
    HttpResponse public_status();
    void time_source(const time::ControllerTimeArbiter& arbiter) {
        time_arbiter_ = &arbiter;
    }
    void clock_identity(std::string source_revision, std::uint64_t nominal_sample_hz) {
        source_revision_ = std::move(source_revision);
        nominal_sample_hz_ = nominal_sample_hz;
    }
    void progress_settings(standalone::Progress& progress) {
        progress_ = &progress;
        store_.progress(progress);
    }
    HttpResponse progress_readback(bool station_only = false, bool drive = false,
                                   bool amplifier = false) const;
    std::string saved_station_json() const;
    // Called only by the explicitly admitted commissioning adapter. It accepts
    // station fields exclusively and has no application/Config authority.
    HttpResponse save_progress(const HttpRequest& request, bool station_only = false,
                               bool drive = false, bool amplifier = false);
    bool progress_station_matches(std::string_view call, std::string_view locator,
                                  unsigned power) const;
    void management_availability(ManagementAvailability state) {
        management_ = state;
    }
    void consumer_config(provisioning::RuntimeProfile& runtime) {
        consumer_runtime_ = &runtime;
    }
    void hostname_settings(provisioning::HostnameSettings& settings) {
        hostname_settings_ = &settings;
    }
    void local_usb_settings(provisioning::LocalSettings& settings) {
        local_settings_ = &settings;
    }
    void hostname_authority(std::string authority) {
        hostname_authority_ = std::move(authority);
    }
    // All calls are serialized by the application owner. Tokens are never reused.
    bool mutation_pending() const {
        return pending_transaction_.has_value();
    }
    bool access_change_ready() const {
        return scheduler_.idle() && !mutation_pending();
    }
    bool restart_safe() const {
        return scheduler_.idle() && service_.activity().state != execution::State::Loaded &&
               store_.healthy() && !scheduler_.message_pause_pending() &&
               !scheduler_.message_recovery_required();
    }
    void finish_request(std::uint64_t transaction = 0, bool apply = true) {
        if (pending_transaction_ && *pending_transaction_ == transaction) {
            const bool allowed = apply && scheduler_.idle();
            if (pending_restart_) {
                if (allowed && restart_safe() && restart_)
                    (void)restart_(restart_context_);
            } else
                network_.finish_request(allowed);
            pending_transaction_.reset();
            pending_restart_ = false;
        }
    }
    void gpio_drive_observer(int (*observer)()) {
        drive_observer_ = observer;
    }
    void si5351_observer(std::string (*observer)(void*), void* context) {
        si5351_observer_ = observer;
        si5351_context_ = context;
    }
    void gps_observer(std::string (*observer)(void*), void* context) {
        gps_observer_ = observer; gps_context_ = context;
    }
    using Restart = bool (*)(void*);
    void restart_control(Restart callback, void* context) {
        restart_ = callback;
        restart_context_ = context;
    }
    void set_active_job_connections(bool enabled) {
        active_job_connections_ = enabled;
    }
    bool active_job_connections() const {
        return active_job_connections_;
    }
    using TransportStatus = std::string (*)(void*);
    void transport_status(TransportStatus callback, void* context) {
        transport_ = callback;
        transport_context_ = context;
    }

  private:
    std::optional<HttpResponse> admission_error(const HttpRequest&, std::string_view principal,
                                                 std::string_view authority, ManagementCarrier);
    std::optional<HttpResponse> prepare_progress(const HttpRequest&, HttpRequest& apply,
                                                  bool& shared_progress);
    HttpResponse handle_current(const HttpRequest&, std::string_view principal,
                                std::string_view authority, std::uint64_t transaction,
                                ManagementCarrier carrier, const application::TestToneAuthority*);
    HttpResponse handle_resource(const HttpRequest&, std::string_view principal,
                                 std::uint64_t transaction, ManagementCarrier carrier,
                                 const application::TestToneAuthority*, bool shared_progress,
                                 HttpRequest* drive_update);
    logging::UdpStore* udp_store_ = nullptr;
    std::optional<std::uint64_t> udp_test_at_;
    logging::UdpSender* udp_sender_ = nullptr;
    HttpResponse test_tone_resource(const HttpRequest&, const application::TestToneAuthority&);
    std::string test_tone_capability() const;
    HttpResponse udp_logging_resource(const HttpRequest& request);
    logging::Logger* logger_ = nullptr;
    HttpResponse logging_resource(const HttpRequest& request);
    const time::ControllerTimeArbiter* time_arbiter_ = nullptr;
    std::string source_revision_ = "unreported";
    std::uint64_t nominal_sample_hz_ = 0;
    ManagementAvailability management_;
    std::optional<standalone::Config> station_baseline() const;
    std::optional<standalone::Config> effective_config() const;
    std::optional<standalone::Config> saved_settings() const;
    standalone::Config drive_baseline() const;
    HttpResponse message_schedule_resource(const HttpRequest& request);
    HttpResponse schedule_stop_resource(const HttpRequest& request);
    HttpResponse config() const;
    HttpResponse gpio_drive() const;
    HttpResponse si5351() const;
    HttpResponse gps() const;
    HttpResponse amplifier_timing() const;
    HttpResponse filter_selector() const;
    HttpResponse ntp_timeout() const;
    HttpResponse gray_line() const;
    HttpResponse solar() const;
    HttpResponse solar_edit(execution::json::Value);
    HttpResponse rf_calibration() const;
    HttpResponse standalone_frequency() const;
    HttpResponse station_config() const;
    HttpResponse hardware_config() const;
    HttpResponse application_config() const;
    execution::JobService& service_;
    standalone::Store& store_;
    standalone::Scheduler& scheduler_;
    NetworkControl& network_;
    std::string device_, firmware_, hostname_authority_;
    TransportStatus transport_ = nullptr;
    void* transport_context_ = nullptr;
    bool active_job_connections_ = false;
    int (*drive_observer_)() = nullptr;
    std::string (*si5351_observer_)(void*) = nullptr;
    void* si5351_context_ = nullptr;
    std::string (*gps_observer_)(void*) = nullptr;
    void* gps_context_ = nullptr;
    std::optional<std::uint64_t> pending_transaction_;
    bool pending_restart_ = false;
    Restart restart_ = nullptr;
    void* restart_context_ = nullptr;
    std::uint64_t network_revision_ = 0;
    provisioning::RuntimeProfile* consumer_runtime_ = nullptr;
    provisioning::HostnameSettings* hostname_settings_ = nullptr;
    provisioning::LocalSettings* local_settings_ = nullptr;
    standalone::Progress* progress_ = nullptr;
    application::TestTone test_tone_;
};
} // namespace wsprrypico::network
