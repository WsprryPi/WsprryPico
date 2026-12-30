// SPDX-License-Identifier: MIT
#include "standalone/solar.hpp"

#include <algorithm>
#include <cmath>

namespace wsprrypico::standalone {
namespace {
// Existing-common USB dial presets from WsprryPi src/band_lookup.cpp (MIT).
struct Preset {
    std::string_view name;
    std::uint32_t hz;
};
constexpr Preset presets[] = {
    {"2200m", 136000},      {"lf", 136000},    {"630m", 474200},  {"mf", 474200},
    {"160m", 1836600},      {"80m", 3568600},  {"60m", 5287200},  {"60m:legacy", 5287200},
    {"60m:wrc15", 5364700}, {"40m", 7038600},  {"30m", 10138700}, {"20m", 14095600},
    {"17m", 18104600},      {"15m", 21094600}, {"12m", 24924600}, {"10m", 28124600},
    {"6m", 50293000},       {"4m", 70091000},  {"2m", 144489000}};
std::optional<std::uint32_t> dial(std::string_view token) {
    std::string lower(token);
    for (auto& c : lower)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    for (auto p : presets)
        if (lower == p.name)
            return p.hz;
    token = lower;
    unsigned scale = 0;
    if (token.ends_with("hz")) {
        token.remove_suffix(2);
        if (token.ends_with("k"))
            scale = 3;
        if (token.ends_with("m"))
            scale = 6;
        if (token.ends_with("g"))
            scale = 9;
        if (scale)
            token.remove_suffix(1);
    }
    // Decimal arithmetic avoids rounding fractional Hz into supported dials.
    bool digit = false, point = false;
    std::uint32_t value = 0;
    for (char c : token) {
        if (c == '.' && !point) {
            point = true;
            continue;
        }
        if (c < '0' || c > '9')
            return {};
        digit = true;
        if (point && !scale) {
            if (c != '0')
                return {};
            continue;
        }
        if (point)
            --scale;
        value = value * 10 + unsigned(c - '0');
        if (value > maximum_wspr_dial_hz)
            return {};
    }
    if (!digit)
        return {};
    for (unsigned i = 0; i < scale; ++i) {
        value *= 10;
        if (value > maximum_wspr_dial_hz)
            return {};
    }
    if (value && value < minimum_wspr_dial_hz)
        return {};
    return value;
}
constexpr auto index(Period period) {
    return static_cast<unsigned>(period);
}
} // namespace
std::optional<DialList> DialList::parse(std::string_view text, Period owner) {
    if (text.size() > max_chars || text.find_first_of("\r\n") != text.npos)
        return {};
    DialList result;
    result.entered = text;
    constexpr std::string_view separators = " ,\t\n\r";
    while (true) {
        auto begin = text.find_first_not_of(separators);
        if (begin == text.npos)
            break;
        text.remove_prefix(begin);
        auto end = text.find_first_of(separators);
        auto value = dial(text.substr(0, end));
        if (!value || result.hz.size() == limit)
            return {};
        result.hz.push_back(*value);
        if (end == text.npos)
            break;
        text.remove_prefix(end);
    }
    if (result.hz.empty()) {
        if (text.find(',') != text.npos)
            return {};
        if (owner == Period::Basic) {
            result.entered = "0";
            result.hz.push_back(0);
        }
    }
    return result;
}
SolarSettings SolarSettings::migrate(const Config& c) {
    using D = hardware::GpsSettings::Daylight;
    SolarSettings result;
    auto policy = c.gps ? c.gps->daylight : D::Always;
    result.enabled = policy != D::Always || c.gray_line.enabled();
    result.day = policy != D::Night && policy != D::NightManual;
    result.night = policy != D::Day && policy != D::DayManual;
    result.ordinary_gps = c.gps && c.gps->daylight_uses_gps();
    result.windows = c.gray_line;
    auto import = [&](Period period, auto value) {
        if (value)
            result.lists[index(period)] = {std::to_string(*value), {*value}};
    };
    import(Period::Basic, c.wspr_dial_frequency_hz);
    import(Period::Morning, c.gray_line.morning.wspr_dial_frequency_hz);
    import(Period::Evening, c.gray_line.evening.wspr_dial_frequency_hz);
    result.windows.morning.wspr_dial_frequency_hz.reset();
    result.windows.evening.wspr_dial_frequency_hz.reset();
    return result;
}
std::optional<Period>
SolarSettings::select(const std::optional<time::gps::SolarPosition>& ordinary,
                      const std::optional<time::gps::SolarPosition>& gray, std::string_view* hold) const {
    if (hold)
        *hold = "waiting_for_location";
    if (!enabled)
        return Period::Basic;
    if (windows.enabled()) {
        if (!gray || !std::isfinite(gray->elevation_degrees))
            return {};
        const auto& window = gray->rising ? windows.morning : windows.evening;
        if (window.qualifies(gray->elevation_degrees))
            return gray->rising ? Period::Morning : Period::Evening;
    }
    if (!ordinary || !std::isfinite(ordinary->elevation_degrees))
        return {};
    if (ordinary->elevation_degrees >= -0.833) {
        if (day)
            return Period::Day;
        if (hold)
            *hold = "day_disabled";
    } else {
        if (night)
            return Period::Night;
        if (hold)
            *hold = "night_disabled";
    }
    return {};
}
void SolarRotation::applied(const SolarSettings& previous, const SolarSettings& next) {
    for (unsigned i = 0; i < next_.size(); ++i)
        if (previous.lists[i].hz != next.lists[i].hz)
            next_[i] = 0;
}
std::optional<DialChoice> SolarRotation::preview(const SolarSettings& s, Period period) const {
    if (s.lists[0].hz.empty())
        return {};
    auto owner = s.lists[index(period)].hz.empty() ? Period::Basic : period;
    const auto& list = s.lists[index(owner)].hz;
    auto i = next_[index(owner)];
    if (i >= list.size())
        return {};
    return DialChoice{period, owner, i, list[i]};
}
bool SolarRotation::consume(const SolarSettings& s, const DialChoice& choice, std::uint64_t start) {
    if (start <= last_start_ || preview(s, choice.period) != choice)
        return false;
    last_start_ = start;
    auto owner = index(choice.owner);
    next_[owner] = (choice.index + 1) % s.lists[owner].hz.size();
    return true;
}
} // namespace wsprrypico::standalone
