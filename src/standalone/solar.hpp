// SPDX-License-Identifier: MIT
#pragma once
#include "standalone/config.hpp"
#include "time/gps_calibration.hpp"

namespace wsprrypico::standalone {
enum class Period : std::uint8_t { Basic, Day, Night, Morning, Evening };
struct DialList {
    static constexpr unsigned limit = 32;
    static constexpr std::size_t max_chars = 512;
    std::string entered;
    std::vector<std::uint32_t> hz;
    // Only an intentional Basic edit turns a blank into a skip. An absent
    // legacy dial is represented by an empty, unconfigured DialList.
    static std::optional<DialList> parse(std::string_view text, Period owner);
};
struct SolarSettings {
    bool enabled = false, day = true, night = true, ordinary_gps = false;
    GrayLine windows;
    std::optional<std::uint64_t> day_message_nhz, night_message_nhz;
    std::array<DialList, 5> lists;
    static SolarSettings migrate(const Config&);
    std::optional<Period> select(const std::optional<time::gps::SolarPosition>& ordinary,
                                 const std::optional<time::gps::SolarPosition>& gray,
                                 std::string_view* hold = nullptr) const;
};
struct DialChoice {
    Period period, owner;
    unsigned index;
    std::uint32_t hz;
    bool operator==(const DialChoice&) const = default;
};
// Owned by the running scheduler. Never serialize indices with settings.
class SolarRotation {
  public:
    void applied(const SolarSettings& previous, const SolarSettings& next);
    std::optional<DialChoice> preview(const SolarSettings&, Period) const;
    bool consume(const SolarSettings&, const DialChoice&, std::uint64_t start_ns);

  private:
    std::array<unsigned, 5> next_{};
    std::uint64_t last_start_ = 0;
};
} // namespace wsprrypico::standalone
