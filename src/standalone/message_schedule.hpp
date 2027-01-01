// SPDX-License-Identifier: MIT
#pragma once
#include "encoding/message_wire.hpp"
#include "time/sntp.hpp"

#include <charconv>
#include <limits>
namespace wsprrypico::standalone {
inline constexpr std::uint64_t message_preparation_ns = 2'000'000'000ULL;
struct MessageSchedule {
    bool enabled = false;
    unsigned start_minute = 0, start_second = 5;
    std::uint32_t repeat_minutes = 10;
    encoding::MorseMessage message;
    static constexpr std::uint64_t minute_ns = 60'000'000'000ULL;
    static constexpr std::uint32_t maximum_minutes = UINT64_MAX / minute_ns;
    std::uint64_t interval_ns() const { return repeat_minutes * minute_ns; }
};
inline std::optional<MessageSchedule> parse_message_schedule(execution::json::Value root) {
    using namespace execution::json;
    if (!fields(root, {"enabled", "start_minute", "start_second", "repeat_minutes", "message"}))
        return {};
    MessageSchedule s;
    const auto enabled = *root.get("enabled");
    const auto integer = [](Value value, auto& out) {
        const auto raw = std::string(value.raw);
        const auto result = std::from_chars(raw.data(), raw.data()+raw.size(),out);
        return result.ec == std::errc{} && result.ptr == raw.data()+raw.size() && std::to_string(out)==raw;
    };
    if ((enabled.raw != "true" && enabled.raw != "false") ||
        !integer(*root.get("start_minute"), s.start_minute) || s.start_minute > 59 ||
        !integer(*root.get("start_second"), s.start_second) || s.start_second > 59 ||
        !integer(*root.get("repeat_minutes"), s.repeat_minutes) || !s.repeat_minutes ||
        s.repeat_minutes > MessageSchedule::maximum_minutes)
        return {};
    s.enabled = enabled.boolean();
    auto message = encoding::decode_message(*root.get("message"), false);
    if (!message ||
        !std::all_of(
            message->text.begin(), message->text.end(),
            [](char c) {
                return std::string_view(
                           "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 /?.,-+=")
                           .find(c) != std::string_view::npos;
            }) ||
        (message->mode == "dfcw" && message->mark_frequency_nhz >= message->space_frequency_nhz))
        return {};
    auto measured = encoding::measure_message(*message);
    if (!measured.error.empty() || measured.calculated_duration_ns + message_preparation_ns >
                                       s.interval_ns())
        return {};
    s.message = std::move(*message);
    return s;
}
inline std::string serialize_message_schedule(const MessageSchedule& s) {
    return "{\"enabled\":" + std::string(s.enabled ? "true" : "false") +
           ",\"start_minute\":" + std::to_string(s.start_minute) +
           ",\"start_second\":" + std::to_string(s.start_second) +
           ",\"repeat_minutes\":" + std::to_string(s.repeat_minutes) +
           ",\"message\":" + encoding::serialize_message(s.message) + "}";
}
// Like next_non_wspr_schedule_time_for_test, with UTC as the station calendar.
// Earliest is inclusive for the ARM lead. Reference and last are exclusive.
inline std::optional<std::uint64_t> next_message_slot(const MessageSchedule& s,
                                                      std::uint64_t reference, std::uint64_t last,
                                                      std::uint64_t lead = 0) {
    constexpr auto hour = 60 * MessageSchedule::minute_ns;
    constexpr auto limit = time::sntp_max_utc_ns;
    if (reference < time::sntp_min_utc_ns || reference >= limit || last >= limit ||
        lead >= limit-reference || !s.repeat_minutes || s.repeat_minutes > MessageSchedule::maximum_minutes ||
        s.start_minute > 59 || s.start_second > 59)
        return {};
    auto candidate = reference - reference % hour +
        (s.start_minute * 60ULL + s.start_second) * 1'000'000'000ULL;
    const auto earliest = std::max(reference + std::max<std::uint64_t>(1, lead), last + 1);
    if (candidate < earliest) {
        const auto period = s.interval_ns();
        const auto count = 1 + (earliest - candidate - 1) / period;
        if (count > (limit - 1 - candidate) / period) return {};
        candidate += count * period;
    }
    if (candidate >= limit) return {};
    return candidate;
}
} // namespace wsprrypico::standalone
