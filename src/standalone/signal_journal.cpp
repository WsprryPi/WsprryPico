// SPDX-License-Identifier: MIT
#include "standalone/signal_journal.hpp"
#include "standalone/storage.hpp"

#include <algorithm>
#include <cstring>

namespace wsprrypico::standalone {
namespace {
using namespace flash_layout;
using Region = SignalRegion;
using Page = std::array<std::uint8_t, 256>;
constexpr std::uint32_t magic = 0x01474953; // SIG, storage version 1
void put(Page& p, unsigned offset, std::uint64_t n, unsigned width) {
    for (unsigned i = 0; i < width; ++i, n >>= 8)
        p[offset + i] = static_cast<std::uint8_t>(n);
}
std::uint64_t get(const Page& p, unsigned offset, unsigned width) {
    std::uint64_t n = 0;
    while (width)
        n = n * 256 + p[offset + --width];
    return n;
}
std::uint32_t update_crc(std::uint32_t value, std::span<const std::uint8_t> data) {
    for (auto b : data) {
        value ^= b;
        for (unsigned bit = 0; bit < 8; ++bit)
            value = (value >> 1) ^ ((value & 1) ? 0xedb88320U : 0);
    }
    return value;
}
bool blank(const Page& p) {
    return std::all_of(p.begin(), p.end(), [](auto b) { return b == 255; });
}
bool valid(SignalJournal::Selection s) {
    const auto m = static_cast<unsigned>(s.mode);
    return m < 4 && s.last_cw >= SignalJournal::Mode::Qrss &&
           s.last_cw <= SignalJournal::Mode::Dfcw && (!m || s.mode == s.last_cw) &&
           s.applied < 16 && (!s.enabled || (s.applied & (1u << m)));
}
Page header(unsigned i, std::uint64_t generation, unsigned length) {
    Page p{};
    put(p, 0, magic, 4);
    p[4] = i;
    put(p, 8, generation, 8);
    put(p, 16, length, 2);
    return p;
}
} // namespace
bool SignalJournal::write_page(std::size_t offset, const Page& p) {
    Page check;
    return flash_.program(offset, p) && flash_.read(offset, check) && check == p;
}
bool SignalJournal::verify(unsigned i, std::span<std::uint8_t> out, const std::string_view* compare,
                           bool& equal) {
    const auto& ref = refs_[i];
    auto base = signal_offset(static_cast<Region>(i), ref.second);
    Page p;
    if (!flash_.read(base, p) || p != header(i, ref.generation, ref.length))
        return false;
    auto crc = update_crc(UINT32_MAX, p);
    equal = compare && compare->size() == ref.length;
    for (unsigned pos = 0; pos < ref.length; pos += 256) {
        const auto count = std::min<unsigned>(256, ref.length - pos);
        if (!flash_.read(base + 256 + pos, p))
            return false;
        crc = update_crc(crc, p);
        if (!out.empty())
            std::memcpy(out.data() + pos, p.data(), count);
        if (equal && std::memcmp(compare->data() + pos, p.data(), count))
            equal = false;
    }
    return ~crc == ref.crc;
}
bool SignalJournal::read(Region region, std::span<std::uint8_t> out, std::size_t& length) {
    auto i = static_cast<unsigned>(region);
    length = 0;
    if (!revision_ || i >= refs_.size() || out.size() < refs_[i].length)
        return false;
    bool ignored;
    if (!verify(i, out, nullptr, ignored)) {
        revision_ = 0;
        selection_ = {};
        return false;
    }
    length = refs_[i].length;
    return true;
}
bool SignalJournal::load() {
    revision_ = 0;
    selection_ = {};
    Page chosen{};
    std::uint64_t newest = 0;
    for (bool second : {false, true}) {
        const auto base = signal_offset(Region::Commit, second);
        Page p;
        if (!flash_.read(base, p))
            return false;
        if (blank(p))
            continue;
        const auto seq = get(p, 8, 8);
        if (!seq || (seq & 1) != second || get(p, 0, 4) != magic ||
            get(p, 252, 4) != ~update_crc(UINT32_MAX, std::span(p).first(252)))
            return false;
        if (seq > newest) {
            newest = seq;
            chosen = p;
        }
    }
    if (!newest)
        return false;
    Page retired;
    if (!flash_.read(signal_offset(Region::Commit, newest & 1) + 256, retired) || !blank(retired))
        return false;
    Selection s{static_cast<Mode>(chosen[4]), static_cast<Mode>(chosen[5]), chosen[6],
                chosen[7] != 0};
    if (chosen[7] > 1 || !valid(s))
        return false;
    for (unsigned i = 0; i < refs_.size(); ++i) {
        auto& r = refs_[i];
        const unsigned pos = 16 + i * 16;
        r.generation = get(chosen, pos, 8);
        r.crc = get(chosen, pos + 8, 4);
        r.length = get(chosen, pos + 12, 2);
        r.second = chosen[pos + 14] != 0;
        bool ignored;
        if (!r.generation || r.generation > newest || chosen[pos + 14] > 1 ||
            r.length > signal_bank_size(static_cast<Region>(i)) - 256 ||
            !verify(i, {}, nullptr, ignored))
            return false;
    }
    selection_ = s;
    revision_ = newest;
    return true;
}
bool SignalJournal::purge_hardware_history() {
    const auto expected = revision_;
    policy_refused_ = false;
    if (!expected || !load() || revision_ != expected) return false;
    const auto base = signal_offset(Region::Hardware, !refs_[5].second);
    if (!flash_.erase(base)) return false;
    Page page;
    for (unsigned pos = 0; pos < signal_bank_size(Region::Hardware); pos += page.size())
        if (!flash_.read(base + pos, page) || !blank(page)) return false;
    return true;
}
bool SignalJournal::initialize(const Records& records) {
    revision_ = 0;
    selection_ = {};
    refs_ = {};
    // Reconstruct the exact first transaction from the still-authoritative legacy
    // settings. Never erase a foreign bank, a complete commit or a later generation.
    return publish({}, records, true) && publish({}, records);
}
bool SignalJournal::commit(std::uint64_t expected, Selection s, const Records& records) {
    policy_refused_ = false;
    if (!expected || !load() || expected != revision_ || !valid(s))
        return false;
    if (s.enabled && (s.mode != selection_.mode || s.applied != selection_.applied)) {
        policy_refused_ = true;
        return false;
    }
    return publish(s, records);
}
bool SignalJournal::publish(Selection s, const Records& records, bool inspect_initial) {
    std::size_t scanned = 0;
    const auto erased_until = [&](std::size_t end) {
        Page check;
        for (; scanned < end; scanned += check.size())
            if (!flash_.read(scanned, check) || !blank(check)) return false;
        return true;
    };
    bool interrupted = false;
    const auto page = [&](std::size_t pos, const Page& expected) {
        if (!inspect_initial) return write_page(pos, expected);
        if (pos < scanned || !erased_until(pos)) return false;
        Page actual;
        if (!flash_.read(pos, actual)) return false;
        scanned += actual.size();
        if (pos == signal_offset(Region::Commit, true) && actual == expected) return false;
        // Accept only a contiguous sequence of verified pages and at most
        // one torn program. A later nonblank page requires explicit recovery.
        if (interrupted) return blank(actual);
        interrupted = actual != expected;
        for (unsigned i = 0; i < actual.size(); ++i)
            if ((actual[i] & expected[i]) != expected[i]) return false;
        return true;
    };
    if (revision_ == UINT64_MAX)
        return false;
    const auto next = revision_ + 1;
    auto refs = refs_;
    bool changed = false;
    std::array<bool, 6> dirty{};
    for (unsigned i = 0; i < records.size(); ++i) {
        if (records[i].size() > signal_bank_size(static_cast<Region>(i)) - 256)
            return false;
        bool equal = false;
        if (revision_ && !verify(i, {}, &records[i], equal))
            return false;
        if (equal)
            continue;
        if (s.enabled &&
            (!selection_.enabled || i == 0 || i == 5 || i == 1 + static_cast<unsigned>(s.mode))) {
            // All comparisons precede the first erase. A locked bank is not a media fault.
            policy_refused_ = true;
            return false;
        }
        changed = dirty[i] = true;
    }
    if (!changed && s == selection_)
        return true;
    for (unsigned i = 0; i < records.size(); ++i) {
        if (!dirty[i])
            continue;
        auto& r = refs[i];
        r.generation = next;
        r.second = !r.second;
        r.length = records[i].size();
        const auto region = static_cast<Region>(i);
        const auto base = signal_offset(region, r.second);
        for (unsigned pos = 0; pos < signal_bank_size(region); pos += erase_sector_size)
            if (!inspect_initial && !flash_.erase(base + pos))
                return false;
        Page p = header(i, next, r.length);
        if (!page(base, p))
            return false;
        auto crc = update_crc(UINT32_MAX, p);
        for (unsigned pos = 0; pos < r.length; pos += 256) {
            p.fill(0);
            std::memcpy(p.data(), records[i].data() + pos, std::min<unsigned>(256, r.length - pos));
            crc = update_crc(crc, p);
            if (!page(base + 256 + pos, p))
                return false;
        }
        r.crc = ~crc;
    }
    Page p{};
    put(p, 0, magic, 4);
    p[4] = static_cast<unsigned>(s.mode);
    p[5] = static_cast<unsigned>(s.last_cw);
    p[6] = s.applied;
    p[7] = s.enabled;
    put(p, 8, next, 8);
    for (unsigned i = 0; i < refs.size(); ++i) {
        const unsigned pos = 16 + i * 16;
        put(p, pos, refs[i].generation, 8);
        put(p, pos + 8, refs[i].crc, 4);
        put(p, pos + 12, refs[i].length, 2);
        p[pos + 14] = refs[i].second;
    }
    put(p, 252, ~update_crc(UINT32_MAX, std::span(p).first(252)), 4);
    const auto base = signal_offset(Region::Commit, next & 1);
    if (inspect_initial) return page(base, p) && erased_until(signal_size);
    if (!flash_.erase(base))
        return false;
    // Retain the last complete generation until every new reference verifies.
    // Acknowledge only after retiring the old permission, so erasing the
    // confirmed generation can never expose an earlier enabled selection.
    const auto old = revision_;
    revision_ = 0;
    selection_ = {};
    if (!write_page(base, p) || !load() || revision_ != next)
        return false;
    if (old && !write_page(signal_offset(Region::Commit, old & 1) + 256, Page{})) {
        revision_ = 0;
        selection_ = {};
        return false;
    }
    return true;
}
} // namespace wsprrypico::standalone
