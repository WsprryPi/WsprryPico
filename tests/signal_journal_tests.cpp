// SPDX-License-Identifier: MIT
#include "standalone/signal_journal.hpp"
#include "standalone/storage.hpp"
#include "standalone/solar_record.hpp"

#include <algorithm>
#include <cassert>
#include <iostream>

using namespace wsprrypico::standalone;
using namespace flash_layout;
struct Media : Flash {
    std::array<std::uint8_t, signal_size> bytes;
    unsigned writes = 0, fail = 0, partial = 0;
    Media() {
        bytes.fill(255);
    }
    bool read(std::size_t pos, std::span<std::uint8_t> data) override {
        assert(pos + data.size() <= bytes.size());
        std::copy_n(bytes.begin() + pos, data.size(), data.begin());
        return true;
    }
    bool erase(std::size_t pos) override {
        assert(pos % 4096 == 0 && pos + 4096 <= bytes.size());
        if (++writes == fail) {
            std::fill_n(bytes.begin() + pos, partial, 255);
            return false;
        }
        std::fill_n(bytes.begin() + pos, 4096, 255);
        return true;
    }
    bool program(std::size_t pos, std::span<const std::uint8_t> data) override {
        assert(pos % 256 == 0 && data.size() == 256 && pos + 256 <= bytes.size());
        if (++writes == fail) {
            std::copy_n(data.begin(), partial, bytes.begin() + pos);
            return false;
        }
        for (auto b : data) {
            assert(bytes[pos] == 255);
            bytes[pos++] = b;
        }
        return true;
    }
};
// Use the pre-transition wire shape, including the retired absolute UTC anchor.
static void check_legacy_permissions(Config config, const MessageSchedule& cw) {
    for (const bool with_solar : {false, true}) {
        for (const bool with_logging : {false, true}) {
            for (unsigned permissions = 0; permissions < 4; ++permissions) {
                Media old, banks;
                config.enabled = permissions & 1;
                Store writer(old);
                assert(writer.load() && writer.save(config));
                Journal mixed(old, 0, 2048);
                assert(mixed.load_settings());
                std::string record = with_logging ? R"({"schema":"standalone-state/4","config":)"
                                                  : R"({"schema":"standalone-state/3","config":)";
                record += mixed.data() + R"(,"message_schedule":{"enabled":)";
                record += permissions & 2 ? "true" : "false";
                record += R"(,"first_start_utc_ns":"1793001605000000000","period_s":600,"expires_utc_s":0,"message":)";
                record += wsprrypico::encoding::serialize_message(cw.message) + "}";
                if (with_logging)
                    record += R"(,"logging":{"enabled":true,"maximum_severity":4})";
                record += "}";
                if (with_solar) {
                    auto policy = SolarSettings::migrate(config);
                    policy.enabled = true;
                    auto packed = SolarRecord::encode(policy);
                    assert(packed);
                    record.push_back(0);
                    assert(mixed.append_sector(record + *packed));
                } else {
                    assert(mixed.append(record));
                }
                SignalJournal signal(banks);
                Store candidate(old);
                candidate.signal_journal(signal);
                const auto writes = old.writes;
                if (permissions) {
                    assert(!candidate.load() && !candidate.healthy());
                    assert(old.writes == writes && banks.writes == 0);
                    continue;
                }
                assert(candidate.load() && candidate.load());
                assert(!candidate.message_schedule() && !candidate.solar());
                assert(signal.selection() == SignalJournal::Selection{});
                auto retained = config;
                retained.callsign.clear();
                retained.locator.clear();
                retained.power_dbm = 0;
                retained.schedules.clear();
                retained.expires_utc_s = 0;
                retained.wspr_dial_frequency_hz.reset();
                assert(candidate.config() == retained);
                assert(candidate.logging_settings().enabled == with_logging);
                assert(candidate.logging_settings().maximum_severity == (with_logging ? 4U : 6U));
            }
        }
    }
}
// Exercise the production encoders together, including JSON escaping and
// the shared Si5351/expander bus. Keep this hardware for all profile switches.
static wsprrypico::hardware::FilterSettings populate_hardware(Config& config) {
    using namespace wsprrypico;
    config.ssid = std::string(32, '"');
    config.password = std::string(63, '"');
    config.ntp_ipv4 = std::string(63, 'a') + "." + std::string(63, 'b') + "." +
                      std::string(63, 'c') + "." + std::string(61, 'd');
    config.schedules.clear();
    for (unsigned i = 0; i < 8; ++i)
        config.schedules.push_back({86400, (712 + i) * 120});
    config.locator = "EM18AX";
    config.power_dbm = 60;
    config.expires_utc_s = 1800000001;
    config.allow_unqualified_frequency = config.allow_non_amateur_frequency = true;
    config.gpio_drive_ma = 12;
    config.manual_correction_ppb = -100000;
    config.wspr_dial_frequency_hz = 14095600;
    config.ntp_timeout_s = 86400;
    config.amplifier_timing = {1000, 1000};
    config.pins.engine = hardware::PinPlan::Engine::I2c;
    config.pins.rf.reset();
    config.pins.i2c_pair = 1;
    config.pins.amplifier = 12;
    config.pins.amplifier_active_high = false;
    config.pins.indicator = hardware::PinPlan::Indicator::External;
    config.pins.indicator_gp = 13;
    config.pins.indicator_active_high = false;
    config.si5351.emplace();
    config.si5351->synthesis.reference_hz = 25000000;
    config.si5351->synthesis.reference = rf::si5351::Reference::ExternalXa;
    config.si5351->synthesis.drive_ma = 8;
    config.si5351->synthesis.loopback = rf::si5351::Output::Clk2;
    config.si5351->loopback_input = 7;
    config.si5351->gate_active_high = false;
    config.si5351->manual_correction_ppb = -100000;
    auto& gps = config.gps.emplace();
    gps.enabled = gps.pairing_qualified = true;
    gps.receiver = hardware::GpsSettings::Receiver::E108;
    gps.tx_gp = 0;
    gps.baud = 115200;
    gps.position_maximum_age_s = 3600;
    gps.calibration_maximum_age_s = 86400;
    gps.capture_uncertainty_us = 100000;
    hardware::FilterSettings settings;
    settings.required = true;
    settings.release_ms = settings.settle_ms = hardware::FilterSettings::maximum_delay_ms;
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
    chip.inversion_mask = 255;
    assert(validate_rf_configuration(config, settings).empty());
    return settings;
}
int main() {
    using Mode = SignalJournal::Mode;
    Media legacy, profiles;
    auto c = factory_config();
    c.callsign = "AA0NT";
    c.locator = "EM18";
    c.power_dbm = 37;
    c.ssid = "test-network";
    c.password = "test-password";
    c.manual_correction_ppb = 12;
    Store prior(legacy);
    assert(prior.load() && prior.save(c));
    SignalJournal journal(profiles);
    Store migrated(legacy);
    migrated.signal_journal(journal);
    assert(migrated.load() && migrated.config());
    assert(migrated.config()->callsign.empty() && migrated.config()->schedules.empty() &&
           migrated.config()->password == c.password && migrated.config()->manual_correction_ppb == 12);
    assert(migrated.apply_wspr(c));
    c.enabled = true;
    assert(migrated.save(c));
    SignalJournal restarted(profiles);
    Store restored(legacy);
    restored.signal_journal(restarted);
    assert(restored.load() && restored.config() == c);
    assert(restored.disable_schedules());
    c.enabled = false;
    assert(restored.load() && restored.config() == c);
    MessageSchedule cw;
    cw.message.job_id = std::string(32, '0');
    cw.message.mode = "qrss";
    cw.message.text = "E";
    cw.message.mark_frequency_nhz = 10140000000000000ULL;
    cw.message.dot_ns = cw.message.intra_gap_ns = 1000000000;
    cw.message.dash_ns = cw.message.character_gap_ns = 3000000000ULL;
    cw.message.word_gap_ns = 7000000000ULL;
    cw.message.allow_frequency_adjustment = true;
    check_legacy_permissions(c, cw);
    assert(restored.save_cw_draft(cw));
    const auto draft_revision = restarted.revision();
    assert(restored.save_cw_draft(cw) && restarted.revision() == draft_revision);
    assert(restored.load() && !restored.message_schedule() && !restarted.selection().enabled);
    assert(restored.cw_profiles_json(true).find(serialize_message_schedule(cw)) != std::string::npos);
    cw.enabled = true;
    assert(!restored.save_cw_draft(cw));
    cw.enabled = false;
    assert(restored.save_message_schedule(cw));
    assert(restored.cw_profiles_json(true).find(serialize_message_schedule(cw)) == std::string::npos);
    auto running = cw;
    running.enabled = true;
    assert(restored.save_message_schedule(running));
    const auto locked = profiles.bytes;
    auto edit = cw;
    edit.start_second = 9;
    assert(!restored.save_cw_draft(edit));
    auto changed = c;
    changed.manual_correction_ppb++;
    assert(!restored.save(changed));
    assert(restored.healthy() && profiles.bytes == locked && restored.message_schedule()->enabled);
    assert(restored.disable_schedules() && restored.load() && !restored.message_schedule()->enabled);
    const auto check_signal = [&, selected = restarted.selection(),
                               applied = restored.cw_profiles_json(),
                               drafts = restored.cw_profiles_json(true)] {
        assert(restored.load() && restarted.selection() == selected);
        assert(restored.cw_profiles_json() == applied && restored.cw_profiles_json(true) == drafts);
    };
    const auto filters = populate_hardware(c);
    assert(restored.save(c));
    check_signal();
    assert(restored.save_filters(filters));
    check_signal();
    assert(restored.save_logging({true, 7}) && restored.load());
    assert(restored.config() == c && restored.filters() == filters);
    auto solar = SolarSettings::migrate(c);
    solar.enabled = true;
    for (unsigned i = 0; i < solar.lists.size(); ++i) {
        std::string entered;
        for (unsigned j = 0; j < DialList::limit; ++j) {
            if (j) entered += ", ";
            entered += j % 2 ? "14." + std::to_string(100000 + i * 32 + j) + "MHz"
                             : std::to_string(14100000 + i * 32 + j) + "Hz";
        }
        assert(entered.size() <= DialList::max_chars);
        entered.resize(DialList::max_chars, ' ');
        auto list = DialList::parse(entered, static_cast<Period>(i));
        assert(list && list->hz.size() == DialList::limit);
        solar.lists[i] = *list;
    }
    solar.day_message_nhz = cw.message.mark_frequency_nhz + 1;
    solar.night_message_nhz = cw.message.mark_frequency_nhz + 2;
    solar.windows.evening.message_frequency_nhz = cw.message.mark_frequency_nhz + 3;
    solar.windows.morning.message_frequency_nhz = cw.message.mark_frequency_nhz;
    assert(restored.apply_solar(solar));
    check_signal();
    auto dfcw = cw;
    dfcw.message.mode = "dfcw";
    dfcw.message.space_frequency_nhz = cw.message.mark_frequency_nhz + 5000000000ULL;
    assert(restored.save_message_schedule(dfcw));
    assert(!restored.solar()->windows.morning.message_frequency_nhz);
    assert(!restored.solar()->day_message_nhz && !restored.solar()->night_message_nhz);
    assert(restored.load() && restored.message_schedule()->message.mode == "dfcw");
    assert(restored.save_message_schedule(cw));
    assert(restored.load() && restored.solar()->windows.morning.message_frequency_nhz == cw.message.mark_frequency_nhz);
    assert(restored.solar()->day_message_nhz == solar.day_message_nhz);
    assert(restored.solar()->night_message_nhz == solar.night_message_nhz);
    assert(restored.solar()->windows.evening.message_frequency_nhz == solar.windows.evening.message_frequency_nhz);
    c.manual_correction_ppb++;
    const auto mode = restarted.selection().mode;
    assert(restored.save(c) && restored.load());
    assert(restarted.selection().mode == mode && mode != SignalJournal::Mode::Wspr);
    assert(restored.save(c) && restored.load());
    assert(restored.config() == c);
    assert(restarted.length(SignalRegion::Wspr) == 14 + 8 * 8 + 5 * (2 + 384));
    for (unsigned i = 0; i < solar.lists.size(); ++i) {
        assert(restored.solar()->lists[i].entered == solar.lists[i].entered);
        assert(restored.solar()->lists[i].hz == solar.lists[i].hz);
    }
    auto fskcw = cw;
    fskcw.message.mode = "fskcw";
    fskcw.message.space_frequency_nhz = cw.message.mark_frequency_nhz - 5000000000ULL;
    unsigned owner = 0;
    for (auto profile : {cw, fskcw, dfcw}) {
        profile.start_minute = profile.start_second = 59;
        profile.repeat_minutes = MessageSchedule::maximum_minutes;
        profile.message.repeat_count = 8;
        profile.message.repeat_gap_ns = 200'000'000'000ULL;
        profile.message.text = std::string(32, 'E');
        assert(wsprrypico::encoding::measure_message(profile.message).calculated_events == 512);
        assert(restored.save_message_schedule(profile));
        auto policy = solar;
        const auto base = cw.message.mark_frequency_nhz + ++owner * 1000000000ULL;
        policy.day_message_nhz = base;
        policy.night_message_nhz = base + 1;
        policy.windows.morning.message_frequency_nhz = base + 2;
        policy.windows.evening.message_frequency_nhz = base + 3;
        assert(restored.apply_solar(policy));
        profile.message.text = std::string(32, 'T');
        assert(restored.save_cw_draft(profile));
        assert(restored.cw_profiles_json(true).find(serialize_message_schedule(profile)) != std::string::npos);
    }
    assert(restored.load() && restarted.selection().applied == 15 && !restarted.selection().enabled);
    assert(restored.apply_wspr(c) && restored.load() && restarted.selection().mode == Mode::Wspr);
    c.enabled = true;
    assert(restored.save(c));
    const auto enabled_revision = restarted.revision();
    assert(!restored.restore_solar(SolarSettings::migrate(c)) && restored.solar());
    assert(!restored.save_message_schedule(cw));
    assert(restored.healthy() && restarted.revision() == enabled_revision && restored.config()->enabled);
    assert(restored.disable_schedules());
    c.enabled = false;
    const auto applied_profiles = restored.cw_profiles_json();
    const auto drafts = restored.cw_profiles_json(true);
    // Cold-load using new owners, then verify that switching needs metadata only.
    const auto populated = profiles.bytes;
    {
        SignalJournal boot(profiles);
        Store cold(legacy);
        cold.signal_journal(boot);
        assert(cold.load() && cold.config() == c && cold.filters() == filters);
        assert(cold.cw_profiles_json() == applied_profiles && cold.cw_profiles_json(true) == drafts);
        assert(cold.solar() && cold.solar()->enabled && !boot.selection().enabled);
        assert(profiles.bytes == populated);
    }
    constexpr std::array<std::string_view,4> modes{"wspr","qrss","fskcw","dfcw"};
    for (auto from : modes) {
        for (unsigned i = 0; i < modes.size(); ++i) {
            if (from == modes[i]) continue;
            assert(restored.select_signal(from) && restored.load());
            assert(restored.select_signal(modes[i]) && restored.load());
            assert(static_cast<unsigned>(restarted.selection().mode) == i && !restarted.selection().enabled);
            const auto selection = restarted.selection();
            const auto revision = restarted.revision();
            assert(restored.save(c) && restored.load());
            assert(restarted.selection() == selection && restarted.revision() == revision);
            assert(restored.cw_profiles_json() == applied_profiles && restored.cw_profiles_json(true) == drafts);
            const auto last = i ? i : static_cast<unsigned>(std::find(modes.begin(), modes.end(), from) - modes.begin());
            assert(static_cast<unsigned>(restarted.selection().last_cw) == last);
            const auto base = cw.message.mark_frequency_nhz + last * 1000000000ULL;
            const auto& policy = *restored.solar();
            assert(policy.day_message_nhz == base && policy.night_message_nhz == base + 1);
            assert(policy.windows.morning.message_frequency_nhz == base + 2);
            assert(policy.windows.evening.message_frequency_nhz == base + 3);
            for (unsigned k = 0; k < solar.lists.size(); ++k)
                assert(policy.lists[k].entered == solar.lists[k].entered);
            assert(*restored.config() == c && restored.filters() == filters);
            assert(std::equal(populated.begin(), populated.begin() + signal_offset(SignalRegion::Commit, false),
                              profiles.bytes.begin()));
            assert(restored.logging_settings().enabled && restored.logging_settings().maximum_severity == 7);
        }
    }
    assert(restored.solar()->lists[4].entered == solar.lists[4].entered);
    assert(restored.save(c) && restored.load());
    assert(restored.cw_profiles_json() == applied_profiles && restored.cw_profiles_json(true) == drafts);
    std::cout << "Applied and draft CW JSON bytes " << applied_profiles.size() << " " << drafts.size()
              << ", profile bank payloads";
    for (unsigned i = 0; i < 6; ++i)
        std::cout << " " << restarted.length(static_cast<SignalRegion>(i));
    std::cout << "\n";
    const auto baseline = SolarSettings::migrate(c);
    const auto unchanged = profiles.bytes;
    assert(!restored.restore_solar(solar) && profiles.bytes == unchanged);
    assert(restored.restore_solar(baseline));
    SignalJournal restored_journal(profiles);
    Store clean(legacy);
    clean.signal_journal(restored_journal);
    assert(clean.load() && !clean.solar() && clean.config() == c && clean.filters() == filters);
    assert(!restored_journal.selection().enabled && clean.cw_profiles_json() == applied_profiles &&
           clean.cw_profiles_json(true) == drafts);
    assert(!clean.restore_solar(baseline));
    Media m;
    SignalJournal j(m);
    std::string full(3840, 'a'), large(7936, 'b');
    SignalJournal::Records records{full, large, full, full, full, full};
    assert(!j.load() && j.initialize(records) && !j.initialize(records));
    for (unsigned cut = 1; cut <= m.writes; ++cut) {
        Media interrupted;
        interrupted.fail = cut;
        interrupted.partial = 127;
        SignalJournal first(interrupted);
        assert(!first.initialize(records));
        SignalJournal retry(interrupted);
        assert(retry.initialize(records) && retry.load() && retry.revision() == 1);
        assert(interrupted.bytes == m.bytes && !retry.selection().enabled);
    }
    Media foreign;
    foreign.bytes[signal_offset(SignalRegion::Hardware, false)] = 0;
    SignalJournal unknown(foreign);
    assert(!unknown.initialize(records) && foreign.writes == 0);
    auto s = j.selection();
    s.enabled = true;
    assert(!j.commit(1, s, records));
    s.enabled = false;
    s.applied = 15;
    assert(j.commit(1, s, records));
    for (auto from : {Mode::Wspr, Mode::Qrss, Mode::Fskcw, Mode::Dfcw}) {
        for (auto to : {Mode::Wspr, Mode::Qrss, Mode::Fskcw, Mode::Dfcw}) {
            if (from == to)
                continue;
            for (auto mode : {from, to}) {
                s.mode = mode;
                if (mode != Mode::Wspr)
                    s.last_cw = mode;
                assert(j.commit(j.revision(), s, records));
                SignalJournal reboot(m);
                assert(reboot.load() && reboot.selection() == s);
            }
        }
    }
    s.enabled = true;
    assert(j.commit(j.revision(), s, records));
    const auto revision = j.revision();
    m.writes = 0;
    assert(j.commit(revision, s, records) && !m.writes);
    assert(!j.commit(revision - 1, s, records) && !m.writes);
    std::string over(7937, 'a');
    records[1] = over;
    assert(!j.commit(revision, s, records) && !m.writes);
    records[1] = large;
    auto before = m;
    records[2] = "new QRSS";
    s.enabled = false;
    assert(j.commit(revision, s, records));
    const auto lo = signal_offset(SignalRegion::Qrss, false);
    const auto hi = signal_offset(SignalRegion::Fskcw, false);
    const auto meta = signal_offset(SignalRegion::Commit, false);
    assert(std::equal(m.bytes.begin(), m.bytes.begin() + lo, before.bytes.begin()));
    assert(std::equal(m.bytes.begin() + hi, m.bytes.begin() + meta, before.bytes.begin() + hi));
    std::array<std::uint8_t, 7936> out;
    std::size_t length;
    assert(j.read(SignalRegion::Qrss, out, length) && length == 8);
    assert(std::string_view(reinterpret_cast<const char*>(out.data()), length) == records[2]);
    for (unsigned fail = 1; fail <= m.writes; ++fail) {
        Media cut = before;
        cut.fail = fail;
        SignalJournal trial(cut);
        assert(!trial.commit(revision, s, records));
        SignalJournal reboot(cut);
        assert(reboot.load());
        assert(reboot.read(SignalRegion::Qrss, out, length));
        if (fail == m.writes) {
            assert(reboot.revision() == revision + 1 && !reboot.selection().enabled);
            assert(length == records[2].size());
        } else {
            assert(reboot.revision() == revision && reboot.selection().enabled);
            assert(length == full.size());
        }
    }
    for (unsigned fail = 1; fail <= m.writes; ++fail) {
        for (unsigned prefix : {1u, 16u, 127u, 252u, 255u}) {
            Media torn = before;
            torn.fail = fail;
            torn.partial = prefix;
            SignalJournal trial(torn);
            assert(!trial.commit(revision, s, records));
            SignalJournal reboot(torn);
            if (!reboot.load()) {
                assert(!reboot.selection().enabled);
                continue;
            }
            assert(reboot.read(SignalRegion::Qrss, out, length));
            if (reboot.revision() == revision) {
                assert(fail < m.writes && reboot.selection().enabled && length == full.size());
            } else {
                assert(reboot.revision() == revision + 1 && !reboot.selection().enabled);
                assert(length == records[2].size());
            }
        }
    }
    // Change all six full banks in one transaction. No readable revision
    // may mix the old and new payloads, including both WSPR sectors.
    const std::string changed_small(3840, 'x'), changed_large(7936, 'y');
    const SignalJournal::Records replacement{changed_small, changed_large, changed_small,
                                             changed_small, changed_small, changed_small};
    Media complete = before;
    assert(SignalJournal(complete).commit(revision, s, replacement));
    for (unsigned fail = 1; fail <= complete.writes; ++fail) {
        for (unsigned prefix : {0u, 127u, 255u}) {
            Media interrupted = before;
            interrupted.fail = fail;
            interrupted.partial = prefix;
            assert(!SignalJournal(interrupted).commit(revision, s, replacement));
            SignalJournal reboot(interrupted);
            if (!reboot.load()) {
                assert(!reboot.selection().enabled);
                continue;
            }
            const bool newer = reboot.revision() == revision + 1;
            assert((newer || reboot.revision() == revision) && reboot.selection().enabled != newer);
            for (unsigned i = 0; i < replacement.size(); ++i) {
                assert(reboot.read(static_cast<SignalRegion>(i), out, length));
                const auto expected = newer ? replacement[i] : i == 1 ? std::string_view(large) : std::string_view(full);
                assert(std::string_view(reinterpret_cast<const char*>(out.data()), length) == expected);
            }
        }
    }
    auto damaged = m;
    damaged.bytes[lo + 256] ^= 1;
    assert(!SignalJournal(damaged).load());
    auto pos = signal_offset(SignalRegion::Commit, j.revision() & 1);
    m.bytes[pos] ^= 1;
    assert(!j.load() && !j.selection().enabled);
    std::fill_n(m.bytes.begin() + pos, 4096, 255);
    assert(!j.load() && !j.selection().enabled);
    std::cout << "Signal journal isolation and recovery passed\n";
}
