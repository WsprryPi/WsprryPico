// SPDX-License-Identifier: MIT
#pragma once
#include "standalone/solar.hpp"

namespace wsprrypico::standalone {
// The first part of the sector remains available for existing independent
// configuration or draft fields. No list indices or future jobs are stored.
struct SolarRecord {
    static constexpr std::size_t maximum = 2047;
    static std::optional<std::string> encode(const SolarSettings&);
    static std::optional<SolarSettings> decode(std::string_view);
};
} // namespace wsprrypico::standalone
