// SPDX-License-Identifier: MIT
#pragma once

#include "history/boot_journal.hpp"
#include "rf/applied_correction.hpp"

#include <string_view>

namespace wsprrypico::execution { struct Job; }

namespace wsprrypico::history {

using Mac = bool (*)(const Digest&, std::string_view, std::string_view, Digest&);
enum class Mode : std::uint8_t { Wspr, Qrss, Fskcw, Dfcw };

struct Completion {
    // WSPR job identity is verified against planned before enqueue and is
    // recoverable from that slot. Only keyed modes need the explicit job ID.
    union { execution::AppliedCorrection correction{}; Id keyed_job; };
    std::uint64_t occurrence{}, planned{}, actual{}, terminal{};
    union { std::uint64_t payload; std::uint64_t duration; };
    std::int64_t placement{};
    std::uint32_t dial{};
    std::array<char,12> call{};
    std::array<char,6> grid{};
    Mode mode{};
    std::uint8_t type{}, frame_index{}, frame_count{}, dbm{}, placement_present{};
    std::uint16_t selector{};
};

class Sender {
  public:
    static constexpr std::size_t capacity = 128;
    static constexpr std::size_t max_datagram = 480;
    enum class Loss : std::uint8_t { Overflow, Capture, Evidence, Multiple, Exhausted };

    Sender(Id device, Mac mac) : device_(device), mac_(mac) {}
    void scope(const BootRecord* record);
    void capture(const execution::Job&, std::uint64_t occurrence, std::uint64_t planned,
                 std::optional<std::uint64_t> started, std::uint64_t terminal, std::uint16_t selector);
    void complete(const Completion&, const Id& job);
    void lost_capture();
    void unknown_coverage() { if (scope_) note_loss(Loss::Evidence, 0); }
    using Send = void (*)(void*, std::string_view);
    void poll(std::uint64_t monotonic_ms, bool route_ready, Send send, void* context);
    bool acknowledge(std::string_view datagram);
    std::size_t count() const { return count_; }

  private:
    friend struct SenderBoundaryFixture;
    struct Retry { std::uint64_t due = 0; std::uint8_t attempts = 0; };
    struct Pending {
        Completion completion{};
        std::uint64_t sequence = 0, due = 0;
        std::uint8_t attempts = 0;
    };
    static_assert(sizeof(Completion) == 96 && sizeof(Pending) == 120);
    static_assert(capacity * sizeof(Pending) == 15360);
    struct Gap { Loss reason; std::uint64_t first, last; };
    struct Packet {
        std::array<char, max_datagram> bytes{};
        std::size_t length = 0;
        bool append(std::string_view);
        std::string_view view() const { return {bytes.data(), length}; }
    };

    bool header(Packet&, std::string_view kind, std::uint64_t sequence);
    bool unsigned_record(Packet&, const Pending&);
    bool unsigned_record(Packet&, const Gap&, std::uint64_t);
    bool sign(Packet&, std::string_view direction);
    bool match_ack(std::string_view bytes, std::string_view type, std::uint64_t sequence, Packet&);
    void note_loss(Loss, std::uint64_t);
    std::uint64_t next_completion();
    void evict();

    Id device_;
    Mac mac_;
    std::optional<BootRecord> scope_;
    std::array<Pending, capacity> records_{};
    std::size_t count_ = 0;
    std::uint64_t completion_sequence_ = 0, gap_sequence_ = 0, next_send_ = 0;
    std::optional<Gap> gap_, accumulating_;
    Retry gap_retry_;
    unsigned chances_since_gap_ = 0;
    bool urgent_gap_ = false, exhausted_ = false;
};

bool parse_hex(std::string_view, std::span<std::uint8_t>);

} // namespace wsprrypico::history
