#include "application/resources.hpp"
#include "usb_local_fixture.hpp"
#include "network/local_usb_api.hpp"
#include "standalone/execution_profile.hpp"
#include "standalone/progress.hpp"
#include "usb/management_endpoint.hpp"
#include "usb/time_exchange.hpp"
#include "runtime/json.hpp"
#include "runtime/memory_budget.hpp"

#include <cstdlib>
#include <iostream>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::cerr << __LINE__ << ": " << #x << '\n';                                           \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)
using namespace wsprrypico;
namespace {
const std::string device(32, 'a'), boot(32, 'b'), session(32, 'c');
std::string frame(std::string body) {
    const auto n = body.size();
    std::string wire = "UMP1";
    for (int shift : {24, 16, 8, 0})
        wire.push_back(static_cast<char>(n >> shift));
    return wire + body;
}
std::string common(unsigned id, std::string_view operation) {
    return "{\"schema\":\"usb-management/1\",\"id\":" + std::to_string(id) +
           ",\"operation\":" + execution::json::quote(operation);
}
std::string bound(unsigned id, std::string_view operation) {
    return common(id, operation) + ",\"session\":" + execution::json::quote(session) +
           ",\"target\":{\"scope\":\"member\",\"device_id\":" + execution::json::quote(device) +
           ",\"boot_id\":" + execution::json::quote(boot) + "}";
}
void send(usb::ManagementEndpoint& endpoint, std::string body, std::uint64_t now = 1) {
    const auto wire = frame(std::move(body));
    // Every possible header boundary and UTF-8 byte is fragmented.
    for (auto byte : wire) {
        const auto b = static_cast<std::uint8_t>(byte);
        CHECK(endpoint.receive({&b, 1}, now) == 1);
        if (endpoint.closed())
            break;
    }
}
std::string drain(usb::ManagementEndpoint& endpoint) {
    std::string result;
    while (!endpoint.output().empty()) {
        const auto part = endpoint.output();
        // Short writes must retain exact suffixes, even inside escaped text.
        const auto count = std::min<std::size_t>(3, part.size());
        result.append(reinterpret_cast<const char*>(part.data()), count);
        endpoint.consume_output(count);
    }
    CHECK(result.starts_with("UMP1"));
    const auto payload = result.substr(8);
    std::size_t length = 0;
    for (unsigned i = 4; i < 8; ++i)
        length = length * 256 + static_cast<unsigned char>(result[i]);
    CHECK(length == payload.size());
    CHECK(execution::json::parse(payload));
    return payload;
}
std::uint64_t now_ns = 0;
std::uint64_t clock_now(void*) {
    return now_ns;
}
std::size_t free_memory() {
    return usb::ManagementEndpoint::memory_reserve;
}
usb::ManagementEndpoint* reclaim_endpoint = nullptr;
std::size_t priority_free = 0;
unsigned priority_reclaims = 0;
std::size_t priority_memory() {
    return priority_free;
}
void reclaim_management() {
    ++priority_reclaims;
    // A cleanup callback cannot recursively spend or reclaim the same reserve.
    CHECK(!execution::authoritative_memory_admitted(65536));
    reclaim_endpoint->disconnect();
    priority_free = 128824;
}
network::HttpRequest time_request(std::string method, std::string path, std::string body = {}) {
    network::HttpRequest r;
    r.method = std::move(method);
    r.path = std::move(path);
    r.body = std::move(body);
    return r;
}
void installer_progress_snapshot() {
    network_test::Fixture f;
    network_test::Flash drafts;
    standalone::Progress progress(drafts);
    CHECK(progress.load());
    f.api.progress_settings(progress);
    network_test::Media media;
    provisioning::ProfileStore profiles(media);
    provisioning::RuntimeProfile runtime;
    network_test::Platform platform;
    CHECK(profiles.load() && runtime.load(profiles, device, provisioning::BuildBundleState::Absent));
    provisioning::HostnameSettings hostname(profiles, runtime, platform, device, "test.local",
                                            "test.local");
    f.api.hostname_settings(hostname);
    auto config = *standalone::parse_config(network_test::config);
    config.pins.engine = hardware::PinPlan::Engine::I2c;
    config.pins.rf.reset();
    config.pins.i2c_pair = 1; // GP4/GP5
    config.pins.indicator = hardware::PinPlan::Indicator::External;
    config.pins.indicator_gp = 17;
    auto& si = config.si5351.emplace();
    si.synthesis.reference_hz = 25'000'000;
    si.synthesis.reference = rf::si5351::Reference::ExternalXa;
    si.synthesis.drive_ma = 8;
    si.synthesis.loopback = rf::si5351::Output::Clk2;
    si.loopback_input = 7;
    config.gps.emplace().enabled = true;
    CHECK(f.store.save(config));
    CHECK(standalone::parse_config(standalone::serialize_config(config)) == config);
    const auto before = f.flash.bytes;
    const auto draft_before = drafts.bytes;
    const auto revision = f.api.revision();
    const auto boot_id = f.service.status().boot_id;
    network::LocalUsbApi api(f.api);
    usb::ManagementEndpoint endpoint(device, boot_id, "test",
        [&](const auto& request, auto transaction) { return api.handle(request, transaction); },
        [&](auto transaction, bool delivered) { api.finish(transaction, delivered); });
    endpoint.connect(session);
    send(endpoint, common(1, "hello") + "}");
    (void)drain(endpoint);
    unsigned id = 1;
    const auto envelope = [&](std::string_view operation) {
        return common(id, operation) + ",\"session\":" + execution::json::quote(session) +
               ",\"target\":" + application::target(device, boot_id);
    };
    for (std::string_view resource : {"capabilities", "status", "config", "progress", "hostname",
                                      "standalone-frequency", "rf-calibration", "ntp-observations",
                                      "message-schedule", "progress"}) {
        ++id;
        send(endpoint, envelope("request") + ",\"method\":\"GET\",\"path\":\"/api/control/v1/" +
             std::string(resource) + "\",\"if_match\":\"\",\"body\":\"\"}");
        for (unsigned i = 0; endpoint.output().empty() && i < 128; ++i)
            endpoint.poll(1);
        const auto wire = drain(endpoint);
        const auto response = execution::json::parse(wire);
        CHECK(response->get("status")->integer() == 200 && response->get("delivery_required")->boolean());
        CHECK(response->get("target")->get("boot_id")->string() == boot_id);
        if (resource == "progress") {
            CHECK(response->get("etag")->string() == revision);
            const auto text = response->get("body")->string();
            const auto doc = execution::json::parse(text);
            CHECK(doc && text.find(config.password) == std::string::npos);
            CHECK(execution::json::fields(*doc, {"contract", "schema", "target", "draft_revision",
                "config_revision", "profile_revision", "fields", "last_receipt", "last_outcomes",
                "applied_station", "station", "station_complete", "complete", "apply_domains",
                "wspr_plan", "schedule_enabled", "schedule_suspended", "matches_applied"}));
            CHECK(doc->get("contract")->string() == "Wsprry-Control/1" &&
                  doc->get("schema")->string() == "progress");
            CHECK(doc->get("target")->raw == application::target(device, boot_id));
            CHECK(doc->get("config_revision")->string() == std::to_string(f.store.config_sequence()));
            CHECK(doc->get("profile_revision")->string() == "0");
            CHECK(doc->get("station")->raw == progress.station_fields(config));
            CHECK(doc->get("wspr_plan")->raw == application::wspr_plan(config));
            CHECK(doc->get("schedule_suspended")->raw == "false");
            CHECK(doc->get("complete")->boolean() && doc->get("station_complete")->boolean());
            CHECK(doc->get("matches_applied")->boolean() && !doc->get("schedule_enabled")->boolean());
            CHECK(doc->get("applied_station")->get("callsign")->string() == config.callsign);
            CHECK(doc->get("fields")->raw == "{}" && doc->get("last_receipt")->raw == "null");
            CHECK(doc->get("last_outcomes")->raw == "{}" && doc->get("draft_revision")->string() == "0");
            const auto domains = *doc->get("apply_domains");
            for (const auto key : {"all", "station", "network", "radio"})
                CHECK(domains.get(key)->boolean());
            CHECK(!domains.get("drive")->boolean());
        }
        send(endpoint, envelope("ack") + "}");
        const auto ack = drain(endpoint);
        const auto acknowledged = execution::json::parse(ack);
        CHECK(acknowledged->get("status")->integer() == 200 &&
              !acknowledged->get("delivery_required")->boolean() &&
              acknowledged->get("body")->string() == R"({"acknowledged":true})");
    }
    CHECK(!f.service.status().job_id && media.writes == 0);
    CHECK(f.flash.bytes == before && drafts.bytes == draft_before && f.store.config() == config);
    CHECK(f.service.status().boot_id == boot_id && f.api.revision() == revision);
    CHECK(!f.service.status().output_active && !f.service.status().owner_id);
}
void escaped_frame_limits() {
    std::string payload;
    unsigned finishes = 0;
    bool delivered = false;
    usb::ManagementEndpoint endpoint(
        device, boot, "test",
        [&](const network::HttpRequest&, std::uint64_t) {
            network::HttpResponse response{200, {}, "application/json", {}};
            response.generated_body = execution::make_response_source<execution::TextResponseSource>(payload);
            return response;
        },
        [&](std::uint64_t, bool success) {
            ++finishes;
            delivered = success;
        });
    const auto request =
        bound(2, "request") +
        ",\"method\":\"GET\",\"path\":\"/api/control/v1/config\",\"body\":\"\",\"if_match\":\"\"}";
    const auto start = [&] {
        endpoint.connect(session);
        send(endpoint, common(1, "hello") + "}");
        (void)drain(endpoint);
        send(endpoint, request);
    };
    const auto prepare = [&] {
        for (unsigned i = 0; i < 65 && endpoint.output().empty() && !endpoint.closed(); ++i)
            endpoint.poll(1);
    };
    start();
    prepare();
    const auto overhead = drain(endpoint).size();
    endpoint.disconnect();
    for (const auto length : {65536U, 65537U}) {
        const auto body_bytes = length - overhead;
        payload.assign(body_bytes / 6, '\0');
        payload.append(body_bytes % 6, 'x');
        const auto before = finishes;
        start();
        CHECK(endpoint.output().empty()); // Never publish a speculative length.
        prepare();
        if (length == 65536) {
            CHECK(!endpoint.closed());
            const auto wire = drain(endpoint);
            CHECK(wire.size() == length);
            CHECK(execution::json::parse(wire)->get("body")->string() == payload);
            CHECK(finishes == before);
            send(endpoint, bound(2, "ack") + "}");
            (void)drain(endpoint);
            CHECK(finishes == before + 1 && delivered);
        } else {
            CHECK(endpoint.closed() && endpoint.output().empty());
            CHECK(finishes == before + 1 && !delivered);
        }
    }
}
void generated_frames() {
    const auto expected = "{\"data\":" + execution::json::quote(std::string(12'000, '"')) + "}";

    unsigned finishes = 0;
    bool delivered = false;
    usb::ManagementEndpoint endpoint(
        device, boot, "test",
        [&](const network::HttpRequest&, std::uint64_t) {
            network::HttpResponse result{200, {}, "application/json", {}};
            result.generated_body = execution::make_response_source<execution::TextResponseSource>(expected);
            return result;
        },
        [&](std::uint64_t, bool success) {
            ++finishes;
            delivered = success;
        });
    endpoint.connect(session);
    send(endpoint, common(1, "hello") + "}");
    (void)drain(endpoint);
    const auto command =
        bound(2, "request") +
        ",\"method\":\"GET\",\"path\":\"/api/control/v1/config\",\"body\":\"\",\"if_match\":\"\"}";
    send(endpoint, command);
    CHECK(endpoint.busy() && endpoint.output().empty());
    const auto allocator = execution::allocate_input;
    execution::allocate_input = [](std::size_t) -> void* { return nullptr; };
    unsigned steps = 0;
    while (endpoint.output().empty() && steps++ < 64)
        endpoint.poll(1);
    CHECK(steps > 1 && steps <= 64 && !endpoint.closed());
    const auto wire = drain(endpoint);
    execution::allocate_input = allocator;
    const auto value = execution::json::parse(wire);
    CHECK(value && value->get("body")->string() == expected);
    CHECK(finishes == 0); // Sending the last byte still does not supply USB ACK authority.
    send(endpoint, bound(2, "ack") + "}");
    (void)drain(endpoint);
    CHECK(finishes == 1 && delivered);
    send(endpoint, bound(3, "request") + ",\"method\":\"GET\",\"path\":\"/api/control/v1/"
                                         "config\",\"body\":\"\",\"if_match\":\"\"}");
    CHECK(endpoint.output().empty());
    endpoint.poll(10001);
    CHECK(endpoint.closed() && endpoint.output().empty() && finishes == 2 && !delivered);
}
} // namespace
int main() {
    installer_progress_snapshot();
    escaped_frame_limits();
    generated_frames();
    unsigned handled = 0, delivered = 0, cancelled = 0;
    std::uint64_t last_transaction = 0;
    usb::ManagementEndpoint endpoint(
        device, boot, "test",
        [&](const network::HttpRequest& request, std::uint64_t transaction) {
            ++handled;
            CHECK(request.method == "GET");
            last_transaction = transaction;
            return network::HttpResponse{200, "{\"text\":\"name π \\\"ok\\\"\"}",
                                         "application/json", "revision"};
        },
        [&](std::uint64_t transaction, bool success) {
            CHECK(transaction == last_transaction);
            if (success)
                ++delivered;
            else
                ++cancelled;
        });
    const auto hello = [&] {
        endpoint.connect(session);
        send(endpoint, common(1, "hello") + "}");
        CHECK(!endpoint.closed());
        const auto reply = drain(endpoint);
        CHECK(reply.find("usb-management-discovery/1") != std::string::npos);
    };
    const auto request = [&](unsigned id) {
        send(endpoint, bound(id, "request") + ",\"method\":\"GET\",\"path\":\"/api/control/v1/"
                                              "status\",\"body\":\"\",\"if_match\":\"\"}");
    };
    hello();
    request(2);
    CHECK(handled == 1 && delivered == 0);
    const auto response = drain(endpoint);
    const auto parsed = execution::json::parse(response);
    CHECK(parsed->get("delivery_required")->boolean());
    CHECK(parsed->get("etag")->string() == "revision");
    CHECK(execution::json::parse(parsed->get("body")->string()));
    send(endpoint, bound(2, "ack") + "}");
    CHECK(delivered == 1);
    (void)drain(endpoint);
    request(3);
    (void)drain(endpoint);
    endpoint.disconnect();
    CHECK(cancelled == 1 && delivered == 1);
    hello();
    request(2);
    (void)drain(endpoint);
    endpoint.poll(10'001);
    CHECK(endpoint.closed() && cancelled == 2);
    hello();
    request(2);
    (void)drain(endpoint);
    auto wrong = bound(2, "ack") + "}";
    wrong.replace(wrong.find(session), session.size(), std::string(32, 'd'));
    send(endpoint, wrong);
    CHECK(endpoint.closed() && cancelled == 3 && delivered == 1);
    hello();
    send(endpoint, common(2, "hello") + ",\"id\":3}");
    CHECK(endpoint.closed()); // Duplicate member never reaches dispatch.
    hello();
    execution::available_memory = free_memory;
    request(2);
    CHECK(endpoint.closed()); // Management cannot spend the native execution reserve.
    execution::available_memory = nullptr;

    // Optional input, queued response and undelivered ACK state yield to the
    // native execution budget. Generic JSON admission never frees its own input.
    reclaim_endpoint = &endpoint;
    for (unsigned stage = 0; stage != 3; ++stage) {
        hello();
        const auto before_cancelled = cancelled;
        if (stage == 0) {
            const std::array<std::uint8_t, 8> header{'U', 'M', 'P', '1', 0, 0, 0x80, 0};
            CHECK(endpoint.receive(header, 1) == header.size());
        } else {
            request(2);
            if (stage == 2)
                (void)drain(endpoint);
        }
        const auto before_reclaims = priority_reclaims;
        priority_free = 32768;
        execution::available_memory = priority_memory;
        execution::reclaim_optional_memory = reclaim_management;
        CHECK(!execution::memory_admitted(65536));
        CHECK(priority_reclaims == before_reclaims && !endpoint.closed());
        CHECK(execution::authoritative_memory_admitted(65536));
        CHECK(priority_reclaims == before_reclaims + 1 && endpoint.closed());
        CHECK(cancelled == before_cancelled + (stage ? 1 : 0));
        CHECK(delivered == 1);
        execution::reclaim_optional_memory = nullptr;
        execution::available_memory = nullptr;
    }

    time::UtcDiscipline clock(clock_now, nullptr, standalone::clock_profile());
    time::ControllerTimeArbiter arbiter(clock, clock_now, nullptr, device);
    usb::TimeExchange time(arbiter, clock_now, nullptr);
    constexpr std::uint64_t utc = 1'800'000'000'000'000'000ULL;
    auto sample = time.handle(time_request("GET", "/api/usb/v1/time/sample"), 20);
    CHECK(sample.status == 200);
    const auto body = [&](std::string token, std::uint64_t uncertainty = 1'000'000) {
        return "{\"sample\":" + execution::json::quote(token) +
               ",\"utc_ns\":" + execution::json::quote(std::to_string(utc + now_ns)) +
               ",\"uncertainty_ns\":" + execution::json::quote(std::to_string(uncertainty)) +
               ",\"leap\":\"normal\"}";
    };
    CHECK(time.handle(time_request("POST", "/api/usb/v1/time/submit", body("wrong")), 21).status ==
          409);
    CHECK(time.handle(time_request("POST", "/api/usb/v1/time/submit", body("20")), 22).status ==
          409);
    (void)time.handle(time_request("GET", "/api/usb/v1/time/sample"), 23);
    CHECK(time.handle(time_request("POST", "/api/usb/v1/time/submit", body("23")), 24).status ==
          200);
    CHECK(arbiter.status().principal == "usb-physical");
    CHECK(clock.snapshot().state == execution::ClockState::Synchronized);
    (void)time.handle(time_request("GET", "/api/usb/v1/time/sample"), 25);
    now_ns += 2'000'000'001ULL;
    CHECK(time.handle(time_request("POST", "/api/usb/v1/time/submit", body("25")), 26).status ==
          409);
    CHECK(arbiter.observe(time::ObservationSource::Sntp, utc + now_ns, now_ns, 1'000'000,
                          execution::LeapState::Normal, {}));
    (void)time.handle(time_request("GET", "/api/usb/v1/time/sample"), 27);
    const auto preferred =
        time.handle(time_request("POST", "/api/usb/v1/time/submit", body("27")), 28);
    CHECK(preferred.status == 200 &&
          preferred.body.find("\"selected\":false") != std::string::npos);
    time.reset();
    CHECK(arbiter.status().source == time::ActiveTimeSource::Sntp);
    CHECK(standalone::execution_profile(true).max_events == 512);
    CHECK(standalone::execution_profile(true).max_job_duration_ns == 3'600'000'000'000ULL);
    CHECK(standalone::execution_profile(true).maximum_arm_uncertainty_ns == UINT64_MAX);
    CHECK(standalone::execution_profile(true).maximum_holdover_age_ns == 3'600'000'000'000ULL);
    std::cout << "USB framing, ACK ownership, memory refusal and time lifecycle passed\n";
}
