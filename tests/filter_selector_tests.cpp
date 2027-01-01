// SPDX-License-Identifier: MIT
#include "application/resources.hpp"
#include "hardware/gpio.h"
#include "hardware/pico/filter_outputs.hpp"
#include "network_support.hpp"
#include "rf/pio_dma_sink.hpp"
#include "rf/expander_selector.hpp"
#include "standalone/frequency_policy_engine.hpp"
#include "standalone/signal_journal.hpp"

#include <tuple>
using namespace wsprrypico;
namespace {
bool levels[30]{}, directions[30]{};
unsigned wrong_gp = 99;
std::vector<std::string> gpio_trace;
hardware::FilterSettings selected() {
    hardware::FilterSettings s;
    s.required = true;
    s.output_count = 2;
    s.outputs[0] = {1, 3, "HF", true};
    s.outputs[1] = {2, 4, "LF", false};
    s.range_count = 2;
    s.ranges[0] = {"20m", 1, 14'000'000, 14'350'000};
    s.ranges[1] = {"40m", 2, 7'000'000, 7'300'000};
    return s;
}
struct Member {
    network_test::Fixture f;
    standalone::Store& initialize() {
        REQUIRE(f.store.save(*standalone::parse_config(network_test::config)));
        return f.store;
    }
    standalone::Scheduler scheduler{initialize(), f.service};
    network::BrowserApi api{f.service, f.store, scheduler, f.network, std::string(32, 'a'), "test"};
    network::HttpResponse call(std::string method, std::string body = {},
                               std::string version = "filter-selector",
                               bool stale = false, bool wrong = false) {
        const auto target =
            application::target(std::string(32, wrong ? 'b' : 'a'), f.service.status().boot_id);
        network::HttpRequest r{method,
                               "/api/control/v1/filter-selector",
                               body.empty()
                                   ? ""
                                   : "{\"schema\":" + execution::json::quote(version) +
                                         ",\"target\":" + target + ",\"settings\":" + body + "}",
                               {{"host", "127.0.0.1:8443"},
                                {"origin", "https://127.0.0.1:8443"},
                                {"content-type", "application/json"},
                                {"x-wsprrypico-request", "1"},
                                {"if-match", stale ? "\"stale\"" : api.revision()}}};
        return api.handle(network_test::control_request(r), "test", "127.0.0.1:8443");
    }
};
void management_storage() {
    Member m;
    const auto initial = m.call("GET");
    REQUIRE(initial.status == 200);
    const auto sequence = m.f.store.config_sequence();
    const auto s = selected();
    const auto json = hardware::selector_document(s);
    REQUIRE(hardware::parse_selector_document(json) == s);
    for (const auto bad : {"null", "[]", "{}", "{\"policy\":true}",
                           "{\"policy\":\"required\",\"release_ms\":0,\"release_ms\":0,\"settle_"
                           "ms\":0,\"selectors\":[],\"ranges\":[]}"}) {
        REQUIRE(m.call("PUT", bad).status == 400);
        REQUIRE(m.f.store.config_sequence() == sequence);
    }
    for (const auto version : {"filter-selector/0", "filter-selector/future"})
        REQUIRE(m.call("PUT", json, version).status == 400);
    REQUIRE(m.call("PUT", json, "filter-selector", true).status == 412);
    REQUIRE(m.call("PUT", json, "filter-selector", false, true).status == 409);
    for (unsigned gp : {2U, 14U, 23U, 25U, 29U}) {
        auto bad = s;
        bad.outputs[0].gp = gp;
        REQUIRE(m.call("PUT", hardware::selector_document(bad)).status == 400);
    }
    auto bad = s;
    bad.outputs[1].gp = 3;
    REQUIRE(m.call("PUT", hardware::selector_document(bad)).status == 400);
    bad = s;
    bad.ranges[1].low_hz = 14'000'000;
    bad.ranges[1].high_hz = 15'000'000;
    REQUIRE(m.call("PUT", hardware::selector_document(bad)).status == 400);
    bad = s;
    bad.release_ms = 251;
    REQUIRE(m.call("PUT", hardware::selector_document(bad)).status == 400);
    REQUIRE(m.f.store.config_sequence() == sequence);
    REQUIRE(m.call("PUT", json).status == 200);
    REQUIRE(m.f.store.filters() == s && m.scheduler.hardware_restart_required() &&
            m.f.service.output_inhibited());
    REQUIRE(m.scheduler.active_filters() == hardware::FilterSettings{});
    const auto saved_config = m.f.store.config();
    REQUIRE(m.f.store.save_logging({true, 4}));
    REQUIRE(m.f.store.reserve(10'000'000'000));
    standalone::Store reboot(m.f.flash);
    REQUIRE(reboot.load() && reboot.filters() == s && reboot.config() == saved_config);
    REQUIRE(reboot.logging_settings().enabled && reboot.watermark() == 10'000'000'000);
    // Ordinary current Config and logging writes preserve the independent settings.
    auto config = *m.f.store.config();
    config.power_dbm = 30;
    REQUIRE(m.f.store.save(config));
    REQUIRE(m.f.store.filters() == s);
    config.pins.rf = 3;
    const auto seq = m.f.store.config_sequence();
    REQUIRE(!m.f.store.save(config));
    REQUIRE(m.f.store.config_sequence() == seq);
    REQUIRE(m.call("PUT", hardware::selector_document({})).status == 200);
    REQUIRE(m.scheduler.hardware_restart_required()); // A/B/A remains inhibited.
    Member damaged;
    REQUIRE(damaged.call("PUT", json).status == 200);
    damaged.f.flash.bytes[damaged.f.store.config_offset() + 32] ^= 1;
    standalone::Store corrupt(damaged.f.flash);
    REQUIRE(!corrupt.load());
    Member failed;
    failed.f.flash.fail = true;
    REQUIRE(failed.call("PUT", json).status == 503);
    REQUIRE(!failed.f.store.healthy());
}
struct Port : rf::I2cPort {
    std::uint64_t time{}, last_deadline{}, delay{};
    unsigned opens{}, closes{}, reads{}, address{};
    bool short_write{}, repeated_start{};
    std::vector<std::uint8_t> data;
    std::uint64_t now_ns() const override { return time; }
    bool open(hardware::I2cPair, std::uint64_t) override {
        ++opens;
        return true;
    }
    void close() override { ++closes; }
    int write(unsigned addr, std::span<const std::uint8_t> bytes, bool no_stop,
              std::uint64_t until) override {
        data.assign(bytes.begin(), bytes.end());
        address = addr;
        repeated_start = no_stop;
        last_deadline = until;
        time += delay;
        return short_write ? 0 : static_cast<int>(bytes.size());
    }
    int read(unsigned, std::span<std::uint8_t> bytes, std::uint64_t until) override {
        REQUIRE(until == last_deadline && repeated_start);
        ++reads;
        return static_cast<int>(bytes.size());
    }
};
void controller_transactions() {
    using Owner = rf::I2cController;
    using Client = Owner::Client;
    Port shared, separate;
    Owner bus(shared, 0), other(separate, 1);
    REQUIRE(other.attach(Client::Selector, 7, 0x3f, 1000));
    REQUIRE(bus.attach(Client::Clock, 1, 0x60, 1000));
    REQUIRE(!bus.attach(Client::Selector, 1, 0x60, 1000));
    REQUIRE(!bus.attach(Client::Selector, 2, 0x20, 1000));
    REQUIRE(bus.attach(Client::Selector, 1, 0x20, 1000));
    REQUIRE(shared.opens == 1);
    std::array<std::uint8_t, 1> reg{3}, result{};
    REQUIRE(bus.clock_transfer(reg, result, 999));
    REQUIRE(shared.reads == 1 && shared.address == 0x60);
    REQUIRE(bus.release(Client::Clock) && shared.closes == 0);
    const auto generation = bus.generation(), independent = other.generation();
    REQUIRE(bus.selector_write(0x04, UINT64_MAX));
    REQUIRE(shared.last_deadline == 5'000'000 && !shared.repeated_start);
    REQUIRE(shared.data == std::vector<std::uint8_t>{0x04} && shared.address == 0x20);
    shared.delay = 999;
    REQUIRE(!bus.selector_write(0x81, 999));
    REQUIRE(bus.fault() && bus.generation() != generation && shared.closes == 1);
    REQUIRE(!bus.selector_write(0x81, UINT64_MAX));
    REQUIRE(bus.reopen(2000) && !bus.reopen(2000) && bus.fault());
    shared.delay = 0;
    REQUIRE(!bus.selector_write(0x04, 2000));
    REQUIRE(bus.selector_write(0x81, 2000, true));
    shared.short_write = true;
    REQUIRE(!bus.selector_write(0x81, 2000, true));
    REQUIRE(!bus.reopen(2000) && shared.opens == 2 && shared.reads == 1);
    REQUIRE(other.generation() == independent && other.selector_write(255, 1000));
    REQUIRE(other.release(Client::Selector) && separate.closes == 1);
}
void expander_receipts() {
    using Stage = rf::SelectorStage;
    hardware::ExpanderSettings setup;
    setup.pair = 1;
    setup.address = 0x27;
    setup.idle = 4;
    setup.intermediate = 0;
    setup.inversion_mask = 255;
    Port port;
    rf::I2cController owner(port, 0);
    rf::ExpanderSelector selector(setup, owner);
    REQUIRE(selector.initialize(true, true, 5'000'000));
    REQUIRE(selector.known_idle() && port.data.front() == 251);
    REQUIRE(selector.begin(1));
    auto intermediate = selector.make_command(Stage::Intermediate, 0);
    REQUIRE(selector.accept(selector.perform(intermediate, 9'000'000)));
    REQUIRE(selector.observation().stage == Stage::Intermediate && port.data.front() == 255);
    auto selected = selector.make_command(Stage::Selected, 4);
    REQUIRE(selector.accept(selector.perform(selected, 9'000'000)));
    REQUIRE(selector.verify(4) && !selector.known_idle());
    REQUIRE(selector.cleanup(true, true, port.time, 12'000'000));
    REQUIRE(selector.known_idle() && !selector.verify(4));
    REQUIRE(selector.begin(2));
    auto late = selector.perform(selector.make_command(Stage::Selected, 0), 9'000'000);
    selector.cancel();
    REQUIRE(!selector.accept(late));
    REQUIRE(selector.observation().stage == Stage::Unknown && selector.observation().last_ack == 255);
    REQUIRE(selector.cleanup(true, true, port.time, 12'000'000));
    REQUIRE(selector.begin(3));
    port.short_write = true;
    REQUIRE(!selector.accept(selector.perform(selector.make_command(Stage::Selected, 0), 9'000'000)));
    REQUIRE(selector.faulted() && selector.observation().last_ack == 251);
    REQUIRE(!selector.cleanup(false, true, port.time, 12'000'000));
    REQUIRE(selector.reopen_for_cleanup(port.time));
    REQUIRE(!selector.reopen_for_cleanup(port.time));
    port.short_write = false;
    REQUIRE(selector.cleanup(true, true, port.time, 12'000'000));
    REQUIRE(selector.known_idle() && selector.faulted() && !selector.begin(4));
}
void expander_settings() {
    hardware::FilterSettings settings;
    settings.required = true;
    auto& chip = settings.i2c.emplace();
    chip.pair = 1;
    chip.address = 0x20;
    chip.idle = 0x81;
    chip.intermediate = 0;
    for (unsigned i = 0; i < 8; ++i)
        chip.labels.push_back(std::string(15, 'C') + char('A' + i));
    for (unsigned i = 0; i < 16; ++i) {
        const auto low = 10'000'000 + i * 1'000'000;
        chip.ranges.push_back({std::string(15, 'R') + char('A' + i), low, low + 200'000,
                               static_cast<std::uint8_t>(1 + i % 8),
                               static_cast<std::uint8_t>(i ? 255 : 0)});
    }
    REQUIRE(hardware::validate_filters(settings, {}).empty());
    REQUIRE(settings.preparation_ns() == 51'000'000);
    for (unsigned i = 0; i <= 255; ++i) {
        chip.inversion_mask = i;
        for (unsigned j = 0; j <= 255; ++j)
            REQUIRE(chip.physical(j) == (i ^ j));
    }
    const auto document = hardware::selector_document(settings);
    REQUIRE(hardware::parse_selector_document(document) == settings);
    REQUIRE(!hardware::parse_selector_document(hardware::serialize_filters({})));
    REQUIRE(hardware::parse_selector_document(hardware::selector_document(selected())) == selected());
    auto mixed = document;
    mixed.insert(1, "\"selectors\":[],");
    REQUIRE(!hardware::parse_selector_document(mixed));
    std::cout << "16-range public settings bytes " << document.size() << '\n';
    network_test::Fixture fixture;
    auto config = standalone::factory_config();
    config.callsign = "W1AW";
    config.locator = "FN31";
    config.power_dbm = 10;
    config.ssid.assign(16, 'S');
    config.password.assign(63, 'P');
    REQUIRE(fixture.store.save(config));
    REQUIRE(fixture.store.save_filters(settings));
    std::cout << "16-range aggregate journal bytes " << fixture.store.stored_bytes() << '\n';
    {
        // Migrate the real /5 encoding without changing the legacy fixture below.
        auto legacy = fixture.flash;
        network_test::FixtureFlash<standalone::flash_layout::signal_size> banks;
        standalone::SignalJournal journal(banks);
        standalone::Store migrated(legacy);
        migrated.signal_journal(journal);
        REQUIRE(migrated.load() && migrated.load());
        REQUIRE(migrated.filters() == settings);
        REQUIRE(migrated.config() && migrated.config()->password == config.password);
        REQUIRE(migrated.config()->ssid == config.ssid && migrated.config()->callsign.empty());
        REQUIRE(migrated.config()->schedules.empty() && !migrated.config()->enabled);
        REQUIRE(journal.selection() == standalone::SignalJournal::Selection{});
        REQUIRE(migrated.save(config) && migrated.load());
        REQUIRE(migrated.config() == config && migrated.filters() == settings);
    }
    {
        standalone::Scheduler active(fixture.store, fixture.service);
        network::BrowserApi observer(fixture.service,fixture.store,active,fixture.network,std::string(32,'a'),"test");
        REQUIRE(network_test::internal_command(fixture.service,"HELLO",execution::HelloBody{{"native-execution/1"}}).ok);
        REQUIRE(network_test::internal_command(fixture.service,"CLAIM",execution::ClaimBody{std::string(32,'2'),60000}).ok);
        fixture.clock.now += 61'000'000'000ULL;
        network::HttpRequest read{"GET","/api/control/v1/filter-selector",{},{{"host","127.0.0.1:8443"}}};
        REQUIRE(observer.handle(read,"test","127.0.0.1:8443").status==200 && observer.public_status().status==200);
        REQUIRE(fixture.service.activity().owned);
        fixture.service.poll();
        REQUIRE(!fixture.service.activity().owned);
    }
    standalone::Store reboot(fixture.flash);
    REQUIRE(reboot.load() && reboot.filters() == settings && reboot.config() == config);
    const auto profile = [&](const char* label, standalone::Config candidate,
                             const std::optional<standalone::MessageSchedule>& schedule = {}) {
        network_test::Fixture member;
        REQUIRE(member.store.save(config) && member.store.save_filters(settings));
        const auto revision = member.store.config_sequence();
        const auto flash = member.flash.bytes;
        const bool saved = member.store.save(candidate);
        if (!saved) {
            REQUIRE(member.store.capacity_refusal() && member.store.config_sequence() == revision &&
                    member.flash.bytes == flash && member.store.healthy());
        } else if (schedule) {
            const auto before = member.flash.bytes;
            const auto before_seq = member.store.config_sequence();
            if (!member.store.save_message_schedule(schedule)) {
                REQUIRE(member.store.capacity_refusal() && member.store.healthy() &&
                        member.flash.bytes == before && member.store.config_sequence() == before_seq);
            }
        }
        const auto refusal = member.store.capacity_refusal();
        std::cout << label << (refusal ? " refused at " : " stored at ")
                  << refusal.value_or(member.store.stored_bytes()) << " bytes\n";
        return !refusal;
    };
    auto gps = config;
    gps.gps.emplace().enabled = true;
    REQUIRE(profile("GPS", gps));
    auto gray = config;
    gray.gray_line.morning.enabled = true;
    gray.gray_line.morning.wspr_dial_frequency_hz = 14'095'600;
    REQUIRE(profile("Gray-line", gray));
    auto shared = config;
    shared.pins.engine = hardware::PinPlan::Engine::I2c;
    shared.pins.rf.reset();
    shared.pins.i2c_pair = 1;
    shared.si5351.emplace();
    shared.si5351->synthesis.reference_hz = 25'000'000;
    shared.si5351->synthesis.reference = rf::si5351::Reference::ExternalXa;
    profile("Shared Si5351",shared);
    standalone::MessageSchedule message;
    message.repeat_minutes = 600 / 60;
    message.start_minute = ((1'800'000'000'000'000'000) / 60000000000ULL) % 60;
    message.start_second = ((1'800'000'000'000'000'000) / 1000000000ULL) % 60;
    message.message.job_id = std::string(32,'0');
    message.message.mode = "qrss";
    message.message.text = "E";
    message.message.mark_frequency_nhz = 10'140'000'000'000'000;
    message.message.dot_ns = message.message.intra_gap_ns = 1'000'000'000;
    message.message.dash_ns = message.message.character_gap_ns = 3'000'000'000;
    message.message.word_gap_ns = 7'000'000'000;
    message.message.repeat_count = 1;
    message.message.allow_frequency_adjustment = true;
    profile("Keyed message",config,message);
    shared.gray_line = gray.gray_line;
    shared.gps = gps.gps;
    shared.schedules.clear();
    for(unsigned i = 0; i < 8; ++i) shared.schedules.push_back({86400,(712+i)*120});
    message.message.text.assign(32,'E');
    REQUIRE(!profile("Combined",shared,message));
    Member managed;
    REQUIRE(managed.f.store.save(config));
    const auto saved = managed.call("PUT",document);
    REQUIRE(saved.status == 200 && managed.f.store.filters() == settings);
    const auto revision_before_refusal = managed.f.store.config_sequence();
    const auto flash_before_refusal = managed.f.flash.bytes;
    const auto allocator = execution::allocate_input;
    execution::allocate_input = [](std::size_t bytes) -> void* {
        return bytes == 4096 ? nullptr : std::malloc(bytes);
    };
    const auto refused = managed.call("PUT", hardware::selector_document({}));
    execution::allocate_input = allocator;
    REQUIRE(refused.status == 503 && refused.body.find("saved_settings_workspace_unavailable") != std::string::npos);
    REQUIRE(managed.f.store.healthy() && managed.f.store.config_sequence() == revision_before_refusal &&
            managed.f.flash.bytes == flash_before_refusal && managed.f.store.filters() == settings);
    const auto raw_size = managed.f.store.stored_bytes();
    REQUIRE(raw_size == fixture.store.stored_bytes());
    // Restore the old-reader encoding through the current public endpoint.
    REQUIRE(managed.call("PUT",hardware::selector_document({})).status == 200);
    REQUIRE(managed.f.store.filters() == hardware::FilterSettings{} &&
            managed.f.store.stored_bytes() < raw_size && managed.scheduler.hardware_restart_required());

    for (unsigned i = 0; i < 8; ++i) {
        rf::FilterCoverage coverage(settings);
        const auto hz = chip.ranges[i].low_hz;
        coverage.include(hz * 1'000'000'000ULL, hz * 1'000'000'000ULL + 1);
        REQUIRE(coverage.selection() == int(1U << i));
        rf::FilterCoverage edge(settings);
        edge.include(hz * 1'000'000'000ULL, hz * 1'000'000'000ULL);
        REQUIRE(edge.selection() == -2);
    }
    auto more = chip.ranges.back();
    more.name = "Extra";
    chip.ranges.push_back(more);
    REQUIRE(!fixture.store.save_filters(settings));
    REQUIRE(fixture.store.config_sequence() == reboot.config_sequence());
    chip.ranges.pop_back();
    chip.mode = hardware::FilterMode::Binary;
    for (unsigned pattern = 0; pattern < 256; ++pattern) {
        chip.ranges[0].binary = chip.ranges[4].binary = pattern;
        rf::FilterCoverage coverage(settings);
        // 30 m and 20 m share one byte, including when it is logical zero.
        coverage.include(10'100'000'000'000'000, 14'100'000'000'000'000);
        coverage.include(14'100'000'000'000'000, 14'100'000'000'000'001);
        REQUIRE(coverage.selection() == int(pattern));
    }
    chip.ranges[4].binary.reset();
    rf::FilterCoverage missing(settings);
    missing.include(10'100'000'000'000'000, 14'100'000'000'000'000);
    REQUIRE(missing.selection() == -2);
    chip.ranges[1].low_hz = chip.ranges[0].high_hz;
    REQUIRE(!hardware::validate_filters(settings, {}).empty());
    chip.ranges[1].channel = chip.ranges[0].channel;
    chip.ranges[1].binary = chip.ranges[0].binary;
    REQUIRE(hardware::validate_filters(settings, {}).empty());
    chip.intermediate.reset();
    chip.idle = 0;
    chip.ranges.clear();
    chip.variant = hardware::ExpanderVariant::Pcf8574A;
    chip.address = 0x38;
    REQUIRE(fixture.store.save_filters(settings));
    REQUIRE(reboot.load() && reboot.filters() == settings);
    config.pins.rf = 4;
    REQUIRE(!fixture.store.save(config));
    config.pins.rf.reset();
    config.pins.engine = hardware::PinPlan::Engine::I2c;
    config.pins.i2c_pair = 1;
    config.si5351.emplace();
    config.si5351->synthesis.reference_hz = 25'000'000;
    config.si5351->synthesis.reference = rf::si5351::Reference::ExternalXa;
    REQUIRE(standalone::validate_rf_configuration(config, settings).empty());
    chip.pair = 2;
    REQUIRE(!standalone::validate_rf_configuration(config, settings).empty());
    chip.pair = 7;
    REQUIRE(standalone::validate_rf_configuration(config, settings).empty());
    config.si5351->loopback_input = 7;
    config.si5351->synthesis.loopback = rf::si5351::Output::Clk2;
    REQUIRE(!standalone::validate_rf_configuration(config, settings).empty());
    chip.address = 0x27;
    REQUIRE(!hardware::validate_filters(settings, {}).empty());
    chip.address = 0x3f;
    chip.idle.reset();
    REQUIRE(!hardware::validate_filters(settings, {}).empty());
}

void admission_and_adapter() {
    auto s = selected();
    rf::FilterCoverage coverage(s);
    coverage.include(14'100'000'000'000'000, 14'100'000'000'000'000);
    REQUIRE(coverage.selection() == 0);
    coverage.include(7'100'000'000'000'000, 7'100'000'000'000'000);
    REQUIRE(coverage.selection() == -2);
    rf::FilterCoverage corrected(s);
    corrected.include(14'000'000'000'000'000, 13'999'999'999'999'999);
    REQUIRE(corrected.selection() == -2);
    s.range_count = 3;
    s.ranges[2] = {"17m", 1, 18'068'000, 18'168'000};
    rf::FilterCoverage shared(s);
    shared.include(14'100'000'000'000'000, 14'100'000'000'000'000);
    shared.include(18'100'000'000'000'000, 18'100'000'000'000'000);
    REQUIRE(shared.selection() == 0);
    hardware::PicoFilterOutputs outputs(s, {});
    REQUIRE(outputs.initialize_inactive());
    REQUIRE(!levels[3] && levels[4]);
    REQUIRE(outputs.activate(1) && !levels[3] && !levels[4]);
    REQUIRE(outputs.inactive() && !levels[3] && levels[4]);
    REQUIRE(outputs.activate(0) && levels[3] && levels[4]);
    wrong_gp = 3;
    REQUIRE(!outputs.verify(0) && !outputs.inactive());
    wrong_gp = 99;
    REQUIRE(outputs.inactive());
    auto invalid = s;
    invalid.outputs[0].gp = 2;
    gpio_trace.clear();
    hardware::PicoFilterOutputs conflict(invalid, {});
    REQUIRE(!conflict.initialize_inactive() && gpio_trace.empty());
}
struct Outputs : rf::FilterOutputs {
    bool active = false, fail = false, bad_verify = false;
    unsigned activated = 0;
    std::uint64_t* now = nullptr;
    std::vector<std::pair<std::string, std::uint64_t>>* trace = nullptr;
    bool initialize_inactive() override {
        return inactive();
    }
    bool inactive() override {
        active = false;
        if (trace)
            trace->push_back({"filter-off", *now});
        return !fail;
    }
    bool activate(unsigned) override {
        active = true;
        ++activated;
        if (trace)
            trace->push_back({"filter-on", *now});
        return !fail;
    }
    bool verify(unsigned) const override {
        return active && !bad_verify;
    }
};
struct Amp : rf::EnableOutput {
    bool active = false, fail = false;
    std::uint64_t* now;
    std::vector<std::pair<std::string, std::uint64_t>>* trace;
    Amp(std::uint64_t& n, std::vector<std::pair<std::string, std::uint64_t>>& t)
        : now(&n), trace(&t) {}
    bool initialize_inactive() override {
        return write(false);
    }
    bool write(bool a) override {
        active = a;
        trace->push_back({a ? "amp-on" : "amp-off", *now});
        return !fail;
    }
    bool verify_active() const override {
        return active;
    }
};
struct Driver : rf::PioDmaHardware {
    Handler handler = nullptr;
    void* context = nullptr;
    std::uint64_t now = 1'000'000'000, wake = 0, epoch = 0, launched = 0;
    bool active_ = false, alarm_fail = false, halt_fail = false;
    std::vector<std::pair<std::string, std::uint64_t>> trace;
    std::uint32_t lock() override {
        return 0;
    }
    void unlock(std::uint32_t) override {}
    bool open(Handler h, void* c) override {
        handler = h;
        context = c;
        return true;
    }
    void force_inactive() override {
        active_ = false;
        trace.push_back({"rf-off", now});
    }
    bool halt(std::uint64_t) override {
        trace.push_back({"halt", now});
        return !halt_fail;
    }
    bool dma(const std::uint32_t*, std::uint32_t, bool, std::uint64_t, std::uint64_t) override {
        return true;
    }
    bool alarm(std::uint64_t at, std::uint64_t e) override {
        wake = at;
        epoch = e;
        return !alarm_fail;
    }
    bool retry_alarm(std::uint64_t at, std::uint64_t e) override {
        return at > now && alarm(at, e);
    }
    rf::LaunchResult launch(std::uint64_t at, std::uint64_t deadline,
                            rf::LaunchEnable enable) override {
        now = std::max(now, at);
        if (now >= deadline || !enable.activate())
            return rf::LaunchResult::Rejected;
        active_ = true;
        launched = now;
        trace.push_back({"rf-on", now});
        return rf::LaunchResult::Launched;
    }
    std::uint64_t launch_observed_ns() const override {
        return launched;
    }
    std::uint64_t now_ns() const override {
        return now;
    }
    bool stalled() const override {
        return false;
    }
    bool active() const override {
        return active_;
    }
    void fire() {
        now = wake;
        handler(context, {rf::DriverEventKind::Alarm, epoch, 0});
    }
};
execution::Job tone() {
    execution::Job j;
    j.job_id = std::string(32, '3');
    j.mode = "tone";
    j.allow_frequency_adjustment = true;
    j.events.push_back({0, 1'000'000, true, 14'100'000'000'000'000});
    j.total_duration_ns = 1'000'000;
    return j;
}
void expander_execution(unsigned stop_stage = 0) {
    constexpr std::uint64_t start = 2'000'000'000;
    struct TimedPort : Port {
        Driver& hw;
        bool callback = false;
        std::uint64_t duration = 180'000;
        std::vector<unsigned> written;
        explicit TimedPort(Driver& driver) : hw(driver) {}
        std::uint64_t now_ns() const override { return hw.now; }
        int write(unsigned addr, std::span<const std::uint8_t> bytes, bool no_stop, std::uint64_t until) override {
            REQUIRE(!callback && bytes.size() == 1 && !no_stop && addr == 0x20);
            written.push_back(bytes.front());
            hw.now += duration;
            return hw.now < until ? 1 : 0;
        }
    };
    for (bool required : {false, true}) {
        for (bool late : {false, true}) {
            Driver hw;
            TimedPort port(hw);
            if (stop_stage) port.duration = 4'990'000;
            rf::I2cController owner(port, 0);
            hardware::FilterSettings settings;
            settings.required = required;
            settings.release_ms = settings.settle_ms = 250;
            auto& e = settings.i2c.emplace();
            e.pair = 1;
            e.address = 0x20;
            e.idle = 0x81;
            e.intermediate = 0;
            e.inversion_mask = 0xff;
            e.ranges.push_back({"20 m", 14'000'000, 14'350'000, 3, 0});
            rf::FilterSelector filters(settings, nullptr);
            REQUIRE(filters.initialize_expander(owner, true, true, hw.now + 5'000'000));
            auto j = tone();
            auto plan = rf::plan_job(j);
            REQUIRE(plan && filters.prepare(j, *plan));
            rf::PioDmaSink sink(hw, nullptr, nullptr, &filters);
            std::array<std::uint32_t, 1> words{};
            REQUIRE(sink.submit(1, 0, words, 32) && sink.arm(1, start, 32));
            const auto stop = [&] {
                REQUIRE(sink.stop(hw.now + 100'000'000));
                const auto written = port.written.size();
                // A stale alarm from the retired epoch cannot authorize a new target or RF.
                hw.handler(hw.context, {rf::DriverEventKind::Alarm, 1, 0});
                REQUIRE(filters.expander()->known_idle() && !hw.active() && port.written.size() == written);
            };
            if (stop_stage == 1) { stop(); continue; }
            hw.now = start - (required ? settings.preparation_ns() : 1'000'000);
            sink.poll(hw.now);
            if (stop_stage == 2) { stop(); continue; }
            hw.now += 250'000'000;
            if (required) sink.poll(hw.now);
            if (stop_stage == 3) { stop(); continue; }
            hw.now = start - 1;
            sink.poll(hw.now);
            port.callback = true;
            hw.fire();
            REQUIRE(hw.active());
            if (stop_stage == 4) { port.callback = false; stop(); continue; }
            hw.handler(hw.context, {rf::DriverEventKind::DmaComplete, 1, 0});
            hw.active_ = false;
            hw.now = start + (late ? 201'000 : 10'000);
            hw.handler(hw.context, {rf::DriverEventKind::DmaComplete, 1, 1});
            port.callback = false;
            if (late) {
                REQUIRE(sink.poll(hw.now).state == execution::EngineState::Failed);
                continue;
            }
            REQUIRE(sink.poll(hw.now).state == execution::EngineState::Complete);
            REQUIRE(filters.frame_selector() == (required ? execution::i2c_frame_selector(4) : execution::selector_unused));
            const std::vector<unsigned> expected = required ? std::vector<unsigned>{0x7e,0xff,0xfb,0x7e} : std::vector<unsigned>{0x7e};
            REQUIRE(port.written == expected && !sink.output_active());
        }
    }
}
void production_admission() {
    network_test::Flash flash;
    standalone::Store store(flash);
    REQUIRE(store.load() && store.save(*standalone::parse_config(network_test::config)));
    REQUIRE(store.save_filters(selected()));
    Driver hw;
    Outputs outputs;
    rf::FilterSelector filters(store.filters(), &outputs);
    REQUIRE(filters.initialize());
    rf::PioDmaSink sink(hw, nullptr, nullptr, &filters);
    rf::StreamEngine stream(sink, &filters);
    standalone::FrequencyPolicyEngine engine(stream, store, 100'000'000'000'000,
                                             68'999'999'000'000'000);
    auto job = tone();
    REQUIRE(engine.prepare(job).accepted);
    REQUIRE(outputs.activated == 0 && !sink.output_active());
    job.events.push_back({1'000'000, 1'000'000, true, 7'100'000'000'000'000});
    job.total_duration_ns = 2'000'000;
    REQUIRE(!engine.prepare(job).accepted && engine.diagnostic() == "filter_coverage_required");
    REQUIRE(outputs.activated == 0 && !sink.output_active());
    job = tone();
    REQUIRE(engine.prepare(job).accepted && engine.diagnostic().empty());
    // A save cannot alter the boot-frozen coverage, even before restart.
    REQUIRE(store.save_filters({}));
    job.events[0].frequency_nhz = 10'140'000'000'000'000;
    REQUIRE(!engine.prepare(job).accepted);
    REQUIRE(outputs.activated == 0);
}
void completion_and_cleanup() {
    for (const bool fail_cleanup : {false, true}) {
        Driver hw;
        Outputs pins;
        pins.now = &hw.now;
        pins.trace = &hw.trace;
        const auto settings = selected();
        rf::FilterSelector filters(settings, &pins);
        REQUIRE(filters.initialize());
        auto job = tone();
        auto plan = rf::plan_job(job);
        REQUIRE(plan && filters.prepare(job, *plan));
        Amp amp_output(hw.now, hw.trace);
        rf::AmplifierEnable amp(&amp_output, {0, 200});
        REQUIRE(amp.initialize());
        rf::PioDmaSink sink(hw, nullptr, &amp, &filters);
        std::array<std::uint32_t, 1> words{};
        REQUIRE(sink.submit(1, 0, words, 32) && sink.arm(1, 2'000'000'000, 32));
        for (unsigned i = 0; i < 10 && !hw.active(); ++i)
            hw.fire();
        REQUIRE(hw.active() && pins.active && amp_output.active);
        hw.handler(hw.context, {rf::DriverEventKind::DmaComplete, 1, 0});
        hw.active_ = false; // Actual driver's zero-tail stop observation.
        hw.handler(hw.context, {rf::DriverEventKind::DmaComplete, 1, 1});
        REQUIRE(sink.poll(hw.now).chain_phase == execution::ChainPhase::Tail);
        REQUIRE(pins.active && amp_output.active && pins.activated == 1);
        hw.trace.clear();
        amp_output.fail = pins.fail = hw.halt_fail = fail_cleanup;
        hw.fire();
        const auto report = sink.poll(hw.now);
        REQUIRE(report.state ==
                (fail_cleanup ? execution::EngineState::Failed : execution::EngineState::Complete));
        REQUIRE(!pins.active && !amp_output.active && !hw.active());
        // Every cleanup attempt runs, in order, even when an earlier one fails.
        REQUIRE(hw.trace.size() >= 4);
        REQUIRE(hw.trace[0].first == "rf-off" && hw.trace[1].first == "amp-off" &&
                hw.trace[2].first == "filter-off" && hw.trace[3].first == "halt");
        REQUIRE(report.filter_selector == (fail_cleanup ? -2 : -1));
        if (!fail_cleanup) REQUIRE(filters.frame_selector() == settings.outputs[0].id);
        REQUIRE(sink.output_active() == fail_cleanup);
    }
}
void exercise_execution() {
    for (const auto& delays : {std::pair{20U, 20U}, std::pair{0U, 0U}, std::pair{250U, 250U}})
        for (const bool amp_enabled : {false, true}) {
            auto s = selected();
            s.release_ms = delays.first;
            s.settle_ms = delays.second;
            Driver hw;
            Outputs pins;
            pins.now = &hw.now;
            pins.trace = &hw.trace;
            rf::FilterSelector filters(s, &pins);
            REQUIRE(filters.initialize());
            auto job = tone();
            auto plan = rf::plan_job(job);
            REQUIRE(plan && filters.prepare(job, *plan));
            Amp amp_output(hw.now, hw.trace);
            rf::AmplifierEnable amplifier(amp_enabled ? &amp_output : nullptr, {200, 0});
            REQUIRE(amplifier.initialize());
            rf::PioDmaSink sink(hw, nullptr, &amplifier, &filters);
            std::array<std::uint32_t, 1> words{};
            REQUIRE(sink.stop(hw.now) && sink.submit(1, 0, words, 32));
            const auto start = 2'000'000'000ULL;
            REQUIRE(sink.arm(1, start, 32));
            for (unsigned i = 0; i < 10 && !hw.active(); ++i)
                hw.fire();
            REQUIRE(hw.active() && hw.launched == start && filters.observation() == 1 &&
                    pins.activated == 1);
            std::uint64_t on = 0, off = 0, amp_on = 0;
            for (const auto& [kind, time] : hw.trace) {
                if (kind == "filter-off" && !on)
                    off = time;
                if (kind == "filter-on")
                    on = time;
                if (kind == "amp-on")
                    amp_on = time;
            }
            REQUIRE(on >= off + std::uint64_t(s.release_ms) * 1'000'000);
            REQUIRE((amp_enabled ? amp_on : start) >= on + std::uint64_t(s.settle_ms) * 1'000'000);
            if (amp_enabled)
                REQUIRE(start >= amp_on + 200'000'000);
            REQUIRE(sink.stop(hw.now));
            REQUIRE(!pins.active && !amp_output.active && !sink.output_active());
            // Interrupted preparation cancels its alarms and never activates a relay.
            REQUIRE(filters.prepare(job, *plan));
            REQUIRE(sink.submit(2, 0, words, 32));
            REQUIRE(sink.arm(2, 3'000'000'000ULL, 32));
            REQUIRE(sink.stop(hw.now));
            hw.fire();
            REQUIRE(!sink.output_active());
        }
    // Late preparation and failed output verification cannot launch RF.
    auto s = selected();
    Driver hw;
    Outputs pins;
    pins.now = &hw.now;
    rf::FilterSelector filters(s, &pins);
    REQUIRE(filters.initialize());
    auto j = tone();
    auto p = rf::plan_job(j);
    REQUIRE(p && filters.prepare(j, *p));
    rf::PioDmaSink sink(hw, nullptr, nullptr, &filters);
    std::array<std::uint32_t, 1> words{};
    REQUIRE(sink.submit(1, 0, words, 32));
    REQUIRE(sink.arm(1, 2'000'000'000ULL, 32));
    hw.now = 1'999'999'999;
    hw.handler(hw.context, {rf::DriverEventKind::Alarm, 1, 0});
    REQUIRE(!hw.active() && !sink.output_active());
    REQUIRE(sink.stop(hw.now) && filters.prepare(j, *p) && sink.submit(2, 0, words, 32) &&
            sink.arm(2, 3'000'000'000ULL, 32));
    hw.fire();
    pins.bad_verify = true;
    hw.fire();
    hw.fire();
    REQUIRE(!hw.active());
    REQUIRE(!sink.output_active());
}
} // namespace
void gpio_init(unsigned gp) {
    gpio_trace.push_back("init" + std::to_string(gp));
    directions[gp] = false;
}
void gpio_put(unsigned gp, bool v) {
    gpio_trace.push_back("put" + std::to_string(gp));
    levels[gp] = v;
}
void gpio_set_dir(unsigned gp, bool out) {
    gpio_trace.push_back("dir" + std::to_string(gp));
    directions[gp] = out;
}
bool gpio_get(unsigned gp) {
    return gp == wrong_gp ? !levels[gp] : levels[gp];
}
unsigned gpio_get_function(unsigned) {
    return GPIO_FUNC_SIO;
}
bool gpio_is_dir_out(unsigned gp) {
    return directions[gp];
}
int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--capabilities") {
        Member m;
        network::HttpRequest r{"GET",
                               "/api/control/v1/capabilities",
                               {},
                               {{"host", "127.0.0.1:8443"},
                                {"origin", "https://127.0.0.1:8443"},
                                {"x-wsprrypico-request", "1"}}};
        std::cout << m.api.handle(network_test::control_request(r), "test", "127.0.0.1:8443").body;
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--documents") {
        Member m;
        std::cout << hardware::filter_capabilities() << '\n' << m.call("GET").body << '\n';
        std::cout << "{\"schema\":\"filter-selector\",\"target\":"
                  << application::target(std::string(32, 'a'), m.f.service.status().boot_id)
                  << ",\"settings\":" << hardware::selector_document(selected()) << "}\n";
        std::cout << m.call("PUT", hardware::selector_document(selected())).body << '\n';
        return 0;
    }
    for (unsigned stage = 0; stage <= 4; ++stage) expander_execution(stage);
    expander_receipts();
    controller_transactions();
    expander_settings();
    management_storage();
    admission_and_adapter();
    production_admission();
    exercise_execution();
    completion_and_cleanup();
    std::cout
        << "Filter settings, storage, management, coverage, adapter and local sequencing passed\n";
}
