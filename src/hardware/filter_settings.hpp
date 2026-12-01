// SPDX-License-Identifier: MIT
#pragma once
#include "hardware/pins.hpp"

#include <array>
#include <cstdint>

namespace wsprrypico::hardware {
struct FilterOutput {
    unsigned id = 0, gp = 0;
    std::string name;
    bool active_high = true;
    bool operator==(const FilterOutput&) const = default;
};
struct FilterRange {
    std::string name;
    unsigned selector = 0, low_hz = 0, high_hz = 0;
    bool operator==(const FilterRange&) const = default;
};
enum class ExpanderVariant { Pcf8574, Pcf8574A };
enum class FilterMode { Simple, Binary };

struct ExpanderRange {
    std::string name;
    std::uint32_t low_hz{}, high_hz{};
    std::optional<std::uint8_t> channel, binary;
    bool operator==(const ExpanderRange&) const = default;
    std::optional<std::uint8_t> pattern(FilterMode mode) const {
        if (mode == FilterMode::Binary)
            return binary;
        if (mode != FilterMode::Simple || !channel || *channel < 1 || *channel > 8)
            return {};
        return static_cast<std::uint8_t>(1U << (*channel - 1));
    }
};
struct ExpanderSettings {
    static constexpr unsigned maximum_ranges = 16;
    unsigned pair{};
    ExpanderVariant variant = ExpanderVariant::Pcf8574;
    FilterMode mode = FilterMode::Simple;
    std::uint8_t address{}, inversion_mask{};
    std::optional<std::uint8_t> idle, intermediate;
    std::vector<std::string> labels;
    std::vector<ExpanderRange> ranges;
    bool operator==(const ExpanderSettings&) const = default;
    std::uint8_t physical(std::uint8_t logical) const {
        return logical ^ inversion_mask;
    }
};
// Five outputs match a small direct-GPIO bank. Ten mappings allow shared paths
// without allocating a pin twice. All execution walks have fixed bounds.
struct FilterSettings {
    static constexpr unsigned maximum_outputs = 5, maximum_ranges = 10;
    static constexpr unsigned default_delay_ms = 20, maximum_delay_ms = 250;
    static constexpr std::size_t maximum_bytes = 1536;
    static constexpr std::size_t maximum_document_bytes = 2816;
    bool required = false;
    unsigned release_ms = default_delay_ms, settle_ms = default_delay_ms, output_count = 0, range_count = 0;
    std::array<FilterOutput, maximum_outputs> outputs{};
    std::array<FilterRange, maximum_ranges> ranges{};
    std::optional<ExpanderSettings> i2c;
    bool operator==(const FilterSettings&) const = default;
    std::uint64_t preparation_ns() const {
        return required ? std::uint64_t(release_ms + settle_ms + (i2c ? 11 : 0)) * 1'000'000 : 0;
    }
};
// Returns the pin plan with independent selector pins reserved. An exact shared
// RF/selector bus remains owned once. Validate the controller and settings first.
PinPlan with_filter_pins(const PinPlan&, const FilterSettings&);
std::string validate_filters(const FilterSettings&, const PinPlan&);
std::optional<FilterSettings> parse_filters(std::string_view);
std::string serialize_filters(const FilterSettings&);
std::string selector_document(const FilterSettings&);
std::optional<FilterSettings> parse_selector_document(std::string_view);
std::string filter_capabilities();
} // namespace wsprrypico::hardware
