// SPDX-License-Identifier: MIT
#include "standalone/solar_record.hpp"
#include "standalone/storage.hpp"
#include "standalone/progress.hpp"

#include <algorithm>
#include <cassert>
using namespace wsprrypico::standalone;
namespace {
struct Memory final : Flash {
    std::array<std::uint8_t, 8192> bytes;
    int remaining = 8192;
    unsigned erases = 0;
    Memory() {
        bytes.fill(255);
    }
    bool read(std::size_t at, std::span<std::uint8_t> out) override {
        assert(at + out.size() <= bytes.size());
        std::copy_n(bytes.begin() + at, out.size(), out.begin());
        return true;
    }
    bool erase(std::size_t at) override {
        assert(at == 0 || at == 4096);
        ++erases;
        std::fill_n(bytes.begin() + at, 4096, 255);
        return true;
    }
    bool program(std::size_t at, std::span<const std::uint8_t> page) override {
        assert(page.size() == 256 && at % 256 == 0 && at + 256 <= bytes.size());
        for (auto value : page) {
            if (!remaining)
                return false;
            --remaining;
            assert(bytes[at] == 255);
            bytes[at++] = value;
        }
        return true;
    }
};
void sector_progress(const SolarSettings& solar) {
    // A migration clears legacy Signal fields but retains unrelated draft settings.
    Memory media;
    media.remaining = 32768;
    Progress draft(media);
    const auto fields =
        wsprrypico::execution::json::parse(
            R"({"callsign":"K1ABC","ntp_ipv4":"pool.ntp.org","wifi":{"ssid":"test","password":"private-draft"}})")
            .value();
    const std::string receipt(64, 'a');
    assert(draft.load() && draft.save(fields, receipt));
    assert(draft.stage_solar(solar, 7) && draft.discard_legacy_signal());
    assert(!draft.solar_draft(7) && draft.fields().find("pool.ntp.org") != std::string::npos);
    assert(draft.save(fields, receipt));
    Journal raw(media, 0, 4096);
    assert(raw.load_settings() && raw.data().starts_with("DRF4{"));
    const auto json = raw.data().substr(4);
    constexpr std::uint64_t base = 0x0102030405060708ULL;
    const auto tail =
        std::string("\0\x08\x07\x06\x05\x04\x03\x02\x01", 9) + SolarRecord::encode(solar).value();
    const auto check = [&](Progress& loaded) {
        assert(loaded.load() && loaded.solar_draft(base) && !loaded.solar_draft(base + 1));
        assert(SolarRecord::encode(*loaded.solar_draft(base)) == SolarRecord::encode(solar));
        assert(loaded.fields(false) == draft.fields(false) && loaded.receipt() == draft.receipt());
        assert(loaded.fields(false).find("private-draft") != std::string::npos);
        assert(loaded.fields().find("private-draft") == std::string::npos);
        assert(loaded.outcomes() == draft.outcomes());
    };

    // Reproduce the previous writer without calling stage_solar on the tagged record.
    auto old = media;
    Journal affected(old, 0, 4096);
    assert(affected.load_settings() && affected.append_sector("DRF4" + json + tail));
    const auto before = old;
    Progress recovered(old);
    check(recovered);
    assert(old.bytes == before.bytes && old.erases == before.erases &&
           old.remaining == before.remaining);
    assert(recovered.sequence() == affected.sequence());
    assert(recovered.stage_solar(solar, base + 1));
    assert(affected.load_settings() && affected.data().starts_with(json));
    Progress again(old);
    assert(again.load() && again.solar_draft(base + 1) && !again.solar_draft(base));

    // New combined records use the original untagged layout, even after migration.
    assert(draft.stage_solar(solar, base));
    assert(raw.load_settings() && raw.data() == json + tail);
    Progress rebooted(media);
    check(rebooted);

    // A Solar-only record can legitimately precede any ordinary draft.
    Memory empty;
    Progress first(empty);
    assert(first.load() && first.stage_solar(solar, base));
    Progress solar_only(empty);
    assert(solar_only.load() && solar_only.solar_draft(base));

    // A valid journal CRC cannot excuse malformed content or trigger rollback.
    for (const auto& bad : {"DRF4" + json + tail.substr(0, 8), "DRF4" + json + tail.substr(0, 9),
                            "DRF4" + json + tail + "x", "DRF4" + tail, "DRF4{}" + tail,
                            "DRF4DRF4" + json + tail, json, std::string("DRF4")}) {
        auto invalid = media;
        Journal corrupt(invalid, 0, 4096);
        assert(corrupt.load_settings() && corrupt.append_sector(bad));
        Progress refused(invalid);
        assert(!refused.load() && !refused.healthy() && !refused.solar_draft(base));
    }
}
} // namespace
int main() {
    SolarSettings solar;
    for (unsigned i = 0; i < 5; ++i) {
        std::string text;
        for (unsigned j = 0; j < 32; ++j) {
            if (j)
                text += ", ";
            text += "14." + std::to_string(100000 + i * 32 + j) + "MHz";
        }
        solar.lists[i] = DialList::parse(text, static_cast<Period>(i)).value();
    }
    solar.windows.morning.message_frequency_nhz = 10140000000000000ULL;
    auto packed = SolarRecord::encode(solar).value();
    assert(packed.size() == 1724);
    auto decoded = SolarRecord::decode(packed).value();
    for (unsigned i = 0; i < 5; ++i) {
        assert(decoded.lists[i].entered == solar.lists[i].entered);
        assert(decoded.lists[i].hz == solar.lists[i].hz);
    }
    assert(decoded.windows == solar.windows);
    for (unsigned n = 0; n < packed.size(); ++n)
        assert(!SolarRecord::decode(std::string_view(packed).substr(0, n)));
    assert(!SolarRecord::decode(packed + "x"));
    for (auto spelling : {"14095.600kHz", "14.095600mhz", "14095600Hz", "60m:wrc15"}) {
        auto variant = solar;
        std::string text;
        for (unsigned j = 0; j < 32; ++j) {
            if (j)
                text += ',';
            text += spelling;
        }
        for (auto& list : variant.lists)
            list = DialList::parse(text, Period::Basic).value();
        const auto encoded = SolarRecord::encode(variant).value();
        const auto restored = SolarRecord::decode(encoded).value();
        for (const auto& list : restored.lists)
            assert(list.entered == text);
    }
    // Fill all five lists to both limits. Mixed notation must round-trip
    // exactly even when every frequency is different.
    for (unsigned i = 0; i < 5; ++i) {
        const auto owner = static_cast<Period>(i);
        std::string text;
        for (unsigned j = 0; j < 32; ++j) {
            if (j)
                text += ", ";
            auto n = std::to_string(600 + i * 32 + j);
            switch (j % 4) {
            case 0: text += "14095" + n + "Hz"; break;
            case 1: text += "14095." + n + "kHz"; break;
            case 2: text += "14.095" + n + "MHz"; break;
            case 3: text += "0.014095" + n + "GHz"; break;
            }
        }
        assert(text.size() <= 512);
        assert(!DialList::parse(text + " 0", owner));
        text.resize(512, ' ');
        assert(!DialList::parse(text + " ", owner));
        solar.lists[i] = DialList::parse(text, owner).value();
    }
    packed = SolarRecord::encode(solar).value();
    assert(packed.size() == 1969);
    solar.day_message_nhz = 10140000000000000ULL;
    solar.night_message_nhz = 14096900000000000ULL;
    packed = SolarRecord::encode(solar).value();
    assert(packed.size() == 1985);
    assert(SolarRecord::decode(packed)->day_message_nhz == solar.day_message_nhz);
    assert(SolarRecord::decode(packed)->night_message_nhz == solar.night_message_nhz);
    decoded = SolarRecord::decode(packed).value();
    for (unsigned i = 0; i < 5; ++i) {
        assert(decoded.lists[i].entered == solar.lists[i].entered);
        assert(decoded.lists[i].hz.size() == 32);
        for (unsigned j = 0; j < 32; ++j)
            assert(decoded.lists[i].hz[j] == 14095600 + i * 32 + j);
    }
    sector_progress(solar);
    Memory progress_flash;
    Progress progress(progress_flash);
    const auto partial = wsprrypico::execution::json::parse(R"({"callsign":"K1ABC"})").value();
    const std::string receipt(64, 'a');
    assert(progress.load() && progress.save(partial, receipt));
    const auto fields = progress.fields();
    assert(progress.stage_solar(solar, 7));
    Progress reboot(progress_flash);
    assert(reboot.load() && reboot.solar_draft(7) && !reboot.solar_draft(8));
    assert(reboot.fields() == fields && reboot.receipt() == progress.receipt());
    assert(reboot.erase() && !reboot.solar_draft(7));
    assert(reboot.save(partial, receipt) && reboot.load() && reboot.fields() == fields);
    Memory flash;
    Journal old(flash, 0, 2048);
    assert(old.load() && old.append("enabled") && old.append("stopped"));
    std::string data(4032, 'a');
    for (int generation = 3; generation <= 6; ++generation) {
        Journal current(flash, 0, 4096);
        assert(current.load());
        const auto saved = current.data();
        assert(!current.append(data + "x") && current.healthy());
        for (int cut = 0; cut <= 4096; cut += cut % 256 == 0 ? 1 : 255) {
            auto copy = flash;
            copy.remaining = cut;
            Journal candidate(copy, 0, 4096);
            assert(candidate.load() && candidate.append(data) == (cut == 4096));
            Journal recovered(copy, 0, 4096);
            if (recovered.load()) {
                assert(recovered.data() == (cut == 4096 ? data : saved));
                assert(recovered.sequence() == unsigned(generation - (cut != 4096)));
            }
            if (cut == 4096) {
                Journal downgrade(copy, 0, 2048);
                assert(!downgrade.load());
            }
        }
        flash.remaining = 4096;
        assert(current.append(data));
        assert(flash.erases == unsigned(generation - 2));
        assert(current.load() && current.data() == data);
        auto corrupt = flash;
        corrupt.bytes[current.latest_offset() + 55] ^= 1;
        Journal refused(corrupt, 0, 4096);
        assert(!refused.load());
        data[0]++;
    }
}
