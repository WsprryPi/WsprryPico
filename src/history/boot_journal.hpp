// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace wsprrypico::standalone {
class Flash;
}

namespace wsprrypico::history {

using Id = std::array<std::uint8_t, 16>;
using Digest = std::array<std::uint8_t, 32>;

struct Enrollment {
    Id pi{};
    Id assignment{};
    std::uint32_t epoch = 0;
    std::array<std::uint8_t, 4> receiver{};
    std::uint16_t port = 0;
    Digest key{};
    Digest route{};
    bool operator==(const Enrollment&) const = default;
};

struct BootRecord {
    bool retiring = false;
    std::uint64_t revision = 0;
    std::uint64_t generation = 0;
    Id boot{};
    Id operation{};
    Enrollment enrollment{};
    Digest request{};
    bool operator==(const BootRecord&) const = default;
};

class BootJournal {
  public:
    static constexpr std::size_t page_size = 256;
    static constexpr std::size_t sector_size = 4096;
    enum class State { Blank, Installed, Retiring, Held };

    explicit BootJournal(standalone::Flash& flash) : flash_(flash) {}
    bool load();
    State state() const { return state_; }
    const std::optional<BootRecord>& record() const { return record_; }

    bool install(const Enrollment& enrollment, const Id& boot, const Id& operation,
                 const Digest& request);
    bool reserve(const Id& boot);
    bool retire(const Id& operation, const Digest& request);
    bool resume_retirement();
    // Only call with an independent durable reset intent, held across both erases.
    bool erase_for_reset();

  private:
    using Page = std::array<std::uint8_t, page_size>;
    struct Sector {
        std::optional<BootRecord> first;
        std::optional<BootRecord> last;
        std::size_t pages = 0;
    };

    bool scan_sector(std::size_t start, Sector&);
    bool append(const BootRecord&, bool separate_sector = false);
    bool erase(std::size_t sector);
    bool hold();
    static Page encode(const BootRecord&);
    static std::optional<BootRecord> decode(const Page&);

    standalone::Flash& flash_;
    std::optional<BootRecord> record_;
    std::size_t active_ = 0;
    std::size_t pages_ = 0;
    State state_ = State::Held;
};

} // namespace wsprrypico::history
