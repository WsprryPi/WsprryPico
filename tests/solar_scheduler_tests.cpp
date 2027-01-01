// SPDX-License-Identifier: MIT
#include "network_support.hpp"
#include "standalone/solar_record.hpp"

#include <cassert>
#include <iostream>
using namespace wsprrypico;
using namespace standalone;
namespace {
constexpr std::uint64_t ns = 1000000000ULL;
struct Trace final : execution::RfEngine {
    DryRunEngine dry;
    std::vector<unsigned> jobs;
    std::optional<std::uint64_t> mark;
    execution::PrepareResult prepare(const execution::Job& job) override {
        jobs.push_back(job.native_frame ? job.native_frame->dial_hz : 0);
        for (const auto& event : job.events)
            if (event.rf_on) { mark = event.frequency_nhz; break; }
        return dry.prepare(job);
    }
    bool schedules_locally() const override {
        return true;
    }
    bool schedule(const execution::Job& j, std::uint64_t t,
                  const execution::LocalStartConditions& c) override {
        return dry.schedule(j, t, c);
    }
    bool begin(const execution::Job&, std::uint64_t) override {
        return false;
    }
    execution::EngineReport poll(std::uint64_t t) override {
        return dry.poll(t);
    }
    bool disable(std::uint64_t t) override {
        return dry.disable(t);
    }
    bool output_active() const override {
        return false;
    }
};
constexpr unsigned twenty = 14095600, forty = 7038600;
constexpr int hold = -1;
SolarSettings settings(std::string_view basic) {
    SolarSettings s;
    s.enabled = true;
    s.day = s.night = false;
    s.lists[0] = DialList::parse(basic, Period::Basic).value();
    return s;
}
void run(SolarSettings s, std::array<int, 4> expected) {
    // EM18 on 2027-01-15 UTC: night, rising twilight, day, setting twilight.
    constexpr unsigned minutes[] = {480, 840, 1080, 1410};
    for (unsigned i = 0; i < 4; ++i) {
        Trace trace;
        network_test::Fixture f(0, std::string(32, 'a'), &trace);
        auto c = standalone::parse_config(network_test::config).value();
        c.enabled = true;
        c.wspr_dial_frequency_hz = twenty;
        assert(f.store.save(c) && f.store.apply_solar(s));
        assert(f.store.load() && f.store.solar());
        const auto start = (1799971200ULL + minutes[i] * 60 + 1) * ns;
        f.clock.utc = start - 121 * ns;
        f.clock.now = 115 * ns;
        f.scheduler.poll();
        if (expected[i] <= 0)
            assert(f.store.cursor_sequence() == 0);
        f.clock.now = 121 * ns;
        const auto selection = f.scheduler.solar_selection();
        if (expected[i] == 0)
            assert(selection.ends_with("_skip"));
        else if (expected[i] == hold)
            assert(selection == "waiting_for_location" || selection == "day_disabled" ||
                   selection == "night_disabled");
        else
            assert(selection == "day" || selection == "night" || selection == "basic" ||
                   selection == "evening");
        f.scheduler.poll();
        f.scheduler.poll();
        std::cout << start / ns << " expected=" << expected[i] << " jobs=" << trace.jobs.size()
                  << " dial=" << (trace.jobs.empty() ? 0 : trace.jobs.front())
                  << " reserved=" << f.store.wspr_watermark() / ns << std::endl;
        assert(trace.jobs.size() == unsigned(expected[i] > 0));
        if (expected[i] > 0)
            assert(trace.jobs.front() == unsigned(expected[i]));
        assert(f.store.wspr_watermark() == (expected[i] == hold ? 0 : start));
        assert(f.store.cursor_sequence() == unsigned(expected[i] != hold));
        assert(f.store.watermark() == (expected[i] > 0 ? start : 0));
        assert(f.store.load() && f.store.wspr_watermark() == (expected[i] == hold ? 0 : start));
    }
}
} // namespace
int main() {
    auto s = settings("20m");
    s.enabled = false;
    run(s, {twenty, twenty, twenty, twenty});
    s = settings("");
    s.enabled = false;
    run(s, {0, 0, 0, 0});
    s = settings("20m");
    run(s, {hold, hold, hold, hold});
    s.windows.evening.enabled = true;
    run(s, {hold, hold, hold, twenty});
    s = settings("0");
    s.night = true;
    s.windows.evening.enabled = true;
    s.lists[4] = DialList::parse("20m", Period::Evening).value();
    run(s, {0, hold, hold, twenty});
    s = settings("");
    s.day = true;
    s.lists[1] = DialList::parse("40m", Period::Day).value();
    run(s, {hold, forty, forty, hold});
    s = settings("20m");
    s.day = s.night = true;
    s.windows.evening.enabled = true;
    s.lists[4] = DialList::parse("0", Period::Evening).value();
    run(s, {twenty, twenty, twenty, 0});
    s.windows.evening.enabled = false;
    run(s, {twenty, twenty, twenty, twenty});
    s.ordinary_gps = true;
    run(s, {hold, hold, hold, hold});

    for (unsigned inhibit : {0, 1, 2, 3, 4}) {
        Trace trace;
        network_test::Fixture f(0, std::string(32, 'a'), &trace);
        auto config = parse_config(network_test::config).value();
        config.enabled = inhibit != 1;
        config.wspr_dial_frequency_hz = twenty;
        if (inhibit == 2)
            config.expires_utc_s = f.clock.utc / ns + 121;
        auto policy = settings("20m 0 40m");
        policy.enabled = false;
        assert(f.store.save(config) && f.store.apply_solar(policy));
        if (inhibit == 3) {
            f.scheduler.stop_schedules();
            assert(!f.store.config()->enabled);
        }
        if (inhibit == 4)
            f.clock.uncertainty = UINT64_MAX;
        assert(f.store.load());
        for (unsigned t = 111; t <= 482; ++t) {
            f.clock.now = t * ns;
            f.scheduler.poll();
        }
        if (inhibit) {
            assert(trace.jobs.empty() && !f.store.cursor_sequence());
        } else {
            assert((trace.jobs == std::vector<unsigned>{twenty, forty, twenty}));
            assert(f.store.cursor_sequence() == 4);
        }
    }
    // A skip owns one UTC second and one list entry even for Type 2/3.
    for (bool paired : {false, true}) {
        for (auto instant : {121 * ns - 1, 121 * ns, 122 * ns - 1, 122 * ns}) {
            Trace trace;
            network_test::Fixture f(0, std::string(32, 'a'), &trace);
            auto c = parse_config(network_test::config).value();
            c.enabled = true;
            c.wspr_dial_frequency_hz = twenty;
            if (paired) {
                c.callsign = "PJ4/K1ABC";
                c.locator = "EM18AA";
            }
            auto policy = settings("0 20m");
            policy.enabled = false;
            assert(f.store.save(c) && f.store.apply_solar(policy));
            f.clock.now = instant;
            f.scheduler.poll();
            f.scheduler.poll();
            const bool due = instant >= 121 * ns && instant < 122 * ns;
            assert(f.store.rotation().preview(policy, Period::Basic)->index == unsigned(due));
            assert(trace.jobs.empty() && !f.store.watermark());
            assert(f.store.wspr_watermark() == (due ? f.clock.utc + 121 * ns : 0));
            assert(f.store.load());
            assert(f.store.rotation().preview(policy, Period::Basic)->index == 0);
            f.scheduler.poll();
            assert(f.store.cursor_sequence() == unsigned(due));
        }
    }
    for (unsigned start : {120, 121, 122}) {
        Trace trace;
        network_test::Fixture f(0, std::string(32, 'a'), &trace);
        auto config = parse_config(network_test::config).value();
        config.enabled = true;
        config.wspr_dial_frequency_hz = twenty;
        auto solar = settings("0 20m");
        solar.enabled = start != 120;
        solar.day = solar.night = true;
        solar.day_message_nhz = 10140001000000000ULL;
        solar.night_message_nhz = 10140002000000000ULL;
        f.clock.utc = (1799971200ULL + (start == 121 ? 1080 : 480) * 60 - start) * ns;
        assert(f.store.save(config) && f.store.apply_solar(solar));
        MessageSchedule keyed;
        keyed.enabled = true;
        keyed.start_minute = ((f.clock.utc + start * ns) / 60000000000ULL) % 60;
        keyed.start_second = ((f.clock.utc + start * ns) / 1000000000ULL) % 60;
        keyed.repeat_minutes = 600 / 60;
        auto& m = keyed.message;
        m.job_id = std::string(32, '0');
        m.mode = "qrss";
        m.text = "T";
        m.mark_frequency_nhz = 10140000000000000ULL;
        m.dot_ns = ns;
        m.dash_ns = 3 * ns;
        m.intra_gap_ns = ns;
        m.character_gap_ns = 3 * ns;
        m.word_gap_ns = 7 * ns;
        m.repeat_count = 1;
        m.allow_frequency_adjustment = true;
        const auto unchanged = f.flash.bytes;
        assert(!f.store.save_message_schedule(keyed) && f.flash.bytes == unchanged);
        config.enabled = false;
        assert(f.store.save(config));
        assert(f.store.save_message_schedule(keyed) && f.store.load());
        config.enabled = true;
        const auto only_cw = f.flash.bytes;
        assert(!f.store.save(config) && f.flash.bytes == only_cw);
        f.clock.now = 117 * ns;
        f.scheduler.poll();
        assert(f.store.message_in_flight());
        auto before = f.flash.bytes;
        for (unsigned t = 118; t <= 121; ++t) {
            f.clock.now = t * ns;
            f.scheduler.poll();
        }
        assert(f.flash.bytes == before && !f.store.wspr_watermark());
        assert(f.store.last_message_start() == f.clock.utc + start * ns);
        assert(f.store.rotation().preview(solar, Period::Basic)->index == 0);
        network_test::Fixture reboot;
        reboot.flash.bytes = before;
        assert(reboot.store.load() && reboot.scheduler.message_recovery_required());
        for (unsigned t = 122; t <= 128; ++t) {
            f.clock.now = t * ns;
            f.scheduler.poll();
        }
        assert(!f.store.message_in_flight() && trace.jobs == std::vector<unsigned>{0});
        assert(trace.mark == (start == 120 ? m.mark_frequency_nhz :
                              start == 121 ? *solar.day_message_nhz : *solar.night_message_nhz));
        f.clock.now = 235 * ns;
        f.scheduler.poll();
        assert((trace.jobs == std::vector<unsigned>{0}));
        assert(f.store.load() && !f.store.wspr_watermark());
        assert(f.store.rotation().preview(solar, Period::Basic)->index == 0);
    }
}
