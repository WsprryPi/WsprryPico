// SPDX-License-Identifier: MIT
#pragma once
#include "standalone/pico/flash_layout.hpp"
#include <span>
#include <string_view>
#include <cstdint>

namespace wsprrypico::standalone {
class Flash;
// Serialized by the core-0 settings owner. Data records never grant permission.
class SignalJournal {
  public:
    using Region = flash_layout::SignalRegion;
    enum class Mode : std::uint8_t { Wspr, Qrss, Fskcw, Dfcw };
    struct Selection {
        Mode mode = Mode::Wspr, last_cw = Mode::Qrss;
        std::uint8_t applied = 0;
        bool enabled = false;
        bool operator==(const Selection&) const = default;
    };
    using Records = std::array<std::string_view, 6>;
    explicit SignalJournal(Flash& flash) : flash_(flash) {}
    bool load();
    bool purge_hardware_history();
    std::size_t length(Region region) const {
        const auto i = static_cast<unsigned>(region);
        return revision_ && i < refs_.size() ? refs_[i].length : 0;
    }
    // Only the migration owner may call this after proving prior authority absent.
    bool initialize(const Records&);
    bool commit(std::uint64_t expected, Selection, const Records&);
    bool policy_refused() const { return policy_refused_; }
    bool read(Region, std::span<std::uint8_t>, std::size_t& length);
    std::uint64_t revision() const {
        return revision_;
    }
    Selection selection() const {
        return selection_;
    }

  private:
    using Page = std::array<std::uint8_t, 256>;
    struct Ref {
        std::uint64_t generation = 0;
        std::uint32_t crc = 0;
        std::uint16_t length = 0;
        bool second = false;
    };
    bool publish(Selection, const Records&, bool inspect_initial = false);
    bool verify(unsigned index, std::span<std::uint8_t> out, const std::string_view* compare,
                bool& equal);
    bool write_page(std::size_t offset, const Page&);
    Flash& flash_;
    bool policy_refused_ = false;
    std::uint64_t revision_ = 0;
    Selection selection_{};
    std::array<Ref, 6> refs_{};
};
} // namespace wsprrypico::standalone
