// Hardware-free production-pair harness. stdin/stdout carry only UMP1 bytes;
// adapters use volatile in-process flash and no network or Pico SDK facilities.
#include "network/local_usb_api.hpp"
#include "history/enrollment.hpp"
#include "history_fixture_crypto.hpp"
#include "provisioning/local_access.hpp"
#include "network_diagnostics_fixture.hpp"
#include "provisioning/local_settings.hpp"
#include "standalone/dry_run_engine.hpp"
#include "time/utc_discipline.hpp"
#include "usb/management_endpoint.hpp"
#include "usb/time_exchange.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <poll.h>
#include <unistd.h>

using namespace wsprrypico;
namespace {
constexpr auto device = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
struct Flash : standalone::Flash {
    std::vector<std::uint8_t> data;
    explicit Flash(std::size_t size = 16384) : data(size, 255) {}
    bool read(std::size_t at, std::span<std::uint8_t> out) override {
        if (at > data.size() || out.size() > data.size() - at)
            return false;
        std::copy_n(data.begin() + at, out.size(), out.begin());
        return true;
    }
    bool erase(std::size_t at) override {
        if (at % 4096 || at > data.size() - 4096)
            return false;
        std::fill_n(data.begin() + at, 4096, 255);
        return true;
    }
    bool program(std::size_t at, std::span<const std::uint8_t> in) override {
        if (at > data.size() || in.size() > data.size() - at)
            return false;
        for (std::size_t i = 0; i < in.size(); ++i)
            data[at + i] &= in[i];
        return true;
    }
};
struct Media : provisioning::Media {
    std::array<std::uint8_t, provisioning::profile_media_size> data{};
    Media() {
        data.fill(255);
    }
    bool read(std::size_t at, std::span<std::uint8_t> out) override {
        if (at > data.size() || out.size() > data.size() - at)
            return false;
        std::copy_n(data.begin() + at, out.size(), out.begin());
        return true;
    }
    bool erase(std::size_t at) override {
        if (at % provisioning::profile_slot_size ||
            at > data.size() - provisioning::profile_slot_size)
            return false;
        std::fill_n(data.begin() + at, provisioning::profile_slot_size, 255);
        return true;
    }
    bool program(std::size_t at, std::span<const std::uint8_t> in) override {
        if (at > data.size() || in.size() > data.size() - at)
            return false;
        for (std::size_t i = 0; i < in.size(); ++i)
            data[at + i] &= in[i];
        return true;
    }
};
std::uint64_t monotonic(void*) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}
struct Identity : execution::IdentitySource {
    std::string new_boot_id() override {
        return std::string(32, 'b');
    }
};
struct HistoryRandom : provisioning::RandomSource {
    std::uint8_t next = 0;
    bool fill(std::span<std::uint8_t> bytes) override {
        std::fill(bytes.begin(), bytes.end(), ++next);
        return true;
    }
};
struct Network : network::NetworkControl {
    bool enabled = false;
    std::optional<bool> pending;
    std::string status() const override {
        return network_diagnostics_fixture(enabled, pending);
    }
    std::string operations_status() const override {
        return std::string("{\"enabled\":") + (enabled ? "true" : "false") +
               ",\"link_status\":0,\"ipv4\":\"0.0.0.0\",\"configured_hostname\":\"pico-usb.local\","
               "\"mdns_state\":\"unconfigured\",\"mdns_reason\":\"\"}";
    }
    bool set_enabled(bool value) override {
        enabled = value;
        return true;
    }
    bool request_enabled(bool value) override {
        pending = value;
        return true;
    }
    void finish_request(bool apply) override {
        if (apply && pending)
            enabled = *pending;
        pending.reset();
    }
};
struct Platform : provisioning::ConsumerClaimCommitPlatform {
    bool safe_to_commit() override {
        return false;
    }
    std::uint64_t monotonic_now_ms() override {
        return monotonic(nullptr) / 1000000;
    }
    bool station_ready(std::string_view) override {
        return false;
    }
    std::optional<std::uint64_t> trusted_utc_now() override {
        return {};
    }
    std::string_view local_hostname() override {
        return "wsprrypico-aaaaaaaa.local";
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
} // namespace
int main(int argc, char** argv) {
    Flash flash, drafts;
    Media media;
    standalone::Store store{flash};
    standalone::Progress progress{drafts};
    provisioning::ProfileStore profiles{media};
    provisioning::RuntimeProfile runtime;
    Flash signal_flash(standalone::flash_layout::signal_size);
    standalone::SignalJournal signal(signal_flash);
    const std::string_view mode = argc == 2 ? argv[1] : "";
    if (argc != 1) {
        if (mode != "--legacy-readback" && mode != "--migrated-readback" && mode != "--migration-media")
            return 2;
        standalone::Store prior(flash);
        auto config = standalone::factory_config();
        config.callsign = "AA0NT";
        config.locator = "EM18";
        config.power_dbm = 37;
        config.ssid = "test-network";
        config.password = "test-password";
        config.enabled = false;
        config.ntp_timeout_s = 86400;
        config.amplifier_timing = {321, 456};
        config.pins.engine = hardware::PinPlan::Engine::I2c;
        config.pins.rf.reset();
        config.pins.i2c_pair = 1;
        config.pins.amplifier = 12;
        config.si5351.emplace();
        config.si5351->synthesis.reference_hz = 25000000;
        config.si5351->synthesis.reference = rf::si5351::Reference::ExternalXa;
        config.si5351->synthesis.loopback = rf::si5351::Output::Clk2;
        config.si5351->loopback_input = 7;
        config.si5351->manual_correction_ppb = -1250;
        auto& gps = config.gps.emplace();
        gps.enabled = gps.pairing_qualified = true;
        gps.location = hardware::GpsSettings::Location::Gps;
        if (!prior.load() || !prior.save(config))
            return 2;
        const auto fields = execution::json::parse(
            R"({"callsign":"AA0NT","wifi":{"ssid":"draft-network","password":"draft-test-password"},"ntp_ipv4":"pool.ntp.org"})");
        if (!progress.load() || !fields || !progress.save(*fields, std::string(64, 'a')))
            return 2;
        if (mode == "--migration-media") {
            std::cout.write(reinterpret_cast<const char*>(flash.data.data()), flash.data.size());
            std::cout.write(reinterpret_cast<const char*>(drafts.data.data()), 8192);
        }
    }
    if (mode != "--legacy-readback")
        store.signal_journal(signal);
    store.progress(progress);
    if (!progress.load() || !store.load() || !profiles.load() ||
        !runtime.load(profiles, device, provisioning::BuildBundleState::Absent))
        return 2;
    if (mode == "--migration-media") {
        std::cout.write(reinterpret_cast<const char*>(drafts.data.data()), 8192);
        for (const auto* area : {&flash, &signal_flash})
            std::cout.write(reinterpret_cast<const char*>(area->data.data()), area->data.size());
        return 0;
    }
    runtime.use_signal_station();
    time::UtcDiscipline clock(monotonic, nullptr);
    time::ControllerTimeArbiter arbiter(clock, monotonic, nullptr, device);
    standalone::DryRunEngine engine;
    Identity identity;
    execution::JobService service(clock, engine, identity);
    standalone::Scheduler scheduler(store, service);
    Network network;
    Platform platform;
    network::BrowserApi browser(service, store, scheduler, network, device,
                                "usb-pair-host-harness");
    provisioning::HostnameSettings hostname(profiles, runtime, platform, device,
                                            "wsprrypico-aaaaaaaa.local",
                                            "wsprrypico-aaaaaaaa.local");
    provisioning::LocalSettings settings(profiles, runtime, store, progress, device,
                                         "wsprrypico-aaaaaaaa.local");
    browser.consumer_config(runtime);
    browser.progress_settings(progress);
    browser.hostname_settings(hostname);
    browser.local_usb_settings(settings);
    Flash udp_flash;
    logging::UdpStore udp_store(udp_flash);
    if (!udp_store.load())
        return 2;
    logging::UdpSender udp_sender(device, service.status().boot_id, "pico.local");
    browser.udp_logging_service(udp_store, udp_sender);
    logging::Logger udp_logger(device, service.status().boot_id, "pico.local");
    udp_logger.udp_sink(udp_sender);
    browser.logging_service(udp_logger);
    network::LocalUsbApi api(browser);
    usb::TimeExchange time(arbiter, monotonic, nullptr);
    Flash history_flash;
    history::BootJournal journal(history_flash);
    if (!journal.load())
        return 2;
    HistoryRandom random;
    history::Id history_device{}, history_boot{};
    if (!history::parse_hex(device, history_device) || !history::parse_hex(service.boot_id(), history_boot))
        return 2;
    history::UsbEnrollment enrollment(journal, history_device, random, &testing::history_mac);
    usb::ManagementEndpoint endpoint(
        device, service.status().boot_id, "usb-pair-host-harness",
        [&](const network::HttpRequest& request, std::uint64_t transaction) {
            if (history::UsbEnrollment::owns(request.path))
                return enrollment.handle(request, transaction >> 31, history_boot, true,
                                         scheduler.idle(), "field", "Fixture LAN", "example");
            if (request.path.starts_with("/api/usb/v1/time/"))
                return time.handle(request, transaction);
            if (request.path == "/api/usb/v1/ap") {
                const auto activity = service.activity();
                return network::local_usb_ap_request(request, device, service.status().boot_id,
                    browser.revision(), scheduler.idle() && !activity.owned && !activity.output_active &&
                        activity.state != execution::State::Failed && runtime.control_healthy(profiles));
            }
            return api.handle(request, transaction);
        },
        [&](std::uint64_t transaction, bool delivered) { api.finish(transaction, delivered); });
    endpoint.connect(std::string(32, 'c'));
    while (!endpoint.closed()) {
        endpoint.poll(monotonic(nullptr) / 1000000);
        service.poll();
        while (!endpoint.output().empty()) {
            const auto bytes = endpoint.output();
            std::cout.write(reinterpret_cast<const char*>(bytes.data()),
                            static_cast<std::streamsize>(bytes.size()));
            std::cout.flush();
            if (!std::cout) {
                endpoint.disconnect();
                return 3;
            }
            endpoint.consume_output(bytes.size());
        }
        pollfd input{STDIN_FILENO, POLLIN, 0};
        const auto ready = ::poll(&input, 1, 20);
        if (ready < 0) {
            endpoint.disconnect();
            return 4;
        }
        if (ready == 0)
            continue;
        if (input.revents & (POLLERR | POLLNVAL)) {
            endpoint.disconnect();
            return 5;
        }
        std::uint8_t byte{};
        if (::read(STDIN_FILENO, &byte, 1) != 1) {
            endpoint.disconnect();
            return 0;
        }
        if (endpoint.receive(std::span(&byte, 1), monotonic(nullptr) / 1000000) != 1) {
            endpoint.disconnect();
            return 6;
        }
    }
    return 0;
}
