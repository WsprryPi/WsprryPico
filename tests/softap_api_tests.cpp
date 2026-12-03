#include "application/resources.hpp"
#include "network/softap_api.hpp"
#include "network/control.hpp"
#include "network_support.hpp"
#include "provisioning/access.hpp"
#include "provisioning/local_access.hpp"
#include "time/utc_discipline.hpp"

#include <array>

namespace {
using namespace wsprrypico;
constexpr std::string_view device = "00112233445566778899aabbccddeeff";
constexpr std::string_view hostname = "wsprrypico-0a60df.local";
constexpr std::string_view session = "11111111111111111111111111111111";

class AccessMemory final : public provisioning::AccessMedia {
  public:
    std::array<std::uint8_t, provisioning::access_media_size> bytes{};
    AccessMemory() {
        bytes.fill(255);
    }
    bool read(std::size_t offset, std::span<std::uint8_t> out) override {
        if (offset + out.size() > bytes.size())
            return false;
        std::copy_n(bytes.begin() + offset, out.size(), out.begin());
        return true;
    }
    bool erase(std::size_t offset) override {
        if (offset % provisioning::access_slot_size ||
            offset + provisioning::access_slot_size > bytes.size())
            return false;
        std::fill_n(bytes.begin() + offset, provisioning::access_slot_size, 255);
        return true;
    }
    bool program(std::size_t offset, std::span<const std::uint8_t> page) override {
        if (page.size() != provisioning::access_page_size ||
            offset % provisioning::access_page_size || offset + page.size() > bytes.size())
            return false;
        for (std::size_t i = 0; i < page.size(); ++i) {
            if ((bytes[offset + i] & page[i]) != page[i])
                return false;
            bytes[offset + i] &= page[i];
        }
        return true;
    }
};
class Bonds final : public provisioning::BondStore {
  public:
    bool erase(std::uint64_t) override {
        return true;
    }
    bool erase_all() override {
        return true;
    }
};
class Random final : public provisioning::RandomSource {
  public:
    std::uint8_t next = 1;
    bool fill(std::span<std::uint8_t> bytes) override {
        for (auto& byte : bytes)
            byte = next++;
        return true;
    }
};
std::uint64_t monotonic(void* context) {
    return *static_cast<std::uint64_t*>(context);
}

struct Fixture {
    std::uint64_t now = 1'000'000'000ULL;
    time::DisciplineConfig discipline_config{};
    time::UtcDiscipline clock;
    network_test::Flash flash;
    standalone::Store store{flash};
    standalone::DryRunEngine engine;
    network_test::Identity identities;
    execution::JobService service;
    standalone::Scheduler scheduler;
    network_test::Network network;
    network::BrowserApi browser;
    AccessMemory access_media;
    provisioning::AccessStore access_store{access_media};
    Bonds bonds;
    Random random;
    provisioning::LocalIdentity identity =
        *provisioning::derive_local_identity(device, "02:11:22:0a:60:df");
    provisioning::LocalAccessController access;
    time::ControllerTimeArbiter time;
    provisioning::SoftApHttpAdmission admission;
    network::SoftApApi api;

    Fixture(execution::RfEngine* selected = nullptr,
            execution::ServiceConfig limits = network_test::Fixture::physical_policy())
        : clock(monotonic, &now, discipline_config),
          service(clock, selected ? *selected : engine, identities, limits),
          scheduler(store, service),
          browser(service, store, scheduler, network, std::string(device), "test-firmware"),
          access(access_store, bonds, random, std::string(device), service.status().boot_id,
                 identity),
          time(clock, monotonic, &now, std::string(device)),
          admission(access, std::string(device), std::string(hostname)),
          api(browser, admission, access, time, service, std::string(device), "test-firmware") {
        REQUIRE(store.load());
        REQUIRE(access_store.load());
        provisioning::AccessRecord record;
        record.epoch = 1;
        record.password = identity.default_password;
        REQUIRE(access_store.initialize(record));
        provisioning::scrub(record);
    }
};

network::HttpRequest request(std::string method, std::string path, std::string body = {}) {
    network::HttpRequest result;
    result.method = std::move(method);
    result.path = std::move(path);
    if (result.method != "GET" && result.path.starts_with("/api/control/v1/") && !body.empty() && body.front() == '{' && body.find("\"contract\":") == std::string::npos)
        body.insert(1, "\"contract\":\"Wsprry-Control/1\",");
    result.body = std::move(body);
    result.headers = {{"host", std::string(hostname)},
                      {"origin", "https://" + std::string(hostname)},
                      {"content-type", "application/json"},
                      {"x-wsprrypico-request", "1"},
                      {"x-wsprrypico-session", std::string(session)},
                      {"sec-fetch-site", "same-origin"}};
    return result;
}

void policy() {
    Fixture f;
    auto identity = request("GET", "/local/v1/identity");
    identity.headers.erase("origin");
    REQUIRE(
        f.api.handle(network_test::control_request(identity), provisioning::SoftApSurface::BlankReadOnly, hostname, 0, 1).status ==
        200);
    auto login = request("POST", "/local/v1/login",
                         "{\"version\":1,\"device_id\":\"" + std::string(device) +
                             "\",\"password\":\"wspr-0a60df\"}");
    REQUIRE(
        f.api.handle(network_test::control_request(login), provisioning::SoftApSurface::BlankReadOnly, hostname, 0, 2).status ==
        401);
    auto admitted =
        f.api.handle(network_test::control_request(login), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 1, 3);
    REQUIRE(admitted.status == 200);
    REQUIRE(admitted.set_cookie.starts_with("__Host-wsprrypico="));
    REQUIRE(admitted.wire_headers().find("Set-Cookie: __Host-wsprrypico=") != std::string::npos);
    const auto semicolon = admitted.set_cookie.find(';');
    const auto cookie = admitted.set_cookie.substr(0, semicolon);

    auto status = request("GET", "/local/v1/status");
    status.headers.erase("origin");
    REQUIRE(f.api.handle(network_test::control_request(status), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 2, 4)
                .status == 401);
    status.headers["cookie"] = cookie;
    REQUIRE(f.api.handle(network_test::control_request(status), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 2, 5)
                .status == 200);
    auto unbound_status = status;
    unbound_status.headers["x-wsprrypico-session"] = std::string(32, '8');
    REQUIRE(f.api
                .handle(unbound_status, provisioning::SoftApSurface::ProvisionedPreClock, hostname,
                        2, 16)
                .status == 200);
    auto config = request("GET", "/api/control/v1/config");
    config.headers.erase("origin");
    config.headers["cookie"] = cookie;
    REQUIRE(f.api.handle(network_test::control_request(config), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 3, 6)
                .status == 401);
    for (const auto path :
         {"/api/control/v1/application", "/api/control/v1/station", "/api/control/v1/application", "/api/control/v1/station",
          "/api/control/v1/hardware", "/api/control/v1/pins", "/api/control/v1/gpio-drive", "/api/control/v1/rf-calibration",
          "/api/control/v1/ntp-observations", "/api/control/v1/config", "/api/control/v1/config", "/api/control/v1/hardware",
          "/api/control/v1/application", "/api/control/v1/pins", "/api/control/v1/application",
          "/api/control/v1/hardware"}) {
        auto resource = config;
        resource.path = path;
        REQUIRE(
            f.api.handle(network_test::control_request(resource), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 3, 6)
                .status == 401);
    }

    const auto time_body = "{\"version\":1,\"device_id\":\"" + std::string(device) +
                           "\",\"session_id\":\"" + std::string(session) +
                           "\",\"nonce\":\"22222222222222222222222222222222\"}";
    auto challenge = request("POST", "/local/v1/time/challenge", time_body);
    challenge.headers["cookie"] = cookie;
    const auto first_challenge =
        f.api.handle(network_test::control_request(challenge), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 4, 7);
    REQUIRE(first_challenge.status == 200);
    REQUIRE(first_challenge.keep_alive);
    REQUIRE(first_challenge.wire_headers().find("Connection: keep-alive\r\n") != std::string::npos);
    f.api.finish_request(7, false);
    auto submit =
        request("POST", "/local/v1/time/submit",
                time_body.substr(0, time_body.size() - 1) + ",\"utc_ns\":\"1800000000000000000\"}");
    submit.headers["cookie"] = cookie;
    REQUIRE(f.api.handle(network_test::control_request(submit), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 5, 8)
                .status == 409);

    challenge.body.replace(challenge.body_text().find(std::string(32, '2')), 32, std::string(32, '3'));
    REQUIRE(
        f.api.handle(network_test::control_request(challenge), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 6, 9)
            .status == 200);
    f.api.finish_request(9, true);
    submit.body.replace(submit.body_text().find(std::string(32, '2')), 32, std::string(32, '3'));
    f.now += 10'000'000ULL;
    REQUIRE(f.api.handle(network_test::control_request(submit), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 7, 10)
                .status == 200);
    REQUIRE(f.clock.snapshot().state == execution::ClockState::Synchronized);

    auto caps = request("GET", "/api/control/v1/capabilities");
    caps.headers.erase("origin");
    caps.headers["cookie"] = cookie;
    const auto capabilities =
        f.api.handle(network_test::control_request(caps), provisioning::SoftApSurface::Normal, hostname, 8, 11);
    REQUIRE(capabilities.status == 200);
    REQUIRE(capabilities.body_text().find("\"softap\":true") != std::string::npos);
    REQUIRE(capabilities.body_text().find("\"ble\":true") != std::string::npos);
    REQUIRE(capabilities.body_text().find("\"application\":true") != std::string::npos);
    for (const auto path :
         {"/api/control/v1/application", "/api/control/v1/station", "/api/control/v1/application", "/api/control/v1/station",
          "/api/control/v1/hardware", "/api/control/v1/pins", "/api/control/v1/gpio-drive", "/api/control/v1/rf-calibration",
          "/api/control/v1/ntp-observations", "/api/control/v1/config", "/api/control/v1/config", "/api/control/v1/hardware",
          "/api/control/v1/application", "/api/control/v1/pins", "/api/control/v1/application",
          "/api/control/v1/hardware"}) {
        auto resource = config;
        resource.path = path;
        REQUIRE(
            f.api.handle(network_test::control_request(resource), provisioning::SoftApSurface::Normal, hostname, 8, 11).status ==
            200);
        resource.headers.erase("cookie");
        REQUIRE(
            f.api.handle(network_test::control_request(resource), provisioning::SoftApSurface::Normal, hostname, 8, 11).status ==
            401);
    }
    const auto standalone_config = standalone::parse_config(network_test::config);
    REQUIRE(standalone_config && f.store.save(*standalone_config));
    auto station =
        request("PUT", "/api/control/v1/station",
                "{\"contract\":\"Wsprry-Control/1\",\"schema\":\"station\",\"target\":" +
                    application::target(device, f.service.status().boot_id) +
                    ",\"station\":{\"callsign\":\"K1ABC\",\"locator\":\"FN42\",\"power_dbm\":10}}");
    station.headers["cookie"] = cookie;
    station.headers["if-match"] = f.browser.revision();
    REQUIRE(f.api.handle(network_test::control_request(station), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 8, 11)
                .status == 401);
    REQUIRE(f.api.handle(network_test::control_request(station), provisioning::SoftApSurface::Normal, hostname, 8, 11).status ==
            200);
    REQUIRE(f.store.config()->callsign == "K1ABC");

    auto extended = station;
    extended.path = "/api/control/v1/station";
    extended.body =
        "{\"contract\":\"Wsprry-Control/1\",\"schema\":\"station\",\"target\":" +
        application::target(device, f.service.status().boot_id) +
        ",\"station\":{\"callsign\":\"AA0NT/09\",\"locator\":\"EM18IG\",\"power_dbm\":20}}";
    extended.headers["if-match"] = f.browser.revision();
    REQUIRE(
        f.api.handle(network_test::control_request(extended), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 8, 11)
            .status == 401);
    REQUIRE(f.api.handle(network_test::control_request(extended), provisioning::SoftApSurface::Normal, hostname, 8, 11).status ==
            200);
    REQUIRE(f.store.config()->callsign == "AA0NT/09");
    station.headers["if-match"] = f.browser.revision();
    REQUIRE(f.api.handle(network_test::control_request(station), provisioning::SoftApSurface::Normal, hostname, 8, 11).status ==
            200);

    auto preview = request("POST", "/api/control/v1/wspr-plan",
                           R"({"callsign":"<AA0NT>","locator":"EM18IG","power_dbm":20})");
    preview.headers["cookie"] = cookie;
    const auto generation = f.store.config_sequence();
    REQUIRE(f.api.handle(network_test::control_request(preview), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 8, 11)
                .status == 401);
    REQUIRE(f.api.handle(network_test::control_request(preview), provisioning::SoftApSurface::Normal, hostname, 8, 11).status ==
            200);
    REQUIRE(f.store.config_sequence() == generation);

    auto partial =
        request("POST", "/api/control/v1/config/update",
                "{\"schema\":\"config-update\",\"target\":" +
                    application::target(device, f.service.status().boot_id) +
                    ",\"mode\":\"merge\",\"config\":{\"allow_unqualified_frequency\":true}}");
    partial.headers["cookie"] = cookie;
    partial.headers["if-match"] = f.browser.revision();
    REQUIRE(
        f.api.handle(network_test::control_request(partial), provisioning::SoftApSurface::BlankReadOnly, hostname, 8, 11).status ==
        401);
    REQUIRE(f.api.handle(network_test::control_request(partial), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 8, 11)
                .status == 401);
    REQUIRE(f.api.handle(network_test::control_request(partial), provisioning::SoftApSurface::Normal, hostname, 8, 11).status ==
            200);
    REQUIRE(f.store.config()->allow_unqualified_frequency && f.store.config()->callsign == "K1ABC");

    auto hello=request("POST","/api/control/v1/unregistered","{}");hello.headers["cookie"]=cookie;
    REQUIRE(f.api.handle(network_test::control_request(hello),provisioning::SoftApSurface::Normal,hostname,9,12).status==404);
    auto malformed_hello=hello;malformed_hello.body="{invalid";
    REQUIRE(f.api.handle(malformed_hello,provisioning::SoftApSurface::Normal,hostname,9,19).status==404);
    auto refreshed_status = status;
    refreshed_status.headers["x-wsprrypico-session"] = std::string(32, '8');
    const auto refreshed =
        f.api.handle(network_test::control_request(refreshed_status), provisioning::SoftApSurface::Normal, hostname, 10, 17);
    REQUIRE(refreshed.status == 200);
    REQUIRE(refreshed.body_text().find("\"control_session\":\"" + std::string(session) + "\"") !=
            std::string::npos);
    auto conflicting_status = request("GET", "/api/control/v1/status");
    conflicting_status.headers.erase("origin");
    conflicting_status.headers["cookie"] = cookie;
    conflicting_status.headers["x-wsprrypico-session"] = std::string(32, '8');
    REQUIRE(f.api.handle(network_test::control_request(conflicting_status), provisioning::SoftApSurface::Normal, hostname, 10, 18)
                .status == 409);
    hello.headers["x-wsprrypico-session"] = std::string(32, '9');
    REQUIRE(f.api.handle(network_test::control_request(hello), provisioning::SoftApSurface::Normal, hostname, 10, 13).status ==
            404);

    auto logout = request("POST", "/local/v1/logout", "{}");
    logout.headers["cookie"] = cookie;
    const auto logged_out =
        f.api.handle(network_test::control_request(logout), provisioning::SoftApSurface::Normal, hostname, 11, 14);
    REQUIRE(logged_out.status == 200);
    REQUIRE(logged_out.set_cookie.find("Max-Age=0") != std::string::npos);
    REQUIRE(f.api.handle(network_test::control_request(status), provisioning::SoftApSurface::Normal, hostname, 12, 15).status ==
            401);

    network::HttpResponse injected;
    injected.set_cookie = "safe=value\r\nX-Injected: true";
    REQUIRE(injected.wire_headers().find("X-Injected") == std::string::npos);
}

void expired_challenge_bookkeeping_is_reused() {
    Fixture f;
    auto login = request("POST", "/local/v1/login",
                         "{\"version\":1,\"device_id\":\"" + std::string(device) +
                             "\",\"password\":\"wspr-0a60df\"}");
    auto admitted =
        f.api.handle(network_test::control_request(login), provisioning::SoftApSurface::ProvisionedPreClock, hostname, 1, 1);
    REQUIRE(admitted.status == 200);
    const auto cookie = admitted.set_cookie.substr(0, admitted.set_cookie.find(';'));

    for (unsigned i = 0; i < 3; ++i) {
        const auto nonce = std::string(31, '2') + static_cast<char>('2' + i);
        auto challenge = request("POST", "/local/v1/time/challenge",
                                 "{\"version\":1,\"device_id\":\"" + std::string(device) +
                                     "\",\"session_id\":\"" + std::string(session) +
                                     "\",\"nonce\":\"" + nonce + "\"}");
        challenge.headers["cookie"] = cookie;
        REQUIRE(f.api
                    .handle(challenge, provisioning::SoftApSurface::ProvisionedPreClock, hostname,
                            2 + i, 2 + i)
                    .status == 200);
        f.api.finish_request(2 + i, true);
        f.now += 10'000'000'001ULL;
    }
}
void test_tone_field_reconnect() {
    struct Engine : execution::RfEngine {
        standalone::DryRunEngine native;
        execution::PadObservation pad;
        unsigned schedules = 0;
        execution::PrepareResult prepare(const execution::Job&) override {
            return {true, {}};
        }
        bool schedules_locally() const override {
            return true;
        }
        bool schedule(const execution::Job& job, std::uint64_t at,
                      const execution::LocalStartConditions& c) override {
            pad = {++schedules, 1'000'000'000, 2, 12};
            return native.schedule(job, at, c);
        }
        execution::PadObservation pad_observation() const override {
            return pad;
        }
        bool begin(const execution::Job&, std::uint64_t) override {
            return false;
        }
        execution::EngineReport poll(std::uint64_t at) override {
            return native.poll(at);
        }
        bool disable(std::uint64_t at) override {
            return native.disable(at);
        }
        bool output_active() const override {
            return false;
        }
    } engine;
    auto limits = network_test::Fixture::physical_policy();
    limits.capability_engine = "pio-dma-gp2";
    Fixture f(&engine, limits);
    standalone::FrequencyPolicyEngine policy(engine, f.store, rf::minimum_frequency_nhz,
                                             rf::maximum_frequency_nhz);
    f.browser.test_tone_policy(policy);
    REQUIRE(f.clock.observe(1'800'000'000'000'000'000ULL, f.now, 1000, execution::LeapState::Normal));
    unsigned transaction = 1000;
    const auto send = [&](network::HttpRequest r) {
        return f.api.handle(r, provisioning::SoftApSurface::Normal, hostname, 2000, transaction++);
    };
    const auto login = [&]() {
        auto response = send(request("POST", "/local/v1/login",
                                     "{\"version\":1,\"device_id\":\"" + std::string(device) +
                                         "\",\"password\":\"wspr-0a60df\"}"));
        REQUIRE(response.status == 200);
        return response.set_cookie.substr(0, response.set_cookie.find(';'));
    };
    auto cookie = login();
    const auto target = application::target(device, f.service.status(false).boot_id);
    auto start = request("POST", "/api/control/v1/test-tone/start",
                         "{\"schema\":\"test-tone-start\",\"target\":" + target +
                             ",\"request_id\":\"" + std::string(32, '6') +
                             "\",\"tone\":{\"engine\":\"pio-dma-gp2\",\"carrier_hz\":5366200,"
                             "\"duration_ms\":1000,\"expected_drive_ma\":12}}");
    start.headers["if-match"] = f.browser.revision();
    start.headers["cookie"] = cookie;
    const auto accepted = send(start);
    REQUIRE(accepted.status == 202);
    const auto payload = accepted.body_text();
    const auto root = execution::json::parse(payload);
    REQUIRE(root);
    const auto job = root->get("job")->get("job_id")->string();
    auto logout = request("POST", "/local/v1/logout", "{}");
    logout.headers["cookie"] = cookie;
    REQUIRE(send(logout).status == 200);
    cookie = login();
    auto status =
        request("GET", "/api/control/v1/test-tone/status?device_id=" + std::string(device) +
                           "&boot_id=" + f.service.status(false).boot_id + "&job_id=" + job);
    status.headers["cookie"] = cookie;
    REQUIRE(send(status).status == 200 && engine.schedules == 1);
    auto stop = request("POST", "/api/control/v1/test-tone/stop",
                        "{\"schema\":\"test-tone-stop\",\"target\":" + target + ",\"job_id\":\"" +
                            job + "\"}");
    stop.headers["cookie"] = cookie;
    stop.headers["if-match"] = accepted.etag;
    REQUIRE(send(stop).status == 200 && !f.service.activity().owned);
}

} // namespace

int main() {
    test_tone_field_reconnect();
    {
        Fixture f;
        for (const auto surface : {provisioning::SoftApSurface::ProvisionedPreClock,
                                   provisioning::SoftApSurface::Normal}) {
            const auto root = f.api.handle(network_test::control_request(request("GET", "/")), surface, hostname, 0, 1);
            REQUIRE(root.status == 302 && root.location == "/wifi-host");
            for (const auto path : {"/station", "/wifi-host", "/radio", "/owner.html"}) {
                const auto page = f.api.handle(network_test::control_request(request("GET", path)), surface, hostname, 0, 2);
                REQUIRE(page.status == 200 && !page.static_parts.empty());
                REQUIRE(page.static_body.find("id=\"area-nav\"") != std::string_view::npos);
            }
        }
        const auto blank = f.api.handle(network_test::control_request(request("GET", "/")),
                                        provisioning::SoftApSurface::BlankReadOnly, hostname, 0, 3);
        REQUIRE(blank.status == 200 && blank.body_text().find("<form") == std::string::npos);
    }
    policy();
    expired_challenge_bookkeeping_is_reused();
}
