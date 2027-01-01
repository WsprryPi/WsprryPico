// SPDX-License-Identifier: MIT
#include "standalone/solar_record.hpp"

#include <bit>
namespace wsprrypico::standalone {
namespace {
// Six bits cover every character in a valid dial, unit, alias or separator.
// The worst case is independent of casing, unit changes and repeated entries.
constexpr std::string_view alphabet = "0123456789.,: \tacefghklmrwyzACEFGHKLMRWYZ";
static_assert(alphabet.size() <= 64);
constexpr auto list_bytes = 2 + (6 * DialList::max_chars + 7) / 8;
static_assert(4 + 1 + 2 * 17 + 16 + 5 * list_bytes <= SolarRecord::maximum);
struct Writer {
    std::string bytes;
    void number(std::uint64_t v, unsigned n) {
        for (unsigned i = 0; i < n; ++i) {
            bytes.push_back(static_cast<char>(v & 255));
            v >>= 8;
        }
    }
    bool text(std::string_view input) {
        if (input.size() > DialList::max_chars)
            return false;
        number(input.size(), 2);
        unsigned value = 0, bits = 0;
        for (char c : input) {
            auto index = alphabet.find(c);
            if (index == alphabet.npos)
                return false;
            value |= static_cast<unsigned>(index) << bits;
            bits += 6;
            if (bits >= 8) {
                number(value, 1);
                value >>= 8;
                bits -= 8;
            }
        }
        if (bits)
            number(value, 1);
        return true;
    }
};
struct Reader {
    std::string_view bytes;
    bool ok = true;
    std::uint64_t number(unsigned n) {
        if (bytes.size() < n) {
            ok = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (unsigned i = 0; i < n; ++i)
            v |= std::uint64_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
        bytes.remove_prefix(n);
        return v;
    }
    std::optional<std::string> text() {
        const auto count = number(2);
        if (!ok || count > DialList::max_chars || (count * 6 + 7) / 8 > bytes.size())
            return {};
        std::string result;
        result.reserve(count);
        unsigned value = 0, bits = 0;
        while (result.size() < count) {
            if (bits < 6) {
                value |= static_cast<unsigned>(number(1)) << bits;
                bits += 8;
            }
            const unsigned index = value & 63;
            if (index >= alphabet.size())
                return {};
            result.push_back(alphabet[index]);
            value >>= 6;
            bits -= 6;
        }
        if (value)
            return {};
        return result;
    }
};
} // namespace
std::optional<std::string> SolarRecord::encode(const SolarSettings& s) {
    Writer w;
    if (s.day_message_nhz == 0 || s.night_message_nhz == 0) return {};
    const bool ordinary = s.day_message_nhz || s.night_message_nhz;
    w.bytes = ordinary ? "SOL3" : "SOL2";
    w.number(s.enabled | (s.day << 1) | (s.night << 2) | (s.ordinary_gps << 3) |
                 (s.windows.gps << 4),
             1);
    for (auto p : {s.windows.morning, s.windows.evening}) {
        if (p.wspr_dial_frequency_hz || p.lower_mdeg < -90000 || p.upper_mdeg > 90000 ||
            p.lower_mdeg >= p.upper_mdeg || p.message_frequency_nhz == 0)
            return {};
        w.number(p.enabled, 1);
        w.number(static_cast<std::uint32_t>(p.lower_mdeg), 4);
        w.number(static_cast<std::uint32_t>(p.upper_mdeg), 4);
        w.number(p.message_frequency_nhz.value_or(0), 8);
    }
    if (ordinary) {
        w.number(s.day_message_nhz.value_or(0), 8);
        w.number(s.night_message_nhz.value_or(0), 8);
    }
    for (unsigned i = 0; i < s.lists.size(); ++i) {
        const auto& list = s.lists[i];
        if (!w.text(list.entered))
            return {};
        if (i == 0 && list.entered.empty() && list.hz.empty())
            continue;
        auto parsed = DialList::parse(list.entered, static_cast<Period>(i));
        if (!parsed || parsed->entered != list.entered || parsed->hz != list.hz)
            return {};
    }
    if (w.bytes.size() > maximum)
        return {};
    return std::move(w.bytes);
}
std::optional<SolarSettings> SolarRecord::decode(std::string_view bytes) {
    if (bytes.size() > maximum || (!bytes.starts_with("SOL2") && !bytes.starts_with("SOL3")))
        return {};
    Reader r{bytes.substr(4)};
    auto flags = r.number(1);
    if (flags > 31)
        return {};
    SolarSettings s;
    s.enabled = flags & 1;
    s.day = flags & 2;
    s.night = flags & 4;
    s.ordinary_gps = flags & 8;
    s.windows.gps = flags & 16;
    for (auto* p : {&s.windows.morning, &s.windows.evening}) {
        auto enabled = r.number(1);
        if (enabled > 1)
            return {};
        p->enabled = enabled;
        p->lower_mdeg = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(r.number(4)));
        p->upper_mdeg = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(r.number(4)));
        if (auto hz = r.number(8))
            p->message_frequency_nhz = hz;
        if (!r.ok || p->lower_mdeg < -90000 || p->upper_mdeg > 90000 ||
            p->lower_mdeg >= p->upper_mdeg)
            return {};
    }
    if (bytes.starts_with("SOL3")) {
        if (auto hz = r.number(8)) s.day_message_nhz = hz;
        if (auto hz = r.number(8)) s.night_message_nhz = hz;
        if (!r.ok || (!s.day_message_nhz && !s.night_message_nhz)) return {};
    }
    for (unsigned i = 0; i < s.lists.size(); ++i) {
        auto text = r.text();
        if (!text)
            return {};
        if (!i && text->empty())
            continue;
        auto parsed = DialList::parse(*text, static_cast<Period>(i));
        if (!parsed || parsed->entered != *text)
            return {};
        s.lists[i] = std::move(*parsed);
    }
    if (!r.bytes.empty())
        return {};
    return s;
}
} // namespace wsprrypico::standalone
