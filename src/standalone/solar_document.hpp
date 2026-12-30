// SPDX-License-Identifier: MIT
#pragma once
#include "standalone/solar.hpp"
namespace wsprrypico::standalone {
std::string solar_document(const SolarSettings&);
std::optional<SolarSettings> parse_solar_document(execution::json::Value);
} // namespace wsprrypico::standalone
