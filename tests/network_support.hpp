#pragma once
#include "network/api.hpp"
#include "standalone/dry_run_engine.hpp"
#include "encoding/message_wire.hpp"
#include "runtime/sha256.hpp"
#include <atomic>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#define REQUIRE(x)                                                                                 \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::cerr << __LINE__ << ": " #x "\n";                                                 \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)
namespace network_test {
using namespace wsprrypico;
// Typed native-core fixture only. Each call allocates a fresh identity; replay
// tests continue to own their exact byte digests. No HTTP or external carrier.
inline execution::Response internal_command(execution::JobService &service,std::string operation,
    execution::RequestBody body={},std::string principal="test",std::string session=std::string(32,'1'),
    std::string_view payload={}) {
    static std::atomic<std::uint64_t> sequence{0};
    const auto next=++sequence;REQUIRE(next);
    std::string id(32,'0');
    for(unsigned i=0;i<16;++i)id[31-i]="0123456789abcdef"[(next>>(i*4))&15];
    execution::Request request;request.principal=std::move(principal);request.session_id=std::move(session);
    request.request_id=id;request.operation=std::move(operation);request.body=std::move(body);
    const std::string digest=std::string(payload)+request.operation+id;
    request.payload_digest=execution::sha256(std::span(reinterpret_cast<const std::uint8_t*>(digest.data()),digest.size()));
    return service.handle_internal(std::move(request));
}
inline execution::Response internal_message(execution::JobService &service,const std::string &body,
    std::string principal="cert",std::string session=std::string(32,'a')) {
    const auto value=execution::json::parse(body);
    const auto message=value?encoding::decode_message(*value):std::nullopt;
    if(!message){execution::Response result;result.error=execution::ErrorCode::InvalidMessage;return result;}
    auto compiled=encoding::compile_message(*message,service.config().max_events,service.config().max_job_duration_ns);
    if(!compiled.job){execution::Response result;result.error=execution::ErrorCode::InvalidMessage;return result;}
    return internal_command(service,"LOAD",std::move(*compiled.job),std::move(principal),std::move(session),body);
}
// Current control request producer for API behavioral tests. The independent
// control_contract_tests use raw requests to verify missing/old contract refusal.
inline network::HttpRequest control_request(network::HttpRequest request) {
    if (request.method != "GET" &&
        (request.path.starts_with("/api/control/v1/") || request.path == "/api/usb/v1/wifi")) {
        const auto root = execution::json::parse(request.body_view());
        if (root && root->type() == '{' && !root->get("contract")) {
            std::string body(request.body_view());
            const auto position = root->raw.offset() - request.body_view().offset() + 1;
            body.insert(position, "\"contract\":\"Wsprry-Control/1\"" +
                                      std::string(execution::json::fields(*root, {}) ? "" : ","));
            request.body = std::move(body);
            request.buffered_body.reset();
            request.selected_body.reset();
        }
    }
    return request;
}

// Serialize a current update from the fixture's private stored configuration.
// This is a test producer, not a protocol adapter or runtime fallback.
inline std::string configuration_update(std::string config,
                                        std::string boot = std::string(31, '0') + '1') {
    if (const auto root = execution::json::parse(config); root && root->get("version")) {
        const auto at = config.find("\"version\"");
        const auto end = config.find(',', at);
        if (end != std::string::npos)
            config.erase(at, end - at + 1);
    }
    // The frequency resource owns this field independently of configuration.
    if (const auto at = config.find("\"wspr_dial_frequency_hz\""); at != std::string::npos) {
        const auto end = config.find(',', at);
        if (end != std::string::npos)
            config.erase(at, end - at + 1);
        else
            config.erase(at - 1, config.size() - at);
    }
    return "{\"schema\":\"config-update\",\"target\":{\"scope\":\"member\",\"device_id\":"
           "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"boot_id\":" +
           execution::json::quote(boot) + "},\"mode\":\"merge\",\"config\":" + config + "}";
}
template <std::size_t Size> struct FixtureFlash : standalone::Flash {
    std::array<std::uint8_t, Size> bytes{};
    bool fail = false;
    FixtureFlash() {
        bytes.fill(255);
    }
    bool read(std::size_t offset, std::span<std::uint8_t> data) override {
        if (offset + data.size() > bytes.size())
            return false;
        std::copy_n(bytes.begin() + offset, data.size(), data.begin());
        return true;
    }
    bool erase(std::size_t offset) override {
        if (fail || offset + 4096 > bytes.size())
            return false;
        std::fill_n(bytes.begin() + offset, 4096, 255);
        return true;
    }
    bool program(std::size_t offset, std::span<const std::uint8_t> data) override {
        if (fail || offset + data.size() > bytes.size())
            return false;
        std::copy(data.begin(), data.end(), bytes.begin() + offset);
        return true;
    }
};
using Flash = FixtureFlash<16384>;
struct Clock : execution::Clock {
    const execution::Clock* selected = nullptr;
    std::uint64_t now = 1'000'000'000, utc = 1'800'000'000'000'000'000ULL, uncertainty = 1000;
    execution::ClockSnapshot snapshot() const override {
        if (selected)
            return selected->snapshot();
        return {execution::ClockState::Synchronized, utc + now, now, uncertainty, 0,
                execution::LeapState::Normal,        {}};
    }
};
struct Identity : execution::IdentitySource {
    unsigned boot = 0;
    explicit Identity(unsigned initial = 0) : boot(initial) {}
    std::string new_boot_id() override {
        return std::string(31, '0') + std::to_string(++boot);
    }
};
struct Network : network::NetworkControl {
    bool enabled = true;
    std::optional<bool> pending;
    unsigned applied = 0;
    bool request_enabled(bool value) override {
        pending = value;
        return true;
    }
    void finish_request(bool idle) override {
        if (pending && idle) {
            enabled = *pending;
            ++applied;
        }
        pending.reset();
    }
    bool set_enabled(bool value) override {
        enabled = value;
        return true;
    }
    std::string operations_status() const override {
        return std::string("{\"enabled\":") + (enabled ? "true" : "false") +
               ",\"link_status\":3,\"ipv4\":\"127.0.0.1\",\"configured_hostname\":\"wsprrypico-"
               "test.local\","
               "\"mdns_state\":\"active\",\"mdns_reason\":\"\"}";
    }
    std::string status() const override {
        return std::string("{\"enabled\":") + (enabled ? "true" : "false") +
               ",\"test_pending\":" + (pending ? "true" : "false") +
               ",\"test_applied\":" + std::to_string(applied) +
               ",\"link_status\":3,\"ipv4\":\"127.0.0.1\"}";
    }
};
struct Fixture {
    Flash flash;
    standalone::Store store{flash};
    Clock clock;
    standalone::DryRunEngine engine;
    Identity identities;
    static execution::ServiceConfig physical_policy() {
        execution::ServiceConfig config;
        config.capability_engine = "pio-dma-simulated-worker";
        return config;
    }
    execution::JobService service{clock, engine, identities, physical_policy()};
    standalone::Scheduler scheduler{store, service};
    Network network;
    network::BrowserApi api;
    Fixture(unsigned boot = 0, std::string device = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
            execution::RfEngine* observer = nullptr,
            execution::ServiceConfig policy = physical_policy())
        : identities(boot),
          service(clock, observer ? *observer : engine, identities, policy),
          api(service, store, scheduler, network, device, "test-firmware") {
        REQUIRE(store.load());
    }
};
inline std::string config =
    R"({"version":1,"enabled":false,"station":{"callsign":"AA0NT","locator":"EM18","power_dbm":37},"wifi":{"ssid":"test-network","password":"test-password","ntp_ipv4":"192.0.2.1"},"schedules":[{"period_s":120,"phase_s":0}]})";
} // namespace network_test
