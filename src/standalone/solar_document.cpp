// SPDX-License-Identifier: MIT
#include "standalone/solar_document.hpp"
namespace wsprrypico::standalone {
namespace {
constexpr std::string_view names[] = {"basic", "day", "night", "morning", "evening"};
}
std::string solar_document(const SolarSettings& s) {
    auto flag = [](bool v) { return v ? "true" : "false"; };
    std::string out = "{\"enabled\":";
    out += flag(s.enabled);
    out += ",\"day\":";
    out += flag(s.day);
    out += ",\"night\":";
    out += flag(s.night);
    out += ",\"ordinary_gps\":";
    out += flag(s.ordinary_gps);
    auto frequency = [](const auto& hz) {
        return hz ? execution::json::quote(std::to_string(*hz)) : std::string("null");
    };
    out += ",\"day_message_nhz\":" + frequency(s.day_message_nhz);
    out += ",\"night_message_nhz\":" + frequency(s.night_message_nhz);
    out += ",\"windows\":" + serialize_gray_line(s.windows) + ",\"lists\":{";
    for (unsigned i = 0; i < s.lists.size(); ++i) {
        if (i)
            out += ',';
        out += execution::json::quote(names[i]) + ":";
        out += !i && s.lists[i].hz.empty() ? "null" : execution::json::quote(s.lists[i].entered);
    }
    return out + "}}";
}
std::optional<SolarSettings> parse_solar_document(execution::json::Value v) {
    using namespace execution::json;
    if (!fields(v, {"enabled", "day", "night", "ordinary_gps", "windows", "lists",
                    "day_message_nhz", "night_message_nhz"}))
        return {};
    for (auto key : {"enabled", "day", "night", "ordinary_gps"})
        if (v.get(key)->raw != "true" && v.get(key)->raw != "false")
            return {};
    auto windows = parse_gray_line(*v.get("windows"));
    if (!windows || windows->morning.wspr_dial_frequency_hz ||
        windows->evening.wspr_dial_frequency_hz)
        return {};
    auto lists = *v.get("lists");
    if (!fields(lists, {"basic", "day", "night", "morning", "evening"}))
        return {};
    SolarSettings s;
    for (auto name : {"day_message_nhz", "night_message_nhz"}) {
        const auto value = *v.get(name);
        if (value.raw == "null") continue;
        std::uint64_t hz = 0;
        if (!decimal(value, hz, true) || !hz) return {};
        (std::string_view(name) == "day_message_nhz" ? s.day_message_nhz : s.night_message_nhz) = hz;
    }
    s.windows = *windows;
    s.enabled = v.get("enabled")->boolean();
    s.day = v.get("day")->boolean();
    s.night = v.get("night")->boolean();
    s.ordinary_gps = v.get("ordinary_gps")->boolean();
    for (unsigned i = 0; i < s.lists.size(); ++i) {
        auto item = *lists.get(names[i]);
        if (item.type() != '"')
            return {};
        auto text = item.string();
        auto list = DialList::parse(text, static_cast<Period>(i));
        if (!list)
            return {};
        s.lists[i] = std::move(*list);
    }
    return s;
}
} // namespace wsprrypico::standalone
