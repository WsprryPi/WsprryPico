// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace wsprrypico::execution {

enum class CorrectionBackend : std::uint8_t { Unknown, Direct, Si5351 };
enum class CorrectionSource : std::uint8_t { Unknown, Manual, Pps };

// Only an accepted RF plan supplies the backend and effective ppb.
// The policy that selected that input supplies its provenance and manual trim.
struct AppliedCorrection {
    std::int32_t effective_ppb{}, manual_ppb{};
    CorrectionBackend backend{};
    CorrectionSource source{};
    bool operator==(const AppliedCorrection&) const = default;
};

} // namespace wsprrypico::execution
