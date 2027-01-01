#include "logging/logger.hpp"
#include "logging/udp_settings.hpp"
#include "mbedtls/platform.h"
#include "network/bootstrap_codec.hpp"
#include "network/identity.hpp"
#include "network/pico/consumer_radio_crypto.hpp"
#include "network/pico/http_server.hpp"
#include "network_support.hpp"
#include "provisioning/consumer_profile.hpp"
#include "standalone/frequency_policy_engine.hpp"
#include "standalone/execution_profile.hpp"
#include "time/controller_time.hpp"
#include "time/ntp_client.hpp"
#include "runtime/json.hpp"
#include "runtime/memory_budget.hpp"
#ifdef WSPRRY_PICO_BOOTSTRAP_RECOVERY_TEST
#include "network/pico/bootstrap_server.hpp"
#include "provisioning/field_runtime.hpp"
#include "provisioning/pico/consumer_claim_platform.hpp"
#include "provisioning/reset_storage.hpp"
#endif

#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <source_location>
#include <stdexcept>
#include <vector>

using namespace wsprrypico::network;
namespace {
std::uint64_t now_ms = 0;
tcp_pcb listener;
unsigned freed_packets = 0;
bool bind_fails = false, listen_fails = false, new_fails = false;
void check(bool condition, std::source_location at = std::source_location::current()) {
    if (!condition)
        throw std::runtime_error("HTTP concurrency assertion failed at line " +
                                 std::to_string(at.line()));
}
} // namespace
std::uint64_t time_us_64() {
    return now_ms * 1000;
}
tcp_pcb* tcp_new_ip_type(int) {
    listener = {};
    return new_fails ? nullptr : &listener;
}
err_t tcp_bind(tcp_pcb*, const void*, unsigned port) {
    check(port == 80);
    return bind_fails ? ERR_MEM : ERR_OK;
}
tcp_pcb* tcp_listen_with_backlog(tcp_pcb* pcb, int slots) {
    check(slots == 2);
    pcb->listener = !listen_fails;
    return listen_fails ? nullptr : pcb;
}
void tcp_arg(tcp_pcb* pcb, void* arg) {
    pcb->arg = arg;
}
void tcp_accept(tcp_pcb* pcb, err_t (*callback)(void*, tcp_pcb*, err_t)) {
    pcb->accept = callback;
}
void tcp_recv(tcp_pcb* pcb, err_t (*callback)(void*, tcp_pcb*, pbuf*, err_t)) {
    pcb->receive = callback;
}
void tcp_sent(tcp_pcb* pcb, err_t (*callback)(void*, tcp_pcb*, u16_t)) {
    pcb->sent = callback;
}
void tcp_err(tcp_pcb* pcb, void (*callback)(void*, err_t)) {
    pcb->error = callback;
}
void tcp_abort(tcp_pcb* pcb) {
    check(!pcb->listener && !pcb->closed);
    pcb->aborted = pcb->closed = true;
}
err_t tcp_close(tcp_pcb* pcb) {
    check(!pcb->closed);
    if (pcb->close_fails)
        return ERR_MEM;
    pcb->closed = true;
    return ERR_OK;
}
unsigned tcp_sndbuf(tcp_pcb* pcb) {
    return 5840 - pcb->pending;
}
err_t tcp_write(tcp_pcb* pcb, const void* data, u16_t count, int flags) {
    check(!pcb->closed && count <= PicoHttpServer::asset_chunk && flags == TCP_WRITE_FLAG_COPY);
    if (pcb->no_memory)
        return ERR_MEM;
    if (pcb->write_fails)
        return ERR_ABRT;
    ++pcb->writes;
    pcb->pending += count;
    check(pcb->pending <= 5840);
    pcb->wire.append(static_cast<const char*>(data), count);
    return ERR_OK;
}
err_t tcp_output(tcp_pcb*) {
    return ERR_OK;
}
void tcp_recved(tcp_pcb* pcb, u16_t) {
    check(!pcb->closed);
}
u16_t pbuf_copy_partial(const pbuf* packet, void* out, u16_t count, u16_t offset) {
    std::memcpy(out, static_cast<const char*>(packet->payload) + offset, count);
    return count;
}
void pbuf_free(pbuf*) {
    ++freed_packets;
}

extern "C" mbedtls_ms_time_t mbedtls_ms_time(void) {
    return now_ms;
}
extern "C" int mbedtls_hardware_poll(void*, unsigned char* out, std::size_t n,
                                     std::size_t* received) {
    std::random_device random;
    for (std::size_t i = 0; i < n; ++i)
        out[i] = random();
    *received = n;
    return 0;
}
namespace wsprrypico::network {
struct ConsumerRadioTestAccess {
    static void exhaust(ConsumerRadioApi& api, std::span<const std::uint8_t, 16> id) {
        const auto header = consumer_radio_header(id, 1);
        execution::FrameBuffer bytes;
        check(bytes.reserve(44));
        bytes.append(header);
        bytes.append(execution::InputView(std::string(16, 'x')));
        auto* session = api.select(bytes.view());
        check(session != nullptr);
        session->next_sequence = UINT64_MAX;
    }
};
} // namespace wsprrypico::network
namespace {
using namespace wsprrypico;
struct Media : provisioning::Media {
    std::array<std::uint8_t, 16384> bytes{};
    unsigned programs = 0;
    Media() {
        bytes.fill(255);
    }
    bool read(std::size_t at, std::span<std::uint8_t> out) override {
        std::copy_n(bytes.begin() + at, out.size(), out.begin());
        return true;
    }
    bool erase(std::size_t at) override {
        std::fill_n(bytes.begin() + at, 8192, 255);
        return true;
    }
    bool program(std::size_t at, std::span<const std::uint8_t> in) override {
        ++programs;
        std::copy(in.begin(), in.end(), bytes.begin() + at);
        return true;
    }
};
struct Random : provisioning::RandomSource {
    bool fail = false, zero = false;
    bool fill(std::span<std::uint8_t> out) override {
        // Deliberately repeat randomness: boot-local serials must prevent reuse.
        std::fill(out.begin(), out.end(), zero ? 0 : 0x55);
        return !fail;
    }
};
struct HostnamePlatform : provisioning::ConsumerClaimCommitPlatform {
    network_test::Fixture& f;
    explicit HostnamePlatform(network_test::Fixture& fixture) : f(fixture) {}
    bool safe_to_commit() override {
        return f.scheduler.idle();
    }
    std::uint64_t monotonic_now_ms() override {
        return now_ms;
    }
    bool station_ready(std::string_view) override {
        return true;
    }
    std::optional<std::uint64_t> trusted_utc_now() override {
        return {};
    }
    std::string_view local_hostname() override {
        return "wsprrypico-0a60df.local";
    }
    bool valid_owner_point(std::string_view) override {
        return false;
    }
    bool generate_tls(std::string_view, std::string_view, std::uint64_t,
                      provisioning::ConsumerTls&) override {
        return false;
    }
    bool valid_tls(const provisioning::ConsumerTls&, std::string_view, std::uint64_t) override {
        return false;
    }
};
// Test-only observation at the real engine admission boundary. Lifecycle is
// delegated to the same dry-run engine; production exposes no debug resource.
struct ObservedEngine : execution::RfEngine {
    standalone::DryRunEngine engine;
    std::optional<standalone::FrequencyPolicyEngine> policy;
    std::optional<execution::Job> accepted;
    execution::RfEngine& active() {
        return policy ? static_cast<execution::RfEngine&>(*policy) : engine;
    }
    execution::PrepareResult prepare(const execution::Job& job) override {
        auto result = active().prepare(job);
        if (result.accepted)
            accepted = job;
        return result;
    }
    bool schedules_locally() const override {
        return engine.schedules_locally();
    }
    void calibration_boundary() override {
        active().calibration_boundary();
    }
    bool schedule(const execution::Job& job, std::uint64_t start,
                  const execution::LocalStartConditions& conditions) override {
        return active().schedule(job, start, conditions);
    }
    bool begin(const execution::Job& job, std::uint64_t start) override {
        return engine.begin(job, start);
    }
    execution::EngineReport poll(std::uint64_t now) override {
        return engine.poll(now);
    }
    bool disable(std::uint64_t deadline) override {
        return engine.disable(deadline);
    }
    bool output_active() const override {
        return engine.output_active();
    }
};
struct Driver {
    std::string device;
    time::UtcDiscipline field_clock{+[](void*) -> std::uint64_t { return time_us_64() * 1000 + 1; },
                                    nullptr, standalone::clock_profile()};
    time::ControllerTimeArbiter field_time{
        field_clock, +[](void*) -> std::uint64_t { return time_us_64() * 1000 + 1; }, nullptr,
        device};
    time::NtpClient field_ntp{field_time};
    ObservedEngine consumer_engine, engineering_engine;
    static execution::ServiceConfig application_policy() {
        auto policy = network_test::Fixture::physical_policy();
        policy.maximum_arm_uncertainty_ns =
            standalone::execution_profile(false).maximum_arm_uncertainty_ns;
        return policy;
    }
    network_test::Fixture f{0, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", &consumer_engine,
                            application_policy()};
    // Independent engineering adapter boundary for genuine served-page tests.
    network_test::Fixture engineering{0, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", &engineering_engine,
                                      application_policy()};
    network_test::FixtureFlash<65536> consumer_signal, engineering_signal;
    standalone::SignalJournal consumer_journal{consumer_signal}, engineering_journal{engineering_signal};
    network_test::Flash engineering_progress_flash;
    standalone::Progress engineering_progress{engineering_progress_flash};
    network_test::Flash progress_flash;
    standalone::Progress progress{progress_flash};
    network_test::Flash udp_flash;
    logging::UdpStore udp_store{udp_flash};
    logging::Logger logger{device, f.service.status().boot_id, "wsprrypico-0a60df.local"};
    logging::UdpSender udp_sender{device, f.service.status().boot_id, "wsprrypico-0a60df.local"};
    Media media;
    provisioning::ProfileStore profiles{media};
    provisioning::RuntimeProfile runtime;
    HostnamePlatform hostname_platform{f};
    std::optional<provisioning::HostnameSettings> hostname_settings;
    provisioning::LocalSettings local_settings{profiles, runtime, f.store,
                                               progress, device,  "wsprrypico-0a60df.local"};
    Random random;
    bool low_memory = false, handler_memory_failure = false;
    std::uint64_t last_transaction = 0;
    unsigned api_restarts = 0;
    PsaCryptoOwner engineering_owner;
    PicoConsumerRadioCrypto crypto[4];
    ConsumerRadioApi radio{f.api,
                           profiles,
                           runtime,
                           random,
                           {&crypto[0], &crypto[1], &crypto[2]},
                           device,
                           f.service.status().boot_id,
                           &crypto[3]};
    std::array<tcp_pcb, 2> sockets;
    std::array<std::string, 2> remaining_input;
    struct AccessMedia : provisioning::AccessMedia {
        std::array<std::uint8_t, 8192> bytes;
        AccessMedia() {
            bytes.fill(255);
        }
        bool read(std::size_t at, std::span<std::uint8_t> out) override {
            std::copy_n(bytes.begin() + at, out.size(), out.begin());
            return true;
        }
        bool erase(std::size_t at) override {
            std::fill_n(bytes.begin() + at, 4096, 255);
            return true;
        }
        bool program(std::size_t at, std::span<const std::uint8_t> in) override {
            std::copy(in.begin(), in.end(), bytes.begin() + at);
            return true;
        }
    } access_media;
    provisioning::AccessStore access{access_media};
#ifdef WSPRRY_PICO_BOOTSTRAP_RECOVERY_TEST
    struct Led : provisioning::IndicatorOutput {
        bool write(bool) override {
            return true;
        }
    } led;
    provisioning::IndicatorController indicator{led, device};
    standalone::PicoNetwork network;
    provisioning::PicoConsumerClaimPlatform platform{network};
    unsigned restarts = 0;
    unsigned recovery_requests = 0;
    struct RecoveryBonds : provisioning::BondStore {
        bool erase(std::uint64_t) override {
            return true;
        }
        bool erase_all() override {
            return true;
        }
    } recovery_bonds;
    std::optional<provisioning::ResetStorageTargets> recovery_targets;
    std::optional<provisioning::ResetCoordinator> recovery_coordinator;
    void real_recovery() {
        f.store.progress(progress);
        recovery_targets.emplace(
            f.store, f.flash, media, recovery_bonds,
            +[](void* context) {
                auto& service = *static_cast<execution::JobService*>(context);
                const auto a = service.activity();
                return provisioning::Activity{a.owned,
                                              !service.maintenance(),
                                              a.output_active,
                                              a.state == execution::State::Armed,
                                              a.state == execution::State::Running,
                                              a.state == execution::State::Failed};
            },
            &f.service);
        recovery_targets->udp_logging(udp_store);
        provisioning::LocalIdentity identity;
        identity.default_password = "default-password";
        recovery_coordinator.emplace(access, profiles, *recovery_targets, identity);
        server.configure_recovery(f.service.status().boot_id, access, random);
        server.reset_control(
            +[](provisioning::ResetLevel level, const execution::PayloadDigest& digest, void* context) {
                auto& self = *static_cast<Driver*>(context);
                if (!self.f.scheduler.idle() ||
                    !provisioning::idle_for_access(self.recovery_targets->activity()))
                    return provisioning::ResetResult::Busy;
                if (self.access.state() == provisioning::AccessStoreState::Erased) {
                    provisioning::AccessRecord record;
                    record.epoch = 1;
                    record.password = "default-password";
                    const auto initialized = self.access.initialize(record);
                    provisioning::scrub(record);
                    if (!initialized)
                        return provisioning::ResetResult::StorageFault;
                }
                ++self.recovery_requests;
                return self.recovery_coordinator->begin(
                    level, provisioning::ProfileSource::Unprovisioned, digest);
            },
            this);
    }
    PicoBootstrapServer server{device, "p158-host",
                               +[](const tcp_pcb* p, void*) { return p->interface == 1; }, this};
    bool page_setup = true, production_listeners = false;
    void poll_server() {
        // Match the firmware loop: profile writes and reboot reloads must be
        // reflected in the authenticated descriptor before the next request.
        f.api.management_availability(
            {ManagementProfile::Consumer, runtime.generation(), true, false, false, true, true});
        if (production_listeners)
            radio.admission(runtime.control_healthy(profiles) &&
                            runtime.consumer_browser_selected(profiles));
        const bool station = !production_listeners || (radio.available() && network.link_up());
        server.poll(true, true, page_setup && f.store.healthy(), station, true, f.store.healthy());
    }
    unsigned connections() const {
        return server.resources().connected ? 1 : 0;
    }
    std::size_t pending_bytes() const {
        return server.resources().pending_tcp_bytes;
    }
#else
    PicoHttpServer server{this, classify, handle, finish};
    void poll_server() {
        // Match the firmware loop: profile writes and reboot reloads must be
        // reflected in the authenticated descriptor before the next request.
        f.api.management_availability(
            {ManagementProfile::Consumer, runtime.generation(), true, false, false, true, true});
        server.poll();
    }
    unsigned connections() const {
        return server.connections();
    }
    std::size_t pending_bytes() const {
        return server.pending_bytes();
    }
#endif
    static ConsumerInterface classify(void*, const tcp_pcb* pcb, bool) {
        return pcb->interface == 1 ? ConsumerInterface::AccessPoint : ConsumerInterface::Station;
    }
    static HttpResponse handle(void* p, const HttpRequest& r, ConsumerInterface i,
                               std::uint64_t tx) {
        auto& self = *static_cast<Driver*>(p);
        self.last_transaction = tx;
        if (self.handler_memory_failure)
            execution::available_memory = +[]() -> std::size_t { return 0; };
        return self.radio.handle(r, now_ms, tx, i);
    }
    static void finish(void* p, std::uint64_t tx, bool delivered) {
        static_cast<Driver*>(p)->radio.finish_request(tx, delivered);
    }
    Driver(unsigned boot = 0, const Media* retained = nullptr,
           const network_test::Flash* saved = nullptr,
           std::string selected_device = std::string(32, '1'),
           const network_test::Flash* saved_progress = nullptr, bool blank = false,
           const AccessMedia* saved_access = nullptr,
           const network_test::FixtureFlash<65536>* saved_signal = nullptr)
        : device(std::move(selected_device)),
          f(boot, device, &consumer_engine, application_policy()) {
        if (retained)
            media = *retained;
        if (saved_signal) {
            consumer_signal = *saved_signal;
            f.store.signal_journal(consumer_journal);
        }
        if (saved) {
            f.flash = *saved;
            check(f.store.load());
        }
        provisioning::ConsumerProfile p;
        p.device_id = device;
        p.ssid = "test-network";
        p.password = "test-password";
        p.time_server = "192.0.2.1";
        p.callsign = "AA0NT";
        p.locator = "EM18";
        p.power_dbm = 37;
        p.tls_pending = true;
        p.tls.hostname = "wsprrypico-0a60df.local";
        p.request_sha256 = std::string(64, 'a');
        check(profiles.load());
        if (!retained && !blank)
            check(profiles.select(provisioning::ProfileSource::ConsumerProfile,
                                  provisioning::serialize_consumer_profile(p)));
        check(runtime.load(profiles, p.device_id, provisioning::BuildBundleState::Absent));
        f.api.consumer_config(runtime);
        check(udp_store.load());
        logger.udp_sink(udp_sender);
        f.api.logging_service(logger);
        f.api.udp_logging_service(udp_store, udp_sender);
        if (saved_progress)
            progress_flash = *saved_progress;
        check(progress.load());
        f.api.progress_settings(progress);
        f.api.local_usb_settings(local_settings);
        check(engineering_progress.load());
        engineering.api.progress_settings(engineering_progress);
        check(engineering.store.save(*standalone::parse_config(network_test::config)));
        const auto* consumer = runtime.consumer_profile();
        const auto* network_profile = runtime.network_profile();
        const auto hostname = consumer ? consumer->tls.hostname
                              : network_profile && !network_profile->hostname.empty()
                                  ? network_profile->hostname
                                  : std::string("wsprrypico-0a60df.local");
        {
            hostname_settings.emplace(profiles, runtime, hostname_platform, p.device_id, hostname,
                                      "wsprrypico-0a60df.local");
            f.api.hostname_settings(*hostname_settings);
        }
        f.api.restart_control(
            +[](void* p) {
                ++*static_cast<unsigned*>(p);
                return true;
            },
            &api_restarts);
        if (!saved && !blank)
            check(f.scheduler.command("CONFIG " + network_test::config).find("true") !=
                  std::string::npos);
        if (!saved && !blank)
            check(f.store.reserve(1791970000000000000ULL));
        // Firmware constructs the scheduler after loading its saved boot state.
        // Rebuild it at the same address so BrowserApi retains its reference;
        // a reconstructed fixture must not compare saved pins/timeouts with an
        // unrelated default boot and invent a pending restart on the next save.
        std::destroy_at(&f.scheduler);
        std::construct_at(&f.scheduler, f.store, f.service);
        radio.admission(runtime.control_healthy(profiles) &&
                        runtime.consumer_browser_selected(profiles));
        radio.listeners(true, "192.168.1.53", hostname);
        f.api.management_availability(
            {ManagementProfile::Consumer, runtime.generation(), true, false, false, true, true});
        for (auto& pcb : sockets)
            pcb.closed = true;
        if (saved_access)
            access_media = *saved_access;
        check(access.load());
        radio.password_storage(access, "wspr-0a60df");
        radio.time_authority(field_time);
#ifdef WSPRRY_PICO_BOOTSTRAP_RECOVERY_TEST
        network.hostname = hostname;
        server.configure(f.service.status().boot_id, access, profiles, random, indicator, network,
                         runtime, platform, "default-password");
        server.station_classifier(+[](const tcp_pcb* p, void*) { return p->interface == 2; }, this);
        server.radio_control(radio);
        server.progress_control(f.api);
        server.restart_control(
            +[](void* p) {
                ++static_cast<Driver*>(p)->restarts;
                return true; // Accepted request, without claiming a physical reboot.
            },
            this);
#endif
        check(server.start());
#ifdef WSPRRY_PICO_BOOTSTRAP_RECOVERY_TEST
        poll_server();
#endif
    }
    void ack(tcp_pcb& pcb, unsigned count = UINT32_MAX) {
        if (pcb.closed || !pcb.pending)
            return;
        count = std::min(count, pcb.pending);
        pcb.pending -= count;
        const auto result = pcb.sent(pcb.arg, &pcb, count);
        check(result == (pcb.aborted ? ERR_ABRT : ERR_OK));
    }
    void poll(bool acknowledge, tcp_pcb& pcb) {
        for (unsigned i = 0; i < 100 && !pcb.closed; ++i) {
            poll_server();
            if (acknowledge)
                ack(pcb);
        }
    }
    static std::string field(const execution::json::Value& v, std::string_view key) {
        const auto x = v.get(key);
        check(x && x->type() == '"');
        return x->string();
    }
    std::string command(const execution::json::Value& v) {
        const auto op = field(v, "op");
        if (op == "forget_engineering_station") {
            check(engineering.scheduler.idle());
            engineering.flash = network_test::Flash{};
            check(engineering.store.load());
            return "{}";
        }
        if (op == "first_use_profile") {
            // Named first-use fixtures leave the established configured/CW fixtures intact.
            const auto mode = field(v, "mode");
            check(f.scheduler.idle());
            f.flash = network_test::Flash{};
            check(f.store.load());
            media = Media{};
            check(profiles.load());
            if (mode == "network" || mode == "network-backing") {
                check(profiles.select(provisioning::ProfileSource::NetworkOnly,
                                      provisioning::serialize_network_profile(
                                          {device, "test-network", "test-password"})));
                if (mode == "network-backing")
                    check(f.store.save(*standalone::parse_config(network_test::config)));
            } else {
                check(mode == "usb" || mode == "overlay" || mode == "migrated");
                provisioning::ConsumerProfile p;
                p.device_id = device;
                p.ssid = "test-network";
                p.password = "test-password";
                p.time_server = "192.0.2.1";
                p.callsign = "AA0NT";
                p.locator = "EM18";
                p.power_dbm = 37;
                p.usb_managed = mode == "usb";
                if (p.usb_managed) {
                    p.callsign.clear();
                    p.locator.clear();
                    p.power_dbm = 0;
                }
                p.tls_pending = true;
                p.tls.hostname = "wsprrypico-0a60df.local";
                p.request_sha256 = std::string(64, 'a');
                check(profiles.select(provisioning::ProfileSource::ConsumerProfile,
                                      provisioning::serialize_consumer_profile(p)));
            }
            check(runtime.load(profiles, device, provisioning::BuildBundleState::Absent));
            if (mode == "migrated") {
                check(f.store.save(*standalone::parse_config(network_test::config)));
                f.store.signal_journal(consumer_journal);
                check(f.store.load() && f.store.config() && f.store.config()->callsign.empty() &&
                      !f.store.config()->enabled);
                runtime.use_signal_station();
            }
            std::destroy_at(&f.scheduler);
            std::construct_at(&f.scheduler, f.store, f.service);
            if (!runtime.standalone_boot_ready(profiles,
                                               f.store.healthy() && f.store.config().has_value()))
                (void)f.scheduler.command("STOP");
            radio.admission(runtime.control_healthy(profiles) &&
                            runtime.consumer_browser_selected(profiles));
            poll_server();
            return "{}";
        }
        if (op == "hardware_save_review") {
            // Host-only reproduction of an older saved schedule preference
            // without a dial. No device, clock qualification or RF is involved.
            for (auto* fixture : {&f, &engineering}) {
                check(fixture->scheduler.idle());
                // Seed a fresh pre-Solar device for the legacy no-dial scenario.
                fixture->flash = network_test::Flash{};
                check(fixture->store.load());
                auto config = standalone::parse_config(network_test::config);
                check(config.has_value());
                config->enabled = true;
                config->wspr_dial_frequency_hz.reset();
                check(fixture->store.save(*config));
                std::destroy_at(&fixture->scheduler);
                std::construct_at(&fixture->scheduler, fixture->store, fixture->service);
                check(fixture->scheduler.command("STOP").find("\"suspended\":true") !=
                      std::string::npos);
            }
            return "{}";
        }
        if (op == "message_review") {
            if (v.get("profiles") && v.get("profiles")->boolean())
            for (auto* fixture : {&f, &engineering}) {
                const auto config = fixture->store.config();
                fixture->store.signal_journal(fixture == &f ? consumer_journal : engineering_journal);
                check(fixture->store.load());
                if (config) check(fixture->store.apply_wspr(*config));
            }
            // Model a boot after the fixture's initial saved configuration.
            // This runs before serving the opt-in CW review and never on a device.
            for (auto* fixture : {&f, &engineering}) {
                check(fixture->scheduler.idle());
                std::destroy_at(&fixture->scheduler);
                std::construct_at(&fixture->scheduler, fixture->store, fixture->service);
                fixture->api.set_active_job_connections(true);
            }
            if (!runtime.standalone_boot_ready(profiles,
                                               f.store.healthy() && f.store.config().has_value()))
                (void)f.scheduler.command("STOP");
            consumer_engine.policy.emplace(consumer_engine.engine, f.store,
                                           f.service.config().minimum_frequency_nhz,
                                           f.service.config().maximum_frequency_nhz);
            engineering_engine.policy.emplace(engineering_engine.engine, engineering.store,
                                              engineering.service.config().minimum_frequency_nhz,
                                              engineering.service.config().maximum_frequency_nhz);
            return "{}";
        }
        if (op == "accepted_job") {
            const auto& job =
                (field(v, "surface") == "engineering" ? engineering_engine : consumer_engine)
                    .accepted;
            if (!job)
                return "null";
            std::string result =
                "{\"job_id\":" + execution::json::quote(job->job_id) +
                ",\"mode\":" + execution::json::quote(job->mode) + ",\"total_duration_ns\":\"" +
                std::to_string(job->total_duration_ns) + "\",\"allow_frequency_adjustment\":" +
                (job->allow_frequency_adjustment ? "true" : "false") + ",\"events\":[";
            for (const auto& event : job->events) {
                if (result.back() != '[')
                    result += ',';
                result +=
                    "{\"offset_ns\":\"" + std::to_string(event.offset_ns) +
                    "\",\"duration_ns\":\"" + std::to_string(event.duration_ns) +
                    "\",\"rf_on\":" + (event.rf_on ? "true" : "false") + ",\"frequency_nhz\":" +
                    (event.frequency_nhz ? execution::json::quote(std::to_string(*event.frequency_nhz))
                                         : "null") +
                    "}";
            }
            return result + "]}";
        }
        if (op == "engineering_request") {
            std::vector<std::uint8_t> body;
            const auto encoded = field(v, "b64");
            check(encoded.empty() || bootstrap_unb64url(encoded, body, 0, max_http_body));
            HttpRequest request{field(v, "method"),
                                field(v, "path"),
                                std::string(body.begin(), body.end()),
                                {{"host", "127.0.0.1:8443"},
                                 {"origin", "https://127.0.0.1:8443"},
                                 {"x-wsprrypico-request", "1"},
                                 {"content-type", "application/json"},
                                 {"if-match", field(v, "match")}}};
            const auto response =
                engineering.api.handle(request, "engineering-test", "127.0.0.1:8443");
            const auto wire = response.wire();
            return "{\"wire\":" +
                   execution::json::quote(bootstrap_hex(std::span(
                       reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size()))) +
                   "}";
        }
        if (op == "frequency_state") {
            standalone::Store retained(f.flash);
            standalone::SignalJournal observed(consumer_signal);
            if (f.store.signal_layout()) retained.signal_journal(observed);
            check(retained.load());
            const auto& config = retained.config();
            return "{\"saved_dial_hz\":" +
                   (config && config->wspr_dial_frequency_hz
                        ? std::to_string(*config->wspr_dial_frequency_hz)
                        : "null") +
                   ",\"sequence\":\"" + std::to_string(retained.config_sequence()) +
                   "\",\"enabled\":" + (config && config->enabled ? "true" : "false") + "}";
        }
        if (op == "schedule_tick") {
            // Synthetic time drives the production scheduler and dry-run engine.
            // No device access or physical RF output is provided by this fixture.
            auto& selected = v.get("surface") && field(v, "surface") == "engineering"
                                 ? engineering : f;
            std::uint64_t delta;
            check(execution::json::decimal(*v.get("delta_ns"), delta) && delta <= 600'000'000'000ULL);
            selected.clock.now += delta;
            if (const auto uncertainty = v.get("uncertainty_ns"))
                check(execution::json::decimal(*uncertainty, selected.clock.uncertainty));
            if (const auto bytes = v.get("free_bytes")) {
                static std::uint64_t free_bytes;
                check(execution::json::decimal(*bytes, free_bytes) && free_bytes <= SIZE_MAX);
                execution::available_memory = +[]() -> std::size_t { return free_bytes; };
            }
            selected.scheduler.poll();
            execution::available_memory = nullptr;
            auto result = selected.scheduler.status();
            if (!result.empty() && result.back() == '\n')
                result.pop_back();
            return result;
        }
        if (op == "flash_failure") {
            consumer_signal.fail = f.flash.fail = v.get("fail")->boolean();
            return "{}";
        }
#ifdef WSPRRY_PICO_BOOTSTRAP_RECOVERY_TEST
        if (op == "sensitivity_saved_mutation") {
            // Deliberate host-only defect: simulate an unauthorized journal
            // write for the browser pilot's independent no-write oracle.
            // This driver is not firmware and cannot address physical hardware.
            check(f.scheduler.idle() && f.store.config().has_value());
            auto config = *f.store.config();
            config.power_dbm = config.power_dbm == 37 ? 33 : 37;
            check(f.store.save(config));
            return "{}";
        }
#endif
        if (op == "field_reference") {
            // Synthetic counter observation enters the same production NTP
            // adapter and arbiter used by target CLK2 observations.
            const auto action = field(v, "action");
            const auto raw = time_us_64() * 1000 + 1;
            if (action == "sample")
                check(field_ntp.frequency_reference(
                    microchrony::FrequencyReference{raw, raw + 30'000'000'000ULL, 1, -20000, 1000},
                    raw));
            else if (action == "loss")
                (void)field_ntp.frequency_reference({}, raw);
            else if (action == "remove")
                field_ntp.clear_frequency_reference(raw);
            else
                check(action == "get");
            const auto model = field_clock.snapshot();
            return "{\"utc_ns\":" + execution::json::quote(std::to_string(model.utc_now_ns)) +
                   ",\"age_ns\":" + execution::json::quote(std::to_string(model.sync_age_ns)) +
                   ",\"rate_ppb\":" + std::to_string(model.rate_ppb) + ",\"reference_state\":" +
                   execution::json::quote(field_ntp.frequency_reference_status(raw)) + "}";
        }
        if (op == "field_clock") {
            f.clock.selected = &field_clock;
            f.api.time_source(field_time);
            f.api.set_active_job_connections(true);
            return "{\"ok\":true}";
        }
        if (op == "time") {
            std::uint64_t time;
            check(execution::json::decimal(*v.get("ms"), time));
            now_ms = time;
            radio.poll(now_ms);
            poll_server();
            return "{}";
        }
        if (op == "listeners") {
            radio.listeners(v.get("ap")->raw == "true", field(v, "ip"), field(v, "host"));
            return "{}";
        }
        if (op == "rng") {
            random.fail = v.get("fail")->raw == "true";
            if (const auto zero = v.get("zero"))
                random.zero = zero->raw == "true";
            return "{}";
        }
        if (op == "exhaust") {
            std::array<std::uint8_t, 16> id{};
            check(bootstrap_unhex(field(v, "id"), id));
            ConsumerRadioTestAccess::exhaust(radio, id);
            return "{}";
        }
        if (op == "delivery") {
            std::uint64_t tx;
            check(execution::json::decimal(*v.get("tx"), tx));
            radio.finish_request(tx, v.get("apply")->raw == "true");
            return "{}";
        }
        if (op == "handler_memory") {
            handler_memory_failure = v.get("fail")->raw == "true";
            return "{}";
        }
        if (op == "memory") {
            low_memory = v.get("fail")->raw == "true";
            return "{}";
        }
        if (op == "psa_owner") {
            if (v.get("active")->raw == "true")
                check(engineering_owner.acquire() == PSA_SUCCESS);
            else
                engineering_owner.release();
            return "{}";
        }
        if (op == "generation") {
            auto profile = *runtime.consumer_profile();
            profile.ssid = "changed-network";
            profile.request_sha256 = std::string(64, 'b');
            check(profiles.select(provisioning::ProfileSource::ConsumerProfile,
                                  provisioning::serialize_consumer_profile(profile)));
            check(runtime.load(profiles, device, provisioning::BuildBundleState::Absent));
            f.api.management_availability(
                {ManagementProfile::Consumer, profiles.sequence(), true, false, false, true, true});
            radio.poll(now_ms);
            return "{}";
        }
        if (op == "invalidate") {
            radio.admission(false);
            radio.admission(true);
            return "{}";
        }
        if (op == "stats")
            return "{\"api_restarts\":" + std::to_string(api_restarts) +
                   ",\"transaction\":" + execution::json::quote(std::to_string(last_transaction)) +
                   ",\"connections\":" + std::to_string(connections()) +
                   ",\"pending_bytes\":" + std::to_string(pending_bytes()) +
                   ",\"profile_programs\":" + std::to_string(media.programs) +
                   ",\"profile_generation\":" +
                   execution::json::quote(std::to_string(profiles.sequence())) + ",\"config_sequence\":" +
                   execution::json::quote(std::to_string(f.store.config_sequence())) +
#ifdef WSPRRY_PICO_BOOTSTRAP_RECOVERY_TEST
                   ",\"trial_starts\":" + std::to_string(network.starts + platform.trial_starts) +
                   ",\"setup_pending\":" + (server.setup_pending() ? "true" : "false") +
                   ",\"network_slot\":" + std::to_string(server.resources().network_slot_state) +
                   ",\"owner_slot\":" + std::to_string(server.resources().owner_slot_state) +
                   ",\"restarts\":" + std::to_string(restarts) +
                   ",\"recovery_requests\":" + std::to_string(recovery_requests) +
#endif
                   ",\"network_enabled\":" + (f.network.enabled ? "true" : "false") +
                   ",\"network_pending\":" + (f.network.pending ? "true" : "false") +
                   ",\"psa_owners\":" + std::to_string(PsaCryptoOwner::owners()) + "}";
#ifdef WSPRRY_PICO_BOOTSTRAP_RECOVERY_TEST
        if (op == "production_listeners") {
            production_listeners = true;
            poll_server();
            return "{}";
        }
        if (op == "saved_setup_fault") {
            media = Media{};
            check(profiles.load());
            check(profiles.select(provisioning::ProfileSource::Unprovisioned));
            check(runtime.load(profiles, device, provisioning::BuildBundleState::Absent));
            // Erased access cannot authorize a nonzero profile. This gives the
            // actual wizard its fault response, while recovery remains usable.
            access_media = AccessMedia{};
            check(access.load());
            radio.admission(false);
            page_setup = true;
            real_recovery();
            if (const auto corrupt = v.get("corrupt"); corrupt && corrupt->boolean()) {
                media.bytes.fill(0);
                check(!profiles.load());
                f.flash.bytes[0] ^= 1;
                check(!f.store.load());
            }
            poll_server();
            return "{}";
        }
        if (op == "finish_user_wipe") {
            check(recovery_coordinator && recovery_coordinator->pending());
            check(recovery_coordinator->resume() == provisioning::ResetResult::Complete);
            return "{}";
        }
        if (op == "setup_access_state") {
            provisioning::AccessRecord record;
            record.epoch = 1;
            record.password = "default-password";
            check(access.initialize(record));
            const auto variant = field(v, "variant");
            if (variant == "password") {
                record.default_password = false;
                record.password = "changed-password";
            } else if (variant == "field")
                record.field_mode = true;
            else if (variant == "bond") {
                record.bond_count = 1;
                record.bonds[0] = 1;
            } else if (variant == "radio")
                record.radio_password = "radio-password";
            else if (variant == "pending") {
                record.reset.level = provisioning::ResetLevel::Full;
                record.reset.phase = provisioning::ResetPhase::Intent;
                record.reset.target_source = provisioning::ProfileSource::Unprovisioned;
                record.reset.request_digest.fill(1);
            } else
                check(variant == "default");
            check(access.replace(record));
            provisioning::scrub(record);
            poll_server();
            return "{}";
        }
        if (op == "page_profile") {
            const auto mode = field(v, "mode");
            if (mode != "unavailable" && mode != "storage-fault") {
                media = Media{};
                check(profiles.load());
            }
            // Virgin blank setup requires an erased generation-zero journal.
            // A generation-one tombstone also needs reset-default access;
            // erased access alone cannot authorize it as a virgin device.
            if (mode == "blank" || mode == "recovery")
                network.linked = false;
            else if (mode == "network" || mode == "network-recovery") {
                network.linked = true;
                check(profiles.select(provisioning::ProfileSource::NetworkOnly,
                                      provisioning::serialize_network_profile(
                                          {device, "Home Net", "test-password"})));
            } else
                check(mode == "unavailable" || mode == "storage-fault");
            page_setup = mode != "unavailable" && mode != "storage-fault";
            if (mode == "storage-fault") {
                f.flash.bytes[0] ^= 1;
                check(!f.store.load());
            }
            if (mode != "unavailable" && mode != "storage-fault")
                check(runtime.load(profiles, device, provisioning::BuildBundleState::Absent));
            radio.admission(mode != "unavailable" && mode != "storage-fault" &&
                            runtime.control_healthy(profiles) &&
                            runtime.consumer_browser_selected(profiles));
            if (mode == "recovery" || mode == "network-recovery" || mode == "storage-fault") {
                server.configure_recovery(f.service.status().boot_id, access, random);
                server.reset_control(
                    +[](provisioning::ResetLevel, const execution::PayloadDigest&, void* context) {
                        // Board reset is the boundary double. Production crypto,
                        // slot admission and HTTP dispatch remain unchanged.
                        ++static_cast<Driver*>(context)->recovery_requests;
                        return provisioning::ResetResult::Complete;
                    },
                    this);
            }
            poll_server();
            return "{}";
        }
        if (op == "bench_network") {
            network.linked = v.get("linked")->raw == "true";
            platform.safe = v.get("safe")->raw == "true";
            if (const auto start = v.get("start_ok"))
                network.start_ok = start->raw == "true";
            return "{}";
        }
        if (op == "activate") {
            check(runtime.load(profiles, device, provisioning::BuildBundleState::Absent));
            f.api.management_availability(
                {ManagementProfile::Consumer, profiles.sequence(), true, false, false, true, true});
            poll_server();
            return "{}";
        }
#endif
        if (op == "native_load") {
            const std::string session(32, '1');
            check(network_test::internal_command(f.service, "HELLO", execution::HelloBody{{"native-execution/1"}}, "native-fixture", session).ok);
            check(network_test::internal_command(f.service, "CLAIM", execution::ClaimBody{session, 60000}, "native-fixture", session).ok);
            execution::Job job;
            job.job_id = std::string(32, '2');
            job.mode = "tone";
            job.total_duration_ns = 1'000'000'000;
            job.events.push_back({0, job.total_duration_ns, true, 3'570'100'000'000'000});
            check(network_test::internal_command(f.service, "LOAD", std::move(job), "native-fixture", session).ok);
            return "{}";
        }
        if (op == "wire") {
            std::uint64_t index;
            check(execution::json::decimal(*v.get("socket"), index) && index < 2);
            const auto& pcb = sockets[index];
            return "{\"closed\":" + std::string(pcb.closed ? "true" : "false") + ",\"wire\":" +
                   execution::json::quote(bootstrap_hex(std::span(
                       reinterpret_cast<const std::uint8_t*>(pcb.wire.data()), pcb.wire.size()))) +
                   "}";
        }
        if (op == "continue") {
            std::uint64_t index;
            check(execution::json::decimal(*v.get("socket"), index) && index < 2);
            auto& pcb = sockets[index];
            const auto input = std::move(remaining_input[index]);
            for (std::size_t at = 0; at < input.size(); at += 317) {
                pbuf packet{static_cast<u16_t>(std::min<std::size_t>(317, input.size() - at)),
                            input.data() + at};
                check(!pcb.closed);
                pcb.receive(pcb.arg, &pcb, &packet, ERR_OK);
            }
            poll(true, pcb);
            return "{}";
        }
        if (op == "complete" || op == "fin" || op == "rst" || op == "ack") {
            std::uint64_t index;
            check(execution::json::decimal(*v.get("socket"), index) && index < 2);
            auto& pcb = sockets[index];
            if (!pcb.closed) {
                if (op == "complete")
                    poll(true, pcb);
                else if (op == "fin")
                    pcb.receive(pcb.arg, &pcb, nullptr, ERR_OK);
                else if (op == "rst") {
                    auto cb = pcb.error;
                    auto arg = pcb.arg;
                    pcb.closed = true;
                    cb(arg, ERR_ABRT);
                } else {
                    std::uint64_t n;
                    check(execution::json::decimal(*v.get("bytes"), n));
                    ack(pcb, n);
                }
            }
            return "{}";
        }
        check(op == "request");
        unsigned index = 0;
        while (index < 2 && !sockets[index].closed)
            ++index;
        check(index < 2);
        auto& pcb = sockets[index];
        pcb = {};
        pcb.interface = v.get("ap")->raw == "true" ? 1 : 2;
        check(listener.accept(listener.arg, &pcb, ERR_OK) == ERR_OK);
        std::vector<std::uint8_t> bytes;
        const auto body = field(v, "b64");
        check(body.empty() || bootstrap_unb64url(body, bytes, 0, max_http_body));
        const auto host = field(v, "host");
        const auto marker = v.get("marker") ? field(v, "marker") : "Radio";
        check(marker == "Radio" || marker == "Bootstrap" || marker == "Owner");
        const auto request = field(v, "method") + " " + field(v, "path") +
                             " HTTP/1.1\r\nHost: " + host + "\r\nOrigin: http://" + host +
                             "\r\nX-WsprryPico-" + marker +
                             ": 1\r\nContent-Type: " + field(v, "type") +
                             "\r\nContent-Length: " + std::to_string(bytes.size()) + "\r\n\r\n" +
                             std::string(bytes.begin(), bytes.end());
        execution::available_memory = low_memory ? +[]() -> std::size_t { return 0; } : nullptr;
        std::uint64_t cutoff = request.size();
        if (const auto cut = v.get("cut"))
            check(execution::json::decimal(*cut, cutoff) && cutoff < request.size());
        remaining_input[index] = request.substr(cutoff);
        // pbuf fragments exercise the production parser without requiring a real socket.
        for (std::size_t at = 0; at < cutoff && !pcb.closed; at += 317) {
            pbuf packet{static_cast<u16_t>(std::min<std::size_t>(317, cutoff - at)),
                        request.data() + at};
            pcb.receive(pcb.arg, &pcb, &packet, ERR_OK);
        }
        poll(v.get("hold")->raw != "true", pcb);
        execution::available_memory = nullptr;
        return "{\"socket\":" + std::to_string(index) + ",\"wire\":" +
               execution::json::quote(bootstrap_hex(std::span(
                   reinterpret_cast<const std::uint8_t*>(pcb.wire.data()), pcb.wire.size()))) +
               "}";
    }
};
} // namespace
int main(int argc, char** argv) {
    const std::string device = argc >= 2 ? argv[1] : std::string(32, '1');
    const bool blank = argc == 3 && std::string_view(argv[2]) == "--blank";
    check(valid_device_id(device));
    unsigned boot = 0;
    auto driver = std::make_unique<Driver>(boot, nullptr, nullptr, device, nullptr, blank);
    std::cerr << "ConsumerRadioApi=" << sizeof(ConsumerRadioApi)
              << " crypto=" << sizeof(PicoConsumerRadioCrypto) << " HTTP=" << sizeof(PicoHttpServer)
              << '\n';
    std::string line;
    while (std::getline(std::cin, line)) {
        const auto root = wsprrypico::execution::json::parse(line);
        check(bool(root));
        if (root->get("op")->string() == "reboot") {
            const auto media = driver->media;
            const auto flash = driver->f.flash;
            const bool profiles = driver->f.store.signal_layout();
            const auto signal = driver->consumer_signal;
            const auto progress_flash = driver->progress_flash;
            const auto access_media = driver->access_media;
            driver.reset();
            driver = std::make_unique<Driver>(++boot, &media, &flash, device, &progress_flash,
                                              false, &access_media, profiles ? &signal : nullptr);
            std::cout << "{}" << std::endl;
        } else
            std::cout << driver->command(*root) << std::endl;
    }
}
