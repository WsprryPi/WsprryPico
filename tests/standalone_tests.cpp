#include "provisioning/led_schedule_fixture.hpp"
#include "rf/stream_engine.hpp"
#include "standalone/dry_run_engine.hpp"
#include "standalone/frequency_policy_engine.hpp"
#include "standalone/heap_probe.hpp"
#include "standalone/scheduler.hpp"
#include "standalone/execution_profile.hpp"
#include "time/mapping.hpp"
#include "time/ntp_client.hpp"
#include "time/controller_time.hpp"
#include "time/utc_discipline.hpp"
#include "time/server_lookup.hpp"
#include "time/sntp.hpp"
#include "rf/inhibited_rf_engine.hpp"
#include "runtime/json.hpp"
#include "runtime/memory_budget.hpp"
#include "history_fixture_crypto.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>

using namespace wsprrypico;
#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::cerr << __LINE__ << ": " #condition "\n";                                         \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)
namespace {
const std::string example =
    R"({"version":1,"enabled":true,"station":{"callsign":"AA0NT","locator":"EM18","power_dbm":37},"wifi":{"ssid":"test-network","password":"test-password","ntp_ipv4":"192.0.2.1"},"schedules":[{"period_s":120,"phase_s":0}]})";
template <std::size_t N> struct TestFlash : standalone::Flash {
    std::array<std::uint8_t, N> bytes;
    int budget = -1;
    unsigned erases = 0;
    bool read_fail = false;
    TestFlash() {
        bytes.fill(255);
    }
    bool read(std::size_t offset, std::span<std::uint8_t> data) override {
        if (read_fail || offset > bytes.size() || data.size() > bytes.size() - offset)
            return false;
        std::copy_n(bytes.begin() + offset, data.size(), data.begin());
        return true;
    }
    bool erase(std::size_t offset) override {
        CHECK(offset % 4096 == 0 && offset <= bytes.size() - 4096);
        ++erases;
        for (std::size_t i = 0; i < 4096; ++i) {
            if (budget == 0)
                return false;
            bytes[offset + i] = 255;
            if (budget > 0)
                --budget;
        }
        return true;
    }
    bool program(std::size_t offset, std::span<const std::uint8_t> page) override {
        CHECK(offset % 256 == 0 && page.size() == 256 && offset <= bytes.size() - 256);
        for (std::size_t i = 0; i < page.size(); ++i) {
            if (budget == 0)
                return false;
            CHECK((bytes[offset + i] & page[i]) == page[i]);
            bytes[offset + i] &= page[i];
            if (budget > 0)
                --budget;
        }
        return true;
    }
};
using MemoryFlash = TestFlash<16384>;
void lookup_tests() {
    time::ServerLookup lookup;
    CHECK(!lookup.begin(0));
    lookup.link(true);
    const auto old = lookup.begin(1);
    CHECK(old && !lookup.begin(2));
    lookup.link(false);
    lookup.link(true);
    CHECK(!lookup.begin(3)); // Old callback storage must not be reused.
    CHECK(!lookup.finish(*old, true, 4));
    CHECK(!lookup.ready());
    const auto fresh = lookup.begin(5);
    CHECK(fresh && *fresh != *old);
    CHECK(!lookup.finish(*old, true, 6));
    CHECK(lookup.pending());
    CHECK(lookup.finish(*fresh, true, 7));
    CHECK(lookup.ready());
    CHECK(!lookup.begin(60'000'006));
    const auto refresh = lookup.begin(60'000'007);
    CHECK(refresh);
    CHECK(!lookup.finish(*refresh, false, 60'000'008));
    CHECK(lookup.ready()); // Temporary DNS loss preserves the last known address.
    CHECK(!lookup.begin(65'000'007));
    CHECK(lookup.begin(65'000'008));
    lookup.link(false);
    CHECK(!lookup.ready());

    // A healthy association must survive repeated pool DNS rotation opportunities
    // for the entire calibration span. Lack of a fresh packet restores refresh.
    time::ServerLookup retained;
    retained.link(true);
    const auto first = retained.begin(0, true);
    CHECK(first && retained.finish(*first, true, 1, true));
    for (std::uint64_t seconds = 64; seconds <= 2048; seconds += 64)
        CHECK(!retained.begin(seconds * 1'000'000, true));
    const auto lost = retained.begin(2'100'000'000, false);
    CHECK(lost);
    // A late response from the current peer while DNS is in flight wins the
    // race; the returned address must not discard its recovered measurements.
    CHECK(!retained.finish(*lost, true, 2'100'000'001, true));
    CHECK(retained.ready() && !retained.pending());
    const auto expired = retained.begin(2'200'000'000, false);
    CHECK(expired && retained.finish(*expired, true, 2'200'000'001, false));
    retained.link(false);
    retained.link(true);
    const auto reconnected = retained.begin(2'200'000'002, true);
    CHECK(reconnected && retained.finish(*reconnected, true, 2'200'000'003, true));
}
void config_tests() {
    const auto valid = standalone::parse_config(example);
    CHECK(valid);
    auto six = *valid;
    six.locator = "EM18AA";
    six.callsign = "AA0NT/P";
    CHECK(standalone::parse_config(standalone::serialize_config(six)) == six);
    auto omitted = example;
    const std::string time_member = ",\"ntp_ipv4\":\"192.0.2.1\"";
    omitted.erase(omitted.find(time_member), time_member.size());
    const auto defaults = standalone::parse_config(omitted);
    CHECK(defaults && defaults->ntp_ipv4 == "pool.ntp.org");
    CHECK(standalone::parse_config(standalone::serialize_config(*defaults)) == defaults);
    CHECK(standalone::parse_config(standalone::serialize_config(*valid)) == valid);
    auto bad = [&](std::string from, std::string to) {
        auto text = example;
        const auto pos = text.find(from);
        CHECK(pos != text.npos);
        text.replace(pos, from.size(), to);
        CHECK(!standalone::parse_config(text));
    };
    bad("\"version\":1", "\"version\":2");
    bad("\"version\":1", "\"version\":1,\"other\":1");
    bad("\"enabled\":true", "\"enabled\":1");
    bad("\"enabled\":true", "\"enabled\":true,\"enabled\":false");
    bad("AA0NT", "aa0nt");
    bad("EM18", "EM18xx");
    for (auto grid : {"EM18A", "EM18AAA", "EM18AY", "EM18ZA", "SM18AA"})
        bad("EM18", grid);
    bad(":37", ":38");
    bad(":37", ":-1");
    bad(":37", ":3.7e1");
    bad("test-password", "short");
    bad("test-network", "");
    bad("192.0.2.1", "127.0.0.1");
    bad("192.0.2.1", "224.0.0.1");
    bad("192.0.2.1", "192.000.2.1");
    bad("192.0.2.1", "192.0.2.999");
    for (const auto* literal : {"0x7f000001", "0xe0000001", "0xC0000201", "0xC0.0.2.1"})
        bad("192.0.2.1", literal);
    for (const auto* name : {"time.example.net", "wspr5.local", "time.example.net."}) {
        auto named = *valid;
        named.ntp_ipv4 = name;
        CHECK(standalone::parse_config(standalone::serialize_config(named)) == named);
    }
    for (const auto* name : {"-bad.example", "bad-.example", "bad..example", "bad.example..",
                             "https://time.example", "time.example:123", "bad name"})
        bad("192.0.2.1", name);
    bad("192.0.2.1", std::string(64, 'a') + ".example");
    bad(":120", ":0");
    bad(":120", ":121");
    bad(":120", ":3600000000");
    bad("\"phase_s\":0", "\"phase_s\":120");
    bad("\"phase_s\":0", "\"phase_s\":1");
    bad("[{\"period_s\":120,\"phase_s\":0}]", "[]");
    auto c = *valid;
    c.schedules = {{240, 0}, {240, 120}};
    CHECK(standalone::parse_config(standalone::serialize_config(c)));
    c.schedules = {{240, 0}, {360, 120}}; // Intersect at 480 seconds.
    CHECK(!standalone::parse_config(standalone::serialize_config(c)));
    c.schedules.assign(9, {120, 0});
    CHECK(!standalone::parse_config(standalone::serialize_config(c)));
    CHECK(!standalone::parse_config(std::string(1801, ' ')));
}
void storage_tests() {
    MemoryFlash flash;
    standalone::Store store(flash);
    CHECK(store.load() && store.healthy() && !store.config());
    CHECK(store.config_sequence() == 0 && store.config_offset() == 0 &&
          store.config_record_size() == 2048 && store.cursor_sequence() == 0 &&
          store.cursor_offset() == 0 && store.cursor_record_size() == 256);
    auto c = *standalone::parse_config(example);
    c.locator = "EM18AA";
    c.callsign = "PJ4/AA0NT";
    CHECK(store.save(c));
    CHECK(store.config_sequence() == 1 && store.config_offset() == 0);
    // A checksum-valid record from the overlapping layout must not be
    // reinterpreted: its omitted newer watermark could permit replay.
    auto legacy = flash;
    legacy.bytes[7] = '1';
    std::uint32_t crc = 0xffffffffU;
    for (std::size_t i = 0; i < 2044; ++i) {
        crc ^= legacy.bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
    }
    crc = ~crc;
    for (unsigned i = 0; i < 4; ++i)
        legacy.bytes[2044 + i] = static_cast<std::uint8_t>(crc >> (8 * i));
    standalone::Store old_layout(legacy);
    CHECK(!old_layout.load() && !old_layout.save(c));
    CHECK(store.reserve(100));
    CHECK(store.cursor_sequence() == 1 && store.cursor_offset() == 0);
    CHECK(!store.reserve(100) && !store.reserve(99));
    for (std::uint64_t i = 101; i < 180; ++i) {
        standalone::Store reboot(flash);
        CHECK(reboot.load() && reboot.config() == c && reboot.watermark() == i - 1);
        CHECK(reboot.reserve(i));
    }
    CHECK(flash.erases == 4); // One sector erase per sixteen reservations.
    for (unsigned i = 0; i < 8; ++i) {
        c.enabled = !c.enabled;
        CHECK(store.save(c));
        standalone::Store reboot(flash);
        CHECK(reboot.load() && reboot.config() == c);
    }
    // Interrupt every byte boundary of a configuration record. A complete
    // prior record or a latched storage fault is acceptable; partial data is not.
    MemoryFlash baseline;
    standalone::Store initial(baseline);
    CHECK(initial.load() && initial.save(c));
    auto changed = c;
    changed.callsign = "K1ABC";
    for (int cut = 0; cut < 2048; ++cut) {
        auto broken = baseline;
        standalone::Store writer(broken);
        CHECK(writer.load());
        broken.budget = cut;
        CHECK(!writer.save(changed));
        broken.budget = -1;
        standalone::Store reboot(broken);
        if (reboot.load())
            CHECK(reboot.config() == c);
    }
    // A torn watermark can never release a later schedule for replay.
    CHECK(initial.reserve(100));
    for (int cut = 0; cut < 256; ++cut) {
        auto broken = baseline;
        standalone::Store writer(broken);
        CHECK(writer.load());
        broken.budget = cut;
        CHECK(!writer.reserve(200));
        broken.budget = -1;
        standalone::Store reboot(broken);
        if (reboot.load())
            // An unwritten trailing 0xff checksum byte may already match
            // erased flash: a complete verified new record is also safe.
            CHECK((reboot.watermark() == 100 && cut == 0) || reboot.watermark() == 200);
        else
            CHECK(!reboot.reserve(200));
    }
    auto corrupt = baseline;
    corrupt.bytes[8192 + 32] ^= 1;
    standalone::Store damaged(corrupt);
    CHECK(!damaged.load() && !damaged.reserve(500));
    auto bad_config = baseline;
    bad_config.bytes[32] ^= 1;
    standalone::Store config_fault(bad_config);
    CHECK(!config_fault.load() && !config_fault.save(c));
    // Power loss while rotating a populated watermark bank: never lose the
    // newest durable watermark, even if conservative recovery requires repair.
    MemoryFlash rotation;
    standalone::Store rotating(rotation);
    CHECK(rotating.load());
    for (unsigned i = 1; i <= 32; ++i)
        CHECK(rotating.reserve(i));
    for (int cut : {0, 1, 255, 256, 2048, 4095, 4096, 4097, 4351}) {
        auto broken = rotation;
        standalone::Store writer(broken);
        CHECK(writer.load());
        broken.budget = cut;
        CHECK(!writer.reserve(33));
        broken.budget = -1;
        standalone::Store reboot(broken);
        if (reboot.load())
            CHECK(reboot.watermark() == 32);
    }
    flash.read_fail = true;
    standalone::Store unreadable(flash);
    CHECK(!unreadable.load());
}
struct Clock : execution::Clock {
    execution::ClockSnapshot value{execution::ClockState::Synchronized,
                             time::sntp_min_utc_ns,
                             0,
                             1'000'000,
                             0,
                             execution::LeapState::Normal,
                             {}};
    execution::ClockSnapshot snapshot() const override {
        return value;
    }
    void advance(std::uint64_t ns) {
        std::uint64_t elapsed{};
        CHECK(time::elapsed_utc(ns, value.rate_ppb, elapsed));
        value.utc_now_ns += elapsed;
        value.monotonic_now_ns += ns;
    }
};
struct Identity : execution::IdentitySource {
    std::string new_boot_id() override {
        return std::string(32, 'a');
    }
};
struct Engine : execution::RfEngine {
    execution::InhibitedRfEngine backing;
    unsigned prepared = 0, began = 0;
    std::size_t preparation_bytes = 32768;
    std::size_t preparation_memory_bytes(const execution::Job&) const override {
        return preparation_bytes;
    }
    bool reject = false, active = false, disable_allowed = true;
    execution::Job job;
    execution::PrepareResult prepare(const execution::Job& j) override {
        ++prepared;
        job = j;
        return {!reject, {}};
    }
    bool begin(const execution::Job& j, std::uint64_t start) override {
        ++began;
        return backing.begin(j, start);
    }
    execution::EngineReport poll(std::uint64_t now) override {
        return backing.poll(now);
    }
    bool disable(std::uint64_t deadline) override {
        return disable_allowed && backing.disable(deadline);
    }
    bool output_active() const override {
        return active;
    }
};
constexpr std::uint32_t selected_test_frequency_hz = 3'568'600;
standalone::Config scheduled_config() {
    auto config = *standalone::parse_config(example);
    config.wspr_dial_frequency_hz = selected_test_frequency_hz;
    return config;
}
void live_config_tests() {
    MemoryFlash flash;
    standalone::Store store(flash);
    CHECK(store.load() && store.save(scheduled_config()));
    Clock clock;
    Engine engine;
    Identity identities;
    execution::JobService service(clock, engine, identities);
    standalone::Scheduler scheduler(store, service);
    const auto storage = scheduler.command("STORAGE");
    CHECK(storage.find("\"config\":{\"sequence\":\"1\",\"latest_offset\":0,") != std::string::npos);
    CHECK(storage.find("\"watermark\":{\"sequence\":\"0\",\"latest_offset\":0,") !=
          std::string::npos);
    auto current = *store.config();
    current.power_dbm = 20;
    const auto save = [&] {
        return scheduler.command("CONFIG " + standalone::serialize_config(current));
    };
    CHECK(save().find("\"reboot_required\":false") != std::string::npos);
    CHECK(store.config()->power_dbm == 20);
    current.ntp_ipv4 = "time.example.net";
    CHECK(save().find("\"reboot_required\":true") != std::string::npos);
    current.power_dbm = 23;
    CHECK(save().find("\"reboot_required\":true") != std::string::npos);
    (void)scheduler.command("STOP");
    current.ntp_ipv4 = "192.0.2.1";
    CHECK(save().find("\"reboot_required\":false") != std::string::npos);
    CHECK(scheduler.status().find("\"suspended\":true") != std::string::npos);
    const auto sequence = store.config_sequence();
    CHECK(save().find("\"reboot_required\":false") != std::string::npos);
    CHECK(store.config_sequence() == sequence); // Healthy no-op does not write.
    auto changed = current;
    changed.power_dbm = 27;
    flash.budget = 0;
    CHECK(!store.save(changed) && !store.healthy());
    const auto damaged = flash.bytes;
    CHECK(save().find("storage_fault") != std::string::npos);
    CHECK(store.config_sequence() == sequence && flash.bytes == damaged);
}
void reset_guard_tests() {
    MemoryFlash flash;
    standalone::Store store(flash);
    CHECK(store.load());
    auto config = scheduled_config();
    config.enabled = false;
    CHECK(store.save(config));
    Clock clock;
    Engine engine;
    Identity identity;
    execution::JobService service(clock, engine, identity);
    standalone::Scheduler scheduler(store, service);
    CHECK(scheduler.reset_permitted());
    engine.active = true;
    service.reset();
    CHECK(service.status().state == execution::State::Failed);
    CHECK(!scheduler.reset_permitted());
    engine.active = false;
    CHECK(!scheduler.idle() && scheduler.reset_permitted());
    // Merely querying eligibility must leave the output fault latched.
    CHECK(service.status().state == execution::State::Failed);
    config.enabled = true;
    CHECK(store.save(config));
    CHECK(!scheduler.reset_permitted());
}

void configuration_fault_reset_tests() {
    MemoryFlash flash;
    standalone::Store store(flash);
    auto config = scheduled_config();
    config.enabled = false;
    CHECK(store.load() && store.save(config));
    Clock clock;
    Engine engine;
    Identity identity;
    execution::JobService service(clock, engine, identity);
    standalone::Scheduler scheduler(store, service);
    config.pins.rf = 28;
    engine.disable_allowed = false;
    CHECK(scheduler.command("CONFIG " + standalone::serialize_config(config))
              .find("output_disable_failed") != std::string::npos);
    CHECK(service.status().state == execution::State::Empty);
    CHECK(scheduler.hardware_application_failed() && scheduler.hardware_restart_required());
    CHECK(!scheduler.idle() && scheduler.reset_permitted());
    // Eligibility alone is not output confirmation. Both Console reset checks
    // must still refuse while the physical disable adapter reports failure.
    CHECK(!engine.disable(clock.value.monotonic_now_ns + 100'000'000ULL));
    engine.disable_allowed = true;
    CHECK(engine.disable(clock.value.monotonic_now_ns + 100'000'000ULL));
    CHECK(scheduler.reset_permitted());
    CHECK(service.output_inhibited() && scheduler.hardware_application_failed());
    CHECK(scheduler.command("CONFIG " + standalone::serialize_config(config)).find("busy") !=
          std::string::npos);
    engine.active = true;
    CHECK(!scheduler.reset_permitted());
    engine.active = false;
    config.enabled = true;
    CHECK(store.save(config) && !scheduler.reset_permitted());
    config.enabled = false;
    CHECK(store.save(config) && scheduler.reset_permitted());
    flash.budget = 0;
    CHECK(!store.save(config) && !store.healthy() && !scheduler.reset_permitted());
}

void scheduler_tests() {
    constexpr auto ns = 1'000'000'000ULL;
    MemoryFlash flash;
    standalone::Store store(flash);
    CHECK(store.load());
    auto schedule_config = scheduled_config();
    schedule_config.locator = "EM18AA";
    schedule_config.schedules = {{240, 0}};
    CHECK(store.save(schedule_config));
    Clock clock;
    clock.advance(236 * ns); // Five seconds before the next WSPR start.
    const auto start = clock.value.utc_now_ns + 5 * ns;
    Engine engine;
    Identity identity;
    execution::JobService service(clock, engine, identity);
    standalone::Scheduler scheduler(store, service);
    scheduler.poll();
    CHECK(service.status().state == execution::State::Armed && store.watermark() == start);
    CHECK(engine.prepared == 1 && engine.job.events.size() == 162);
    CHECK(engine.job.total_duration_ns == 110'592'000'000ULL);
    CHECK(engine.job.events[0].frequency_nhz == 3'570'099'267'578'125ULL);
    CHECK(scheduler.status().find("\"schedule_dial_frequency_nhz\":\"" +
                                  std::to_string(std::uint64_t{selected_test_frequency_hz} * ns) +
                                  "\"") != std::string::npos);
    CHECK(scheduler.command("CONFIG " + example).find("busy") != std::string::npos);
    for (int i = 0; i < 10; ++i)
        scheduler.poll();
    CHECK(engine.prepared == 1);
    clock.advance(5 * ns);
    scheduler.poll();
    CHECK(engine.began == 1);
    clock.advance(110'592'000'000ULL);
    scheduler.poll();
    CHECK(service.status().state == execution::State::Complete && !service.status().owner_id);
    // After a reboot and a backwards time step, an already reserved occurrence
    // remains suppressed even though it would otherwise be in the arm window.
    standalone::Store recovered(flash);
    CHECK(recovered.load());
    clock.value.utc_now_ns = start - 5 * ns;
    Engine other;
    execution::JobService fresh(clock, other, identity);
    standalone::Scheduler reboot(recovered, fresh);
    reboot.poll();
    CHECK(other.prepared == 0);
    clock.advance(240 * ns);
    reboot.poll();
    CHECK(other.prepared == 1);
    clock.advance(5 * ns);
    reboot.poll();
    CHECK(other.began == 1);
    clock.advance(111 * ns);
    reboot.poll();
    auto json = execution::json::parse(reboot.status());
    CHECK(json);
    CHECK(reboot.status().find("test-password") == std::string::npos);
    CHECK(reboot.command("CONFIG " + example).find("\"reboot_required\":false") !=
          std::string::npos);
    clock.advance(4 * ns);
    reboot.poll();
    CHECK(other.prepared == 2); // Saving unchanged network settings permits the next slot.
    // Every unavailable/unsafe source must leave flash and engine untouched.
    {
        MemoryFlash f;
        standalone::Store s(f);
        auto config = scheduled_config();
        config.callsign = "AA0NT/ABC";
        config.locator = "EM18AA";
        CHECK(s.load() && s.save(config));
        const auto erases = f.erases;
        Clock clk;
        clk.advance(116 * ns);
        Engine e;
        execution::JobService jobs(clk, e, identity);
        standalone::Scheduler unsupported(s, jobs);
        unsupported.poll();
        CHECK(e.prepared == 0 && s.watermark() == 0 && f.erases == erases);
        CHECK(!jobs.status().owner_id && !jobs.status().output_active);
        CHECK(unsupported.status().find("UNSUPPORTED_MODE") != std::string::npos);
    }
    for (unsigned fault = 0; fault < 5; ++fault) {
        MemoryFlash f;
        standalone::Store s(f);
        CHECK(s.load() && s.save(scheduled_config()));
        Clock clk;
        clk.advance(116 * ns);
        if (fault == 0)
            clk.value.state = execution::ClockState::Unsynchronized;
        if (fault == 1)
            clk.value.uncertainty_ns = 2'000'000;
        if (fault == 2)
            clk.value.leap = execution::LeapState::Unknown;
        if (fault == 3)
            clk.value.utc_now_ns = std::numeric_limits<std::uint64_t>::max();
        if (fault == 4)
            clk.advance(4 * ns); // Too late: never catch up.
        Engine e;
        execution::JobService svc(clk, e, identity);
        standalone::Scheduler sched(s, svc);
        sched.poll();
        CHECK(e.prepared == 0 && s.watermark() == 0);
    }
    // A failed durable reservation must not even prepare RF, and a failed
    // preparation must never retry the reserved occurrence.
    for (bool storage_fault : {false, true}) {
        MemoryFlash f;
        standalone::Store s(f);
        CHECK(s.load() && s.save(scheduled_config()));
        Clock clk;
        clk.advance(116 * ns);
        Engine e;
        e.reject = !storage_fault;
        execution::JobService svc(clk, e, identity);
        standalone::Scheduler sched(s, svc);
        if (storage_fault)
            f.budget = 20;
        sched.poll();
        sched.poll();
        CHECK(e.prepared == (storage_fault ? 0U : 1U) && e.began == 0);
        CHECK(!svc.status().owner_id);
    }
    // External ownership cannot be stolen, even by an enabled schedule.
    MemoryFlash f;
    standalone::Store s(f);
    CHECK(s.load() && s.save(scheduled_config()));
    Clock clk;
    clk.advance(116 * ns);
    Engine e;
    execution::JobService svc(clk, e, identity);
    standalone::Scheduler sched(s, svc);
    execution::Request req;
    req.principal = "usb-physical";
    req.payload_digest.fill(1);
    req.session_id = std::string(32, 'c');
    req.request_id = std::string(32, '1');
    req.operation = "HELLO";
    req.body = execution::HelloBody{{"native-execution/1"}};
    CHECK(svc.handle(req).ok);
    req.request_id = std::string(32, '2');
    req.operation = "CLAIM";
    req.body = execution::ClaimBody{std::string(32, 'b'), 60000};
    CHECK(svc.handle(req).ok);
    sched.poll();
    CHECK(e.prepared == 0 && s.watermark() == 0);
    CHECK(sched.command("CONFIG " + example).find("busy") != std::string::npos);
    CHECK(sched.command("STOP").find("external_owner") != std::string::npos);
    CHECK(svc.status().owner_id == std::string(32, 'b'));
    CHECK(sched.status().find("\"owner_id\":\"" + std::string(32, 'b') + "\"") !=
          std::string::npos);
    CHECK(!sched.reset_permitted());
    clk.advance(61 * ns);
    svc.poll();
    CHECK(sched.reset_permitted());
}
void put(std::span<std::uint8_t> bytes, std::uint64_t value) {
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[bytes.size() - i - 1] = static_cast<std::uint8_t>(value >> (8 * i));
}
std::array<std::uint8_t, 48> reply(std::uint64_t nonce, std::uint64_t unix_seconds) {
    std::array<std::uint8_t, 48> bytes{};
    bytes[0] = 0x24;
    bytes[1] = 1;
    bytes[3] = 0xec;
    put(std::span(bytes).subspan(24, 8), nonce);
    for (auto offset : {16, 32, 40})
        put(std::span(bytes).subspan(offset, 4), (unix_seconds + 2'208'988'800ULL) & 0xffffffffULL);
    return bytes;
}
void sntp_tests() {
    constexpr auto ns = 1'000'000'000ULL;
    std::uint64_t mono = 0;
    auto now = [](void* p) { return *static_cast<std::uint64_t*>(p); };
    time::UtcDiscipline clock(now, &mono, standalone::clock_profile());
    time::Sntp source(clock);
    for (unsigned i = 0; i < 3; ++i) {
        mono = i * 2 * ns;
        const auto packet = source.request(mono, i + 1);
        CHECK(packet[0] == 0x23);
        mono += 2'000'000;
        const auto response = reply(i + 1, 1'800'000'000 + i * 2);
        CHECK(source.receive(response, mono));
        CHECK((clock.snapshot().state == execution::ClockState::Synchronized) == (i >= 2));
        CHECK(!source.receive(response, mono));
    }
    CHECK(clock.snapshot().utc_now_ns / ns == 1'800'000'004);
    mono += 181 * ns;
    CHECK(clock.snapshot().state == execution::ClockState::Holdover);
    source.remove(0, mono);
    CHECK(!source.apply(mono));
    CHECK(clock.snapshot().state == execution::ClockState::Holdover);
    mono += 3420 * ns;
    CHECK(clock.snapshot().state == execution::ClockState::Unsynchronized);
}
void sntp_poll_schedule_test() {
    // The production profile uses the engine's bounded initial burst and a
    // 64-second normal poll; the configured outage timeout is independent.
    std::uint64_t mono = 0;
    auto now = [](void* p) { return *static_cast<std::uint64_t*>(p); };
    time::UtcDiscipline clock(now, &mono);
    time::Sntp source(clock);
    for (unsigned i = 0; i < 10; ++i) {
        CHECK(source.scheduled_request(0, mono, i + 1));
        const auto next = source.status(0, mono).next_poll_ns;
        CHECK(!source.scheduled_request(0, next - 1, i + 2));
        CHECK(next - mono >= (i < 7 ? 2 : 64) * 1'000'000'000ULL);
        mono = next;
    }
}

void campaign_controls_test() {
    constexpr auto ns = 1'000'000'000ULL;
    auto config = scheduled_config();
    config.expires_utc_s = time::sntp_min_utc_ns / ns + 231; // Too short for the 121-second slot.
    CHECK(standalone::parse_config(standalone::serialize_config(config)) == config);
    MemoryFlash flash;
    standalone::Store store(flash);
    CHECK(store.load() && store.save(config));
    Clock clock;
    clock.advance(116 * ns);
    Engine engine;
    Identity identity;
    execution::JobService service(clock, engine, identity);
    standalone::Scheduler scheduler(store, service);
    scheduler.poll();
    CHECK(engine.prepared == 0 && store.watermark() == 0);
    config.expires_utc_s += 1;
    CHECK(store.save(config));
    scheduler.poll();
    CHECK(engine.prepared == 1 && service.status().state == execution::State::Armed);
    CHECK(scheduler.command("STOP").find("\"ok\":true") != std::string::npos);
    CHECK(scheduler.idle());
    clock.advance(120 * ns);
    scheduler.poll();
    CHECK(engine.prepared == 1);
    CHECK(scheduler.status().find("\"suspended\":true") != std::string::npos);
    standalone::Store reboot(flash);
    CHECK(reboot.load() && reboot.config()->expires_utc_s == config.expires_utc_s);
    config.expires_utc_s = std::numeric_limits<std::uint64_t>::max();
    CHECK(!standalone::parse_config(standalone::serialize_config(config)));
}
void consumer_led_schedule_test() {
    constexpr auto ns = 1'000'000'000ULL;
    for (const bool initially_suspended : {false, true}) {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.enabled = false;
        CHECK(store.load() && store.save(config));
        Clock clock;
        clock.advance(116 * ns);
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler ordinary(store, service);
        if (initially_suspended)
            CHECK(ordinary.command("STOP").find("\"ok\":true") != std::string::npos);
        provisioning::LedScheduleFixture fixture;
        CHECK(fixture.begin(store, service, ordinary));
        ordinary.poll();
        CHECK(engine.prepared == 0);
        fixture.poll();
        CHECK(engine.prepared == 1 && service.status().state == execution::State::Armed);
        CHECK(ordinary.status().find("\"suspended\":true") != std::string::npos);
        CHECK(fixture.stop()->find("\"ok\":true") != std::string::npos);
        CHECK(!service.status().owner_id && !engine.output_active());
        CHECK(!fixture.begin(store, service, ordinary));
        clock.advance(120 * ns);
        fixture.poll();
        CHECK(engine.prepared == 1);
        CHECK(store.config()->callsign == config.callsign && store.config()->pins == config.pins &&
              store.config()->ssid == config.ssid && store.config()->password == config.password);
    }
    MemoryFlash flash;
    standalone::Store store(flash);
    auto config = scheduled_config();
    config.enabled = false;
    CHECK(store.load() && store.save(config));
    Clock clock;
    clock.advance(119 * ns);
    Engine engine;
    Identity identity;
    execution::JobService service(clock, engine, identity);
    standalone::Scheduler ordinary(store, service);
    provisioning::LedScheduleFixture fixture;
    clock.value.state = execution::ClockState::Unsynchronized;
    CHECK(!fixture.begin(store, service, ordinary) && !store.config()->enabled);
    clock.value.state = execution::ClockState::Synchronized;
    CHECK(fixture.begin(store, service, ordinary));
    fixture.poll();
    CHECK(engine.prepared == 0); // Skip the boundary too close to arm safely.
    clock.advance(117 * ns);
    fixture.poll();
    CHECK(engine.prepared == 1 && service.status().state == execution::State::Armed);
    CHECK(fixture.stop()->find("\"ok\":true") != std::string::npos);
}
void autonomous_test() {
    constexpr auto ns = 1'000'000'000ULL;
    std::uint64_t mono = 0;
    auto now = [](void* p) { return *static_cast<std::uint64_t*>(p); };
    const auto config = standalone::clock_profile(180);
    time::UtcDiscipline clock(now, &mono, config);
    time::Sntp sntp(clock);
    MemoryFlash flash;
    standalone::Store store(flash);
    auto timed_config = scheduled_config();
    timed_config.ntp_timeout_s = 180;
    CHECK(store.load() && store.save(timed_config));
    standalone::DryRunEngine engine;
    Identity identity;
    const auto capabilities = standalone::execution_profile(false, 180);
    execution::JobService service(clock, engine, identity, capabilities);
    standalone::Scheduler scheduler(store, service);
    scheduler.poll();
    CHECK(service.status().state == execution::State::Empty);
    for (unsigned i = 0; i < 3; ++i) {
        mono = i * ns;
        (void)sntp.request(mono, 51 + i);
        mono += 2'000'000;
        auto response = reply(51 + i, time::sntp_min_utc_ns / ns + 114 + i);
        put(std::span(response).subspan(36, 4), 12345);
        put(std::span(response).subspan(44, 4), 12345);
        CHECK(sntp.receive(response, mono));
    }
    const auto sample = clock.snapshot();
    const auto start_utc = time::sntp_min_utc_ns + 121 * ns;
    const auto start_mono = sample.monotonic_now_ns + start_utc - sample.utc_now_ns;
    CHECK(start_mono % 1000 == 0); // Real PIO alarm must accept this mapping.
    scheduler.poll();
    CHECK(service.status().state == execution::State::Armed);
    mono = start_mono + 1000; // Inhibited lifecycle simulation permits a late poll.
    scheduler.poll();
    CHECK(service.status().state == execution::State::Running);
    mono = start_mono + 1000 + 110'592'000'000ULL;
    scheduler.poll();
    CHECK(service.status().state == execution::State::Armed && !engine.output_active());
    CHECK(clock.snapshot().state == execution::ClockState::Holdover);
    // A second frame can launch inside the configured three-minute grace.
    std::uint64_t second_start = 0;
    CHECK(time::inverse(clock.snapshot(), start_utc + 120 * ns, second_start));
    mono = second_start + 1000;
    scheduler.poll();
    CHECK(service.status().state == execution::State::Running);
    mono = second_start + 1000 + 110'592'000'000ULL;
    scheduler.poll();
    CHECK(service.status().state == execution::State::Complete && !engine.output_active());
    // Accepted frames finish; after the grace expires, no further job starts.
    mono += 120 * ns;
    scheduler.poll();
    CHECK(service.status().state == execution::State::Complete);
    CHECK(store.watermark() == start_utc + 120 * ns);
    CHECK(clock.snapshot().state == execution::ClockState::Unsynchronized);
    // UTC uncertainty continues growing across admission and launch, but
    // it is informational for first-party standalone schedules.
    {
        std::uint64_t tick = 0;
        time::UtcDiscipline aged(now, &tick, config);
        CHECK(aged.observe(time::sntp_min_utc_ns + 116 * ns, tick, 499'900'000,
                           execution::LeapState::Normal));
        MemoryFlash memory;
        standalone::Store persisted(memory);
        CHECK(persisted.load() && persisted.save(scheduled_config()));
        standalone::DryRunEngine guarded;
        execution::JobService guarded_service(aged, guarded, identity, capabilities);
        standalone::Scheduler local(persisted, guarded_service);
        local.poll();
        CHECK(guarded_service.status().state == execution::State::Armed);
        tick = 5 * ns;
        local.poll();
        CHECK(aged.snapshot().uncertainty_ns > 500'000'000ULL);
        CHECK(guarded_service.status().state == execution::State::Running);
        CHECK(!guarded.output_active()); // Inhibited simulation never asserts RF.
    }
    // Before-launch source loss must suppress even the simulated execution.
    Clock fake;
    standalone::DryRunEngine dry;
    const execution::Job short_job{std::string(32, 'd'), "rf-events/1", "tone", ns, {}, false};
    CHECK(dry.schedule(short_job, ns, {&fake, fake.value.utc_now_ns + ns, 1'000'000, 0}));
    fake.advance(ns);
    fake.value.state = execution::ClockState::Unsynchronized;
    CHECK(dry.poll(ns).state == execution::EngineState::Missed && !dry.output_active());
}
void standalone_memory_admission_test() {
    static bool reclaimed;
    static unsigned reclaim_calls;
    for (const bool sufficient_after_reclaim : {false, true}) {
        reclaimed = false;
        reclaim_calls = 0;
        MemoryFlash flash;
        standalone::Store store(flash);
        CHECK(store.load() && store.save(scheduled_config()));
        Clock clock;
        clock.advance(116 * 1'000'000'000ULL);
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        execution::available_memory = []() -> std::size_t { return reclaimed ? 81920 : 64000; };
        execution::reclaim_optional_memory = [] { ++reclaim_calls; };
        if (sufficient_after_reclaim)
            execution::reclaim_optional_memory = [] {
                ++reclaim_calls;
                reclaimed = true;
            };
        scheduler.poll();
        execution::available_memory = nullptr;
        execution::reclaim_optional_memory = nullptr;
        CHECK(reclaim_calls == 1);
        CHECK(engine.prepared == (sufficient_after_reclaim ? 1U : 0U));
        CHECK(service.status().state ==
              (sufficient_after_reclaim ? execution::State::Armed : execution::State::Empty));
        if (!sufficient_after_reclaim) {
            CHECK(!service.status().owner_id && !engine.output_active());
            CHECK(scheduler.status().find("INTERNAL_ERROR") != std::string::npos);
        }
    }
}
// The real RF planner and frequency-policy adapter, with a sink that records
// admission but never emits RF. Scheduler builds the actual 162 WSPR events.
struct AdmissionSink : rf::BlockSink {
    unsigned arms = 0, submissions = 0;
    std::uint64_t epoch = 0;
    bool stop(std::uint64_t) override {
        return true;
    }
    bool submit(std::uint64_t, std::uint64_t, std::span<const std::uint32_t>,
                std::uint64_t) override {
        ++submissions;
        return true;
    }
    bool schedules_locally() const override {
        return true;
    }
    bool arm(std::uint64_t value, std::uint64_t, std::uint64_t, rf::LaunchGuard = {}) override {
        ++arms;
        epoch = value;
        return true;
    }
    rf::SinkReport poll(std::uint64_t) override {
        return {arms ? execution::EngineState::Armed : execution::EngineState::Idle, epoch};
    }
    bool output_active() const override {
        return false;
    }
};
void standalone_production_memory_admission_test() {
    static std::size_t free_bytes, reclaimed_bytes;
    static unsigned reclaims;
    AdmissionSink sizing_sink;
    rf::StreamEngine sizing_engine(sizing_sink);
    execution::Job shape;
    for (unsigned i = 0; i < 162; ++i)
        CHECK(shape.events.push_back({0, 1, true, rf::base_nhz}));
    const auto required = 32768 + sizing_engine.preparation_memory_bytes(shape);
    CHECK(required < 56840 && required > 32768);
    for (const auto initial : {required - 1, required, std::size_t{56840}}) {
        for (const bool reclaim : {false, true}) {
            MemoryFlash flash;
            standalone::Store store(flash);
            CHECK(store.load() && store.save(scheduled_config()));
            Clock clock;
            clock.advance(116 * 1'000'000'000ULL);
            AdmissionSink sink;
            rf::StreamEngine engine(sink);
            standalone::FrequencyPolicyEngine policy(engine, store, rf::minimum_frequency_nhz,
                                                     rf::maximum_frequency_nhz);
            Identity identity;
            execution::JobService service(clock, policy, identity);
            standalone::Scheduler scheduler(store, service);
            CHECK(service.preparation_memory_bytes(shape) ==
                  engine.preparation_memory_bytes(shape));
            free_bytes = initial;
            reclaimed_bytes = reclaim ? required : initial;
            reclaims = 0;
            execution::available_memory = [] { return free_bytes; };
            execution::reclaim_optional_memory = [] {
                ++reclaims;
                free_bytes = reclaimed_bytes;
            };
            scheduler.poll();
            execution::available_memory = nullptr;
            execution::reclaim_optional_memory = nullptr;
            const bool accepted = initial >= required || reclaim;
            CHECK(scheduler.last_load_stage() == (accepted ? 4U : 2U));
            CHECK(sink.arms == (accepted ? 1U : 0U));
            CHECK(sink.submissions == (accepted ? 2U : 0U));
            CHECK(!sink.output_active());
            CHECK(reclaims == (initial < required ? 1U : 0U));
            CHECK(service.status().state == (accepted ? execution::State::Armed : execution::State::Empty));
            if (!accepted) {
                CHECK(!service.status().owner_id);
                const auto watermark = store.watermark();
                CHECK(watermark > 0);
                scheduler.poll();
                CHECK(store.watermark() == watermark && sink.arms == 0);
            }
            CHECK(engine.disable(clock.value.monotonic_now_ns));
        }
    }
    // An oversized estimate must fail without overflow, preparation or output.
    MemoryFlash flash;
    standalone::Store store(flash);
    CHECK(store.load() && store.save(scheduled_config()));
    Clock clock;
    clock.advance(116 * 1'000'000'000ULL);
    Engine engine;
    engine.preparation_bytes = SIZE_MAX;
    Identity identity;
    execution::JobService service(clock, engine, identity);
    standalone::Scheduler scheduler(store, service);
    execution::available_memory = [] { return SIZE_MAX; };
    scheduler.poll();
    execution::available_memory = nullptr;
    CHECK(scheduler.last_load_stage() == 2 && engine.prepared == 0);
    CHECK(service.status().state == execution::State::Empty && !service.status().owner_id);
}
void gray_line_solar_reference_tests() {
    // Independently evaluated NOAA Meeus/J2000 calculator, retrieved 2026-11-11:
    // https://gml.noaa.gov/grad/solcalc/main.js
    // SHA256 3832956f24724eafacf9e18173b9299b1554d6252bed0784d9c9aca6d9f54856
    // calcAzEl at UTC with refraction disabled; production retains the existing
    // fractional-year NOAA approximation. 0.7 degree comparison tolerance is
    // an algorithm regression bound, not physical or opening-time accuracy.
    struct Reference {
        std::uint64_t utc;
        std::int32_t latitude, longitude;
        double elevation;
    };
    for (const auto& r : std::initializer_list<Reference>{
             {1773986400ULL, 0, 0, -1.87672935},
             {1774008000ULL, 0, 0, 88.14124809},
             {1774029600ULL, 0, 0, 1.83972869},
             {1782068400ULL, 400000000, -1050000000, 73.43266090},
             {1797879600ULL, 400000000, -1050000000, 26.56082878},
             {1782000000ULL, 800000000, 0, 13.43797884},
             {1797854400ULL, 800000000, 0, -13.43763934},
             {1782000000ULL, -800000000, 0, -33.43740947},
             {1797854400ULL, -800000000, 0, 33.43692392},
             {1782000000ULL, 900000000, 1800000000, 23.43771591},
             {1797854400ULL, -900000000, -1800000000, 23.43730897},
             {1835395200ULL, -400000000, 1800000000, 57.72533037},
             {1835438400ULL, 400000000, -1800000000, -57.53813833},
             {4102444799ULL, 510000000, 0, -61.99847137},
             {1735689600ULL, 0, 0, -66.98664364},
         }) {
        const auto solar =
            time::gps::solar_position({r.latitude, r.longitude, 0}, r.utc * 1'000'000'000ULL);
        CHECK(solar && std::abs(solar->elevation_degrees - r.elevation) < 0.7);
        CHECK(solar->daily_minimum_degrees <= solar->elevation_degrees + 1e-9 &&
              solar->daily_maximum_degrees >= solar->elevation_degrees - 1e-9);
    }
    CHECK(!time::gps::solar_position({900000001, 0, 0}, 1'774'004'400'000'000'000ULL));
    CHECK(!time::gps::solar_position({0, 0, 0}, 0));
}
void gray_line_scheduler_tests() {
    constexpr std::uint64_t ns = 1'000'000'000ULL;
    standalone::GrayLinePeriod boundary;
    boundary.enabled = true;
    CHECK(boundary.qualifies(-6.0));
    CHECK(!boundary.qualifies(6.0));
    CHECK(!boundary.qualifies(std::nextafter(-6.0, -7.0)));
    CHECK(boundary.qualifies(std::nextafter(-6.0, -5.0)));
    CHECK(boundary.qualifies(std::nextafter(6.0, 5.0)));
    CHECK(!boundary.qualifies(std::nextafter(6.0, 7.0)));
    boundary.enabled = false;
    CHECK(!boundary.qualifies(0));
    // Local equatorial morning, 2026-03-20 11:00 UTC. The ordinary night
    // policy is deliberately closed by 09:00, while the wide morning window
    // overrides it. GPS absence must not create an ordinary fallback.
    for (unsigned scenario = 0; scenario < 10; ++scenario) {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto c = scheduled_config();
        c.locator = "JJ00AA";
        c.gps.emplace();
        c.gps->enabled = true;
        c.gray_line.morning = {true, -90000, 90000, 7'038'600, {}};
        c.gray_line.evening = {true, -90000, 90000, 10'138'700, {}};
        c.gray_line.gps = scenario == 1 || scenario == 2 || scenario >= 8;
        if (scenario == 3)
            c.gray_line = {};
        if (scenario == 4)
            c.gray_line.morning.upper_mdeg = -89000;
        if (scenario == 7)
            c.gray_line.morning.wspr_dial_frequency_hz = 1'234'567;
        if (scenario == 5)
            c.gps->daylight = hardware::GpsSettings::Daylight::NightManual;
        CHECK(store.load() && store.save(c));
        standalone::Store restored(flash);
        CHECK(restored.load() && restored.config()->gray_line == c.gray_line);
        Clock clock;
        clock.value.utc_now_ns =
            (scenario == 6 ? 1'774'027'200ULL : 1'774'004'400ULL) * ns - 4 * ns;
        // Align fixture to a real 120-second start second, independently of poll.
        clock.value.utc_now_ns = clock.value.utc_now_ns / (120 * ns) * (120 * ns) + 117 * ns;
        clock.value.monotonic_now_ns = 116 * ns;
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(restored, service);
        if (scenario == 2)
            scheduler.gps_position(time::gps::Position{0, 0, 80 * ns});
        if (scenario == 8)
            scheduler.gps_position(time::gps::Position{1'000'000'000, 0, 116 * ns});
        if (scenario == 9)
            scheduler.gps_position(time::gps::Position{0, 0, 117 * ns});
        const bool admitted = scenario != 1 && scenario != 2 && scenario != 7 && scenario < 8;
        CHECK(scheduler.next_wspr_start().has_value() == admitted);
        scheduler.poll();
        CHECK(engine.prepared == (admitted ? 1U : 0U));
        CHECK((restored.watermark() != 0) == admitted);
        if (!admitted)
            CHECK(!service.status().owner_id);
        if (admitted) {
            CHECK(engine.job.events.size() == 162);
            const auto tone = engine.job.events[0].frequency_nhz;
            const auto ordinary = standalone::wspr_tones(*c.wspr_dial_frequency_hz);
            const auto morning = standalone::wspr_tones(7'038'600);
            const auto evening = standalone::wspr_tones(10'138'700);
            const auto contains = [tone](const auto& tones) {
                return std::find(tones->begin(), tones->end(), tone) != tones->end();
            };
            CHECK(scenario == 3 || scenario == 4 ? contains(ordinary)
                  : scenario == 6                ? contains(evening)
                                                 : contains(morning));
        }
    }
    // A real known sunrise-adjacent pair: the first start is below -0.833°,
    // the second above it. Ordinary policy is open, so falling back would
    // transmit an occurrence that must be rejected as a whole.
    {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto c = scheduled_config();
        c.callsign = "PJ4/AA0NT";
        c.locator = "JJ00AA";
        c.gray_line.morning = {true, -90000, -833, {}, {}};
        CHECK(store.load() && store.save(c));
        Clock clock;
        clock.value.utc_now_ns = 1'773'986'641ULL * ns - 5 * ns;
        clock.value.monotonic_now_ns = 116 * ns;
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        CHECK(!scheduler.next_wspr_start());
        scheduler.poll();
        CHECK(engine.prepared == 0 && store.watermark() == 0 && !service.status().owner_id);
    }
    for (const auto mode : {"qrss", "fskcw", "dfcw"}) {
        for (unsigned fault = 0; fault < 3; ++fault) {
            MemoryFlash flash;
            standalone::Store store(flash);
            auto c = scheduled_config();
            c.enabled = false;
            c.locator = "JJ00AA";
            c.gray_line.morning = {true, -90000, 90000, {}, 7'039'000'000'000'000ULL};
            if (fault == 1)
                c.gray_line.morning.message_frequency_nhz = 1;
            if (fault == 2)
                c.gray_line.morning.message_frequency_nhz = UINT64_MAX;
            CHECK(store.load() && store.save(c));
            Clock clock;
            clock.value.utc_now_ns = 1'774'004'400ULL * ns;
            clock.value.monotonic_now_ns = 116 * ns;
            standalone::MessageSchedule message;
            message.enabled = true;
            message.start_minute = ((clock.value.utc_now_ns + 5 * ns) / 60000000000ULL) % 60;
            message.start_second = ((clock.value.utc_now_ns + 5 * ns) / 1000000000ULL) % 60;
            message.repeat_minutes = 60 / 60;
            auto& m = message.message;
            m.job_id = std::string(32, 'a');
            m.mode = mode;
            m.text = "A";
            m.mark_frequency_nhz = 10'140'000'000'000'000ULL;
            m.space_frequency_nhz =
                m.mode == "fskcw" ? m.mark_frequency_nhz - 5 * ns : m.mark_frequency_nhz + 5 * ns;
            m.dot_ns = ns;
            m.dash_ns = 3 * ns;
            m.intra_gap_ns = ns;
            m.character_gap_ns = 3 * ns;
            m.word_gap_ns = 7 * ns;
            CHECK(store.save_message_schedule(message));
            Engine engine;
            Identity identity;
            execution::JobService service(clock, engine, identity);
            standalone::Scheduler scheduler(store, service);
            CHECK(scheduler.next_message_start().has_value() == (fault == 0));
            scheduler.poll();
            if (fault)
                CHECK(engine.prepared == 0 && store.watermark() == 0 && !service.status().owner_id);
            else {
                CHECK(engine.prepared == 1);
                for (const auto& event : engine.job.events)
                    if (event.rf_on)
                        CHECK(
                            event.frequency_nhz == 7'039'000'000'000'000ULL ||
                            (m.mode == "dfcw" && event.frequency_nhz == 7'039'005'000'000'000ULL) ||
                            (m.mode == "fskcw" && event.frequency_nhz == 7'038'995'000'000'000ULL));
            }
        }
    }
    // Independently tabulated equatorial sunrise is -1.88 degrees here.
    // Exercise either side of both bounds, disabled branches, prolonged polar
    // windows in both hemispheres, and unsupported UTC through production status.
    struct SelectionCase {
        std::uint64_t utc;
        std::int32_t latitude, lower, upper;
        bool morning, evening;
        const char* selection;
        bool prolonged;
    };
    for (const auto& test : std::initializer_list<SelectionCase>{
             {1773986400, 0, -3000, -1000, true, true, "morning", false},
             {1773986400, 0, -1000, 0, true, true, "ordinary", false},
             {1773986400, 0, -4000, -3000, true, true, "ordinary", false},
             {1773986400, 0, -3000, -1000, false, true, "ordinary", false},
             {1774029600, 0, 1000, 3000, true, true, "evening", false},
             {1774029600, 0, 1000, 3000, true, false, "ordinary", false},
             {1782021600, 900000000, 20000, 30000, true, true, "morning", true},
             {1797854400, -900000000, 20000, 30000, true, true, "evening", true},
             {1782021600, -900000000, -30000, -20000, true, true, "morning", true},
             {4102444800, 0, -90000, 90000, true, true, "waiting_for_time", false},
         }) {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto c = scheduled_config();
        c.gps.emplace();
        c.gps->enabled = true;
        c.gray_line.gps = true;
        c.gray_line.morning = {test.morning, test.lower, test.upper, {}, {}};
        c.gray_line.evening = {test.evening, test.lower, test.upper, {}, {}};
        CHECK(store.load() && store.save(c));
        Clock clock;
        clock.value.utc_now_ns = test.utc * ns;
        clock.value.monotonic_now_ns = 116 * ns;
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        scheduler.gps_position(time::gps::Position{test.latitude, 0, 116 * ns});
        const auto status_text = scheduler.gray_line_status();
        const auto status = *execution::json::parse(status_text);
        if (status.get("selection")->string() != test.selection)
            std::cerr << "UTC " << test.utc << ": expected " << test.selection << ", got "
                      << status_text << '\n';
        CHECK(status.get("selection")->string() == test.selection);
        CHECK(status.get("prolonged_window")->boolean() == test.prolonged);
        CHECK(store.watermark() == 0 && !service.status().owner_id);
    }
    standalone::GrayLine settings;
    auto encoded = standalone::serialize_gray_line(settings);
    CHECK(standalone::parse_gray_line(*execution::json::parse(encoded)) == settings);
    for (const auto invalid : {"null", "[]", "{}"})
        CHECK(!standalone::parse_gray_line(execution::json::Value{invalid}));
    for (const auto replacement : {"true", "-6000.0", "-6e3", "-90001", "6000"}) {
        auto bad = encoded;
        const auto offset = bad.find("-6000");
        bad.replace(offset, 5, replacement);
        const auto parsed_bad = execution::json::parse(bad);
        CHECK(!parsed_bad || !standalone::parse_gray_line(*parsed_bad));
    }
    auto bad = encoded;
    bad.insert(1, "\"extra\":true,");
    CHECK(!standalone::parse_gray_line(*execution::json::parse(bad)));
}
void gps_daylight_scheduler_tests() {
    constexpr std::uint64_t ns = 1'000'000'000ULL;
    // Polar summer/winter exercise the actual scheduler without inventing
    // sunrise events; absent, stale and future fixes cannot admit either policy.
    for (const bool summer : {false, true})
        for (const bool day : {false, true})
            for (unsigned fix = 0; fix < 7; ++fix) {
                MemoryFlash flash;
                standalone::Store store(flash);
                auto config = scheduled_config();
                config.gps.emplace();
                using Daylight = hardware::GpsSettings::Daylight;
                const bool manual = fix >= 4;
                config.gps->enabled = !manual || fix == 6;
                config.gps->daylight = manual ? (day ? Daylight::DayManual : Daylight::NightManual)
                                               : (day ? Daylight::Day : Daylight::Night);
                if (manual)
                    config.locator = fix == 4 ? "RR99" : "RR99XX";
                CHECK(store.load() && store.save(config));
                Clock clock;
                clock.value.utc_now_ns = (summer ? 1'782'043'200ULL : 1'797'854'400ULL) * ns - 4 * ns;
                clock.value.monotonic_now_ns = 116 * ns;
                Engine engine;
                Identity identity;
                execution::JobService service(clock, engine, identity);
                standalone::Scheduler scheduler(store, service);
                if (fix > 0 && fix < 4)
                    scheduler.gps_position(time::gps::Position{
                        890'000'000, 0,
                        fix == 2 ? 85 * ns : fix == 3 ? 117 * ns : 116 * ns});
                if (fix == 6)
                    scheduler.gps_position(time::gps::Position{-890'000'000, 0, 116 * ns});
                const bool allowed = (fix == 1 || manual) && day == summer;
                CHECK(scheduler.next_wspr_start().has_value() == allowed);
                scheduler.poll();
                CHECK(engine.prepared == (allowed ? 1U : 0U));
                CHECK((store.watermark() != 0) == allowed);
                if (!allowed)
                    CHECK(!service.status().owner_id && !engine.output_active());
            }
}
// Drive the native scheduler and terminal observer with the fixture clock and RF engine.
void history_run(std::string_view pi, std::string call, std::string grid, char boot, unsigned generation, unsigned count) {
    history::Id device{};
    history::BootRecord scope{};
    CHECK(history::parse_hex(std::string(32, '1'), device));
    CHECK(history::parse_hex(pi, scope.enrollment.pi));
    CHECK(history::parse_hex(std::string(32, '3'), scope.enrollment.assignment));
    CHECK(history::parse_hex(std::string(32, boot), scope.boot));
    scope.enrollment.epoch = 1;
    scope.generation = generation;
    scope.enrollment.key.fill(0x55);
    history::Sender sender(device, &testing::history_mac);
    sender.scope(&scope);
    MemoryFlash flash;
    standalone::Store store(flash);
    auto config = scheduled_config();
    config.callsign = call;
    config.locator = grid;
    config.schedules = {{240, 0}, {240, 120}};
    const bool synth = boot == 'c' || boot == 'd';
    config.gps.emplace();
    config.gps->enabled = config.gps->pairing_qualified = true;
    config.gps->automatic_rf_calibration = boot == 'a';
    config.manual_correction_ppb = 1000;
    if (synth) {
        config.pins.engine = hardware::PinPlan::Engine::I2c;
        config.pins.rf.reset();
        config.pins.i2c_pair = 1;
        config.si5351.emplace();
        config.si5351->synthesis = {25'000'000, rf::si5351::Reference::ExternalXa, {},
                                    rf::si5351::Output::Clk0, rf::si5351::Output::Clk2, 2};
        config.si5351->loopback_input = 7;
        config.si5351->manual_correction_ppb = -500;
        config.si5351->automatic_calibration = boot == 'd';
    }
    CHECK(store.load() && store.save(config));
    Clock clock;
    constexpr auto second = 1'000'000'000ULL;
    clock.advance(236 * second);
    if (boot == 'b' || boot == 'c') {
        std::uint64_t raw = 176 * second;
        const auto now = [](void* p) { return *static_cast<std::uint64_t*>(p); };
        time::UtcDiscipline utc(now, &raw);
        time::ControllerTimeArbiter arbiter(utc, now, &raw, "receipt-test");
        time::NtpClient client(arbiter);
        CHECK(client.reference_clock(true, raw));
        for (unsigned sample = 1; sample <= 60; ++sample) {
            raw += second;
            CHECK(client.reference_observation({raw, time::sntp_min_utc_ns + raw, 150000,
                                               sample, microchrony::Leap::Normal}, raw));
        }
        CHECK(arbiter.status().source == time::ActiveTimeSource::Gps);
        clock.value = utc.snapshot();
    }
    struct SelectorFixture : Engine {
        execution::CorrectionBackend backend{};
        std::int32_t ppb{};
        bool set_frequency_correction_ppb(std::int32_t value) override {
            ppb = value;
            return true;
        }
        execution::PrepareResult prepare(const execution::Job& job) override {
            auto prepared = Engine::prepare(job);
            if (backend != execution::CorrectionBackend::Unknown)
                prepared.correction = {ppb, 0, backend};
            return prepared;
        }
        std::uint16_t first_selector = execution::selector_unknown;
        execution::EngineReport poll(std::uint64_t now) override {
            auto report = Engine::poll(now);
            if (report.state == execution::EngineState::Complete)
                report.frame_selector = began == 2 ? 5 : first_selector;
            return report;
        }
    } engine;
    if (count == 2) engine.first_selector = 2;
    else if (call == "AA0NT") engine.first_selector = execution::selector_unused;
    else if (call == "AA0NT/Q") engine.first_selector = execution::i2c_frame_selector(0);
    else if (call == "<AA0NT>") engine.first_selector = execution::i2c_frame_selector(255);
    struct FixtureIdentity : Identity {
        explicit FixtureIdentity(char token) : token(token) {}
        std::string new_boot_id() override { return std::string(32, token); }
        char token;
    } identity(boot);
    if (boot != 'e') engine.backend = synth ? execution::CorrectionBackend::Si5351
                                            : execution::CorrectionBackend::Direct;
    standalone::FrequencyPolicyEngine policy(engine, store, 100000 * second, 160000000 * second);
    const time::gps::Calibration learned{synth ? -20000 : 20000, 1000, 30*second, 20*second, 1};
    if (boot == 'd' || boot == 'a') {
        const time::gps::Calibration five{-80, 40021, 30*second, 5*second, 7, true};
        const auto selection = [&] {
            return execution::json::parse(policy.calibration_status(35*second))->get("reason")->string() ==
                "gps_calibrated";
        };
        policy.gps_calibration(five, 35*second, true, false);
        CHECK(!selection());
        policy.gps_calibration(five, 35*second, true, false, true);
        CHECK(selection() == synth);
        policy.gps_calibration(five, 35*second, true, true, true);
        CHECK(!selection());
        policy.gps_calibration(five, 35*second, false, false, true);
        CHECK(!selection());
    }
    policy.gps_calibration(learned, 35*second, true, false);
    execution::JobService service(clock, policy, identity);
    service.completion_observer(+[](const execution::Job& job, std::uint64_t occurrence,
                                    std::uint64_t slot, std::optional<std::uint64_t> started,
                                    std::uint64_t end, std::uint16_t selector, void* ctx) {
        static_cast<history::Sender*>(ctx)->capture(job, occurrence, slot, started, end, selector);
    }, &sender);
    standalone::Scheduler scheduler(store, service);
    scheduler.poll();
    if (count == 1) {
        // The accepted frame must survive a station edit before its terminal callback.
        config.manual_correction_ppb = -300;
        if (synth) config.si5351->manual_correction_ppb = 700;
        config.callsign = "K1ABC";
        CHECK(store.save(config));
    }
    std::string packet, ack;
    const auto send = +[](void* out, std::string_view bytes) { *static_cast<std::string*>(out) = bytes; };
    // Keep Station unavailable through every terminal callback, including both evictions.
    const unsigned ticks = 116 + 120 * (count - 1);
    for (unsigned tick = 0; tick < ticks; ++tick) {
        clock.advance(second);
        scheduler.poll();
        sender.poll(tick * 1000, false, send, &packet);
        CHECK(packet.empty());
    }
    CHECK(engine.began == count);
    CHECK(sender.count() == std::min<std::size_t>(count, history::Sender::capacity));
    // Virtual time advances one second per opportunity. A dropped ACK leaves the
    // original record in the production retry queue for a later poll.
    std::uint64_t now = ticks * 1000;
    for (unsigned attempt = 0; attempt <= count + 2; ++attempt) {
        packet.clear();
        sender.poll(now, true, send, &packet);
        now += 1000;
        if (packet.empty())
            break;
        std::cout << packet << std::endl;
        CHECK(std::getline(std::cin, ack));
        if (ack != "drop") {
            CHECK(sender.acknowledge(ack));
        } else if (boot == 'a') {
            config.gps->automatic_rf_calibration = false;
            config.manual_correction_ppb = -910;
            CHECK(store.save(config));
            policy.gps_calibration({}, now, false, false);
        }
    }
    CHECK(sender.count() == 0);
    packet.clear();
    sender.poll(now + 60'000, true, send, &packet);
    CHECK(packet.empty());
}
void paired_scheduler_tests() {
    constexpr std::uint64_t ns = 1'000'000'000ULL, duration = 110'592'000'000ULL;
    for (const bool crosses_sunrise : {true, false}) {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.callsign = "PJ4/AA0NT";
        config.locator = "JJ00AA";
        config.schedules = {{120, 0}};
        config.gps.emplace();
        config.gps->daylight = hardware::GpsSettings::Daylight::NightManual;
        CHECK(store.load() && store.save(config));
        // At this grid on March 20 the 06:04:01 UTC slot is before sunrise,
        // while the 06:06:01 slot is after it.
        const auto first = (crosses_sunrise ? 1'773'986'641ULL : 1'773'986'521ULL) * ns;
        Clock clock;
        clock.advance(236 * ns);
        clock.value.utc_now_ns = first - 5 * ns;
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        CHECK(scheduler.next_wspr_start().has_value() == !crosses_sunrise);
        scheduler.poll();
        if (crosses_sunrise) {
            CHECK(engine.prepared == 0 && store.watermark() == 0 && !service.status().owner_id);
        } else {
            CHECK(engine.prepared == 1 && store.watermark() == first + 120 * ns);
        }
    }
    // Reconstruct both owners from the actual Signal layout during frame one.
    // A reboot consumes the reserved second slot but retains confirmed intent.
    for (unsigned action = 0; action < 3; ++action) {
        MemoryFlash flash;
        TestFlash<standalone::flash_layout::signal_size> media;
        standalone::SignalJournal journal(media);
        standalone::Store store(flash);
        store.signal_journal(journal);
        auto config = scheduled_config();
        config.callsign = "PJ4/AA0NT";
        config.locator = "EM18IG";
        config.schedules = {{240, 0}, {240, 120}};
        config.enabled = false;
        CHECK(store.load() && store.apply_wspr(config));
        config.enabled = true;
        CHECK(store.save(config));
        Clock clock;
        clock.advance(236 * ns);
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        scheduler.poll();
        clock.advance(5 * ns);
        scheduler.poll();
        CHECK(engine.began == 1);
        if (action == 1) CHECK(scheduler.disable_schedules() && scheduler.disable_pending());
        if (action == 2) {
            CHECK(scheduler.stop_schedules().find("\"ok\":true") != std::string::npos);
            CHECK(!service.status().output_active && !store.config()->enabled);
        }
        auto after_flash = flash;
        auto after_media = media;
        standalone::SignalJournal after_journal(after_media);
        standalone::Store after(after_flash);
        after.signal_journal(after_journal);
        CHECK(after.load() && after.config()->enabled == (action != 2));
        CHECK(after.watermark() == clock.value.utc_now_ns + 120 * ns);
        clock.advance(115 * ns);
        Engine next;
        execution::JobService service_after(clock, next, identity);
        standalone::Scheduler reboot(after, service_after);
        reboot.poll();
        CHECK(next.prepared == 0);
        clock.advance(120 * ns);
        reboot.poll();
        CHECK(next.prepared == (action == 2 ? 0 : 1));
    }
    for (unsigned fault = 0; fault < 14; ++fault) {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.callsign = "PJ4/AA0NT";
        config.locator = "EM18IG";
        config.schedules = {{240, 0}, {240, 120}};
        if (fault == 11) {
            config.gps.emplace(); config.gps->enabled = true;
            config.gps->location = hardware::GpsSettings::Location::Gps;
        }
        CHECK(store.load() && store.save(config));
        Clock clock;
        clock.advance(236 * ns);
        const auto first = clock.value.utc_now_ns + 5 * ns, second = first + 120 * ns;
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        if (fault == 11)
            scheduler.gps_position(time::gps::Position{390'000'000, -940'000'000, clock.value.monotonic_now_ns});
        scheduler.poll();
        CHECK(engine.prepared == 1 && store.watermark() == second);
        CHECK(!scheduler.idle() &&
              scheduler.status().find("\"wspr_frames\":2") != std::string::npos);
        CHECK(scheduler.command("CONFIG " + example).find("busy") != std::string::npos);
        const auto plan = encoding::wspr_plan(config.callsign, fault == 11 ? "EM39AA" : config.locator, config.power_dbm);
        for (unsigned i = 0; i < 162; ++i)
            CHECK(engine.job.events[i].frequency_nhz ==
                  3'570'097'802'734'375ULL + plan->frames[0].symbols[i] * 1'464'843'750ULL);
        clock.advance(5 * ns);
        scheduler.poll();
        CHECK(engine.began == 1);
        if (fault == 11) {
            scheduler.gps_position(time::gps::Position{400'000'000, -940'000'000, clock.value.monotonic_now_ns});
            CHECK(store.config()->locator == "EM18IG"); // Manual settings remain independent.
        }
        for (unsigned i = 0; i < 5; ++i) {
            clock.advance(20 * ns);
            scheduler.poll();
        }
        if (fault >= 12) {
            CHECK(scheduler.disable_schedules() && scheduler.disable_pending());
            standalone::Store interrupted(flash);
            CHECK(interrupted.load() && interrupted.config()->enabled && interrupted.watermark() == second);
            if (fault == 13) {
                CHECK(scheduler.stop_schedules().find("\"ok\":true") != std::string::npos);
                CHECK(!scheduler.disable_pending() && !service.status().output_active &&
                      !store.config()->enabled);
            }
        }
        // All cancellation paths consume both slots and cannot emit an orphan half.
        if (fault == 1)
            CHECK(scheduler.command("STOP").find("\"suspended\":true") != std::string::npos);
        if (fault == 2)
            clock.value.state = execution::ClockState::Unsynchronized;
        if (fault == 3)
            CHECK(service.local_abort().ok);
        if (fault == 4) {
            config.power_dbm = 20;
            CHECK(store.save(config));
        }
        if (fault == 5)
            engine.reject = true;
        if (fault == 6)
            clock.advance(19 * ns); // Missed second preparation window.
        if (fault == 7)
            clock.value.uncertainty_ns = service.config().maximum_arm_uncertainty_ns + 1;
        if (fault == 8)
            clock.advance(61 * ns); // Lease expired; no silent renewal.
        if (fault == 10)
            clock.value.utc_now_ns -= 240 * ns;
        clock.advance(duration - 100 * ns);
        scheduler.poll();
        if (fault == 9) {
            CHECK(engine.prepared == 2 && engine.began == 1);
            clock.value.state = execution::ClockState::Unsynchronized;
            scheduler.poll();
        }
        if (fault == 0 || fault == 11 || fault == 12) {
            CHECK(engine.prepared == 2 && engine.began == 1);
            CHECK(engine.job.events.size() == 162 && engine.job.total_duration_ns == duration);
            for (unsigned i = 0; i < 162; ++i) {
                const auto& event = engine.job.events[i];
                CHECK(event.offset_ns == (std::uint64_t{i} * 2'048'000'000ULL + 1) / 3);
                CHECK(event.frequency_nhz ==
                      3'570'097'802'734'375ULL + plan->frames[1].symbols[i] * 1'464'843'750ULL);
            }
            clock.advance(9'408'000'000ULL);
            scheduler.poll();
            CHECK(engine.began == 2);
            for (unsigned i = 0; i < 5; ++i) {
                clock.advance(20 * ns);
                scheduler.poll();
            }
            clock.advance(duration - 100 * ns);
            scheduler.poll();
            CHECK(scheduler.idle() && !service.status().owner_id);
        } else {
            CHECK(engine.began == 1 && engine.prepared <= 2);
            CHECK(!service.status().owner_id && !service.status().output_active);
            CHECK(scheduler.status().find("\"wspr_pair_pending\":false") != std::string::npos);
        }
        // Reset/UTC rollback, including the second window, never resumes a half.
        standalone::Store reboot_store(flash);
        CHECK(reboot_store.load());
        if (fault >= 12) CHECK(!reboot_store.config()->enabled);
        clock.value.utc_now_ns = second - 5 * ns;
        clock.value.state = execution::ClockState::Synchronized;
        Engine next_engine;
        execution::JobService next_service(clock, next_engine, identity);
        standalone::Scheduler reboot(reboot_store, next_service);
        reboot.poll();
        CHECK(next_engine.prepared == 0 && reboot_store.watermark() == second);
    }
    // A healthy non-unit UTC slope is not rollback across a frozen Type 2/3 pair.
    for (const auto rate : {-100000, 100000}) {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.callsign = "PJ4/AA0NT";
        config.locator = "EM18IG";
        CHECK(store.load() && store.save(config));
        Clock clock;
        clock.advance(116 * ns);
        clock.value.rate_ppb = rate;
        clock.value.uncertainty_ns = 1000;
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        scheduler.poll();
        CHECK(engine.prepared == 1);
        for (unsigned i = 0; i < 238; ++i) {
            clock.advance(ns / 2);
            scheduler.poll();
        }
        CHECK(engine.prepared == 2 && service.status().owner_id);
        CHECK(scheduler.command("STOP").find("\"suspended\":true") != std::string::npos);
    }
    // A known complete-pair time-domain overflow refuses before any side effect.
    for (bool utc_limit : {false, true}) {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.callsign = "AA0NT/12";
        config.locator = "EM18IG";
        CHECK(store.load() && store.save(config));
        Clock clock;
        clock.advance(116 * ns);
        if (utc_limit)
            clock.value.utc_now_ns = time::sntp_max_utc_ns - 124 * ns;
        else
            clock.value.monotonic_now_ns = std::numeric_limits<std::uint64_t>::max() - 115 * ns;
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        scheduler.poll();
        CHECK(engine.prepared == 0 && store.watermark() == 0 && !service.status().owner_id);
    }
    // Negative UTC-per-raw rate can overflow the complete pair even when a
    // unit-slope sum still fits. Refuse before reservation or first RF job.
    {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.callsign = "AA0NT/12";
        config.locator = "EM18IG";
        CHECK(store.load() && store.save(config));
        Clock clock;
        clock.advance(116 * ns);
        clock.value.monotonic_now_ns = UINT64_MAX - 235'600'000'000;
        clock.value.rate_ppb = -100000;
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        scheduler.poll();
        CHECK(engine.prepared == 0 && store.watermark() == 0 && !service.status().owner_id);
    }
    // A pair may cross UTC midnight even when its primary recurrence is daily.
    {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.callsign = "AA0NT/12";
        config.locator = "EM18IG";
        config.schedules = {{86400, 86280}};
        CHECK(store.load() && store.save(config));
        Clock clock;
        clock.advance(86276 * ns);
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        scheduler.poll();
        CHECK(engine.prepared == 1 && store.watermark() == time::sntp_min_utc_ns + 86401 * ns);
        CHECK(scheduler.command("STOP").find("\"suspended\":true") != std::string::npos);
        CHECK(!service.status().owner_id);
    }
    // A failed cutoff remains faulted; cancellation cannot claim cleanup success.
    {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.callsign = "AA0NT/12";
        config.locator = "EM18IG";
        CHECK(store.load() && store.save(config));
        Clock clock;
        clock.advance(116 * ns);
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        scheduler.poll();
        clock.advance(5 * ns);
        scheduler.poll();
        engine.disable_allowed = false;
        clock.value.state = execution::ClockState::Unsynchronized;
        scheduler.poll();
        CHECK(service.status().state == execution::State::Failed && !scheduler.idle());
        CHECK(scheduler.status().find("OUTPUT_STATE_UNKNOWN") != std::string::npos);
        clock.advance(300 * ns);
        scheduler.poll();
        CHECK(engine.prepared == 1 && engine.began == 1 && !scheduler.idle());
    }
    // A complete pair must fit expiry before any claim or durable reservation.
    for (unsigned extra : {0U, 120U, 230U, 231U, 232U}) {
        MemoryFlash flash;
        standalone::Store store(flash);
        auto config = scheduled_config();
        config.callsign = "AA0NT/12";
        config.locator = "EM18IG";
        config.expires_utc_s = time::sntp_min_utc_ns / ns + 121 + extra;
        CHECK(store.load() && store.save(config));
        Clock clock;
        clock.advance(116 * ns);
        Engine engine;
        Identity identity;
        execution::JobService service(clock, engine, identity);
        standalone::Scheduler scheduler(store, service);
        scheduler.poll();
        CHECK(engine.prepared == (extra == 232 ? 1U : 0U));
        CHECK((store.watermark() != 0) == (extra == 232));
        if (extra != 232)
            CHECK(!service.status().owner_id);
    }
}
} // namespace
int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--history-pair") {
        history_run(argv[2], "PJ4/AA0NT", "EM18IG", 'a', 1, 2);
        history_run(argv[2], "AA0NT", "EM18IG", 'b', 2, 1);
        history_run(argv[2], "AA0NT/Q", "EM18", 'c', 3, 1);
        history_run(argv[2], "<AA0NT>", "EM18IG", 'd', 4, 1);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--history-overflow") {
        history_run(argv[2], "AA0NT", "EM18IG", 'e', 5, 130);
        return 0;
    }
    CHECK(argc == 1);
    unsigned calls = 0;
    auto probe = [&](std::size_t bytes) {
        ++calls;
        return bytes <= 1024;
    };
    for (const auto value : {"", "0", "-1", "+1", "1 ", " 1", "1026", "18446744073709551616"})
        CHECK(standalone::heap_probe_command(value, 1024, true, probe).find("probe_range") !=
              std::string::npos);
    CHECK(calls == 0);
    CHECK(standalone::heap_probe_command("1024", 1024, false, probe).find("not_idle") !=
          std::string::npos);
    CHECK(calls == 0);
    CHECK(standalone::heap_probe_command("1024", 1024, true, probe).find("allocated\":true") !=
          std::string::npos);
    CHECK(standalone::heap_probe_command("1025", 1024, true, probe).find("allocated\":false") !=
          std::string::npos);
    CHECK(calls == 2);

    lookup_tests();
    live_config_tests();
    config_tests();
    storage_tests();
    reset_guard_tests();
    configuration_fault_reset_tests();
    scheduler_tests();
    standalone_memory_admission_test();
    standalone_production_memory_admission_test();
    paired_scheduler_tests();
    gray_line_solar_reference_tests();
    gray_line_scheduler_tests();
    gps_daylight_scheduler_tests();
    sntp_tests();
    sntp_poll_schedule_test();
    autonomous_test();
    campaign_controls_test();
    consumer_led_schedule_test();
    std::cout << "standalone tests passed\n";
}
