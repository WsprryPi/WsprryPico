// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <optional>

namespace wsprrypico::rf {
// Core 0 owns deadlines. Only the RF owner can acknowledge physical shutdown.
// The mailbox never requests output enable. Zero means no reference hold.
class FeedbackHandoff {
  public:
    struct Bounds {
        std::uint64_t check, arm, guard, finish, shutdown;
    };
    struct Target {
        std::uint64_t slot, revision, model, raw_start, lead;
        bool consecutive = false;
    };
    enum class Action { Proceed, Wait, Refuse };
    struct Progress {
        std::uint64_t final_edge = 0;
        bool sealed = false, labelled = false;
    };
    void qualify(Bounds bounds) {
        bounds_ = bounds;
    }
    bool qualified() const {
        return bounds_.has_value();
    }
    Action poll(Target target, std::uint64_t now, Progress progress) {
        return poll(target, now, progress.final_edge, progress.sealed, progress.labelled);
    }
    bool acknowledged() const {
        return active_ && request_.load() == token_ && ack_.load() == token_;
    }
    void cancel() {
        request_.store(0);
        active_ = false;
    }
    // next_end is the predicted final PPS, including any phase uncertainty.
    Action poll(Target target, std::uint64_t now, std::uint64_t next_end, bool sealed,
                bool labelled) {
        constexpr std::uint64_t second = 1'000'000'000;
        if (!bounds_ || !target.slot || !target.revision || !target.model ||
            target.raw_start <= now || target.raw_start - now > 11 * second) {
            cancel();
            return Action::Proceed;
        }
        const auto b = *bounds_;
        if (!b.check || !b.arm || !b.guard || !b.shutdown || b.shutdown > b.finish ||
            std::max({b.check, b.arm, b.guard, b.finish, target.lead}) > 10 * second) {
            cancel();
            return Action::Proceed;
        }
        const auto reserve = std::max(
            {5 * second / 2, 2 * second + b.check + b.guard, b.arm + target.lead + b.guard});
        const auto remaining = target.raw_start - now;
        // A new PPS can refine the same UTC slot. Accept only projections within
        // the original guard and never move the monotonic deadline later.
        const bool remapped = target.consecutive && active_ &&
            std::max(original_start_, target.raw_start) - std::min(original_start_, target.raw_start) <= b.guard;
        if (active_ &&
            (slot_ != target.slot || revision_ != target.revision ||
             (model_ != target.model && !remapped) || (target.consecutive && !remapped))) {
            cancel();
            return Action::Proceed;
        }
        if (!active_) {
            if (target.slot <= slot_ || token_ == UINT32_MAX)
                return Action::Proceed;
            slot_ = target.slot;
            original_start_ = target.raw_start;
            // The worker may not yet have restarted feedback at frame cleanup.
            // Six integer PPS edges T-9 through T-4 are needed for five seconds.
            if (target.consecutive) {
                if (remaining <= 9 * second + b.guard)
                    return Action::Proceed;
                next_end = target.raw_start - 4 * second + b.guard;
            }
            if (!next_end || next_end < now || next_end > target.raw_start ||
                target.raw_start - next_end < reserve + b.finish)
                return Action::Proceed;
            revision_ = target.revision;
            model_ = target.model;
            deadline_ = target.raw_start - reserve;
            ++token_;
            active_ = true;
        }
        if (failed_.load() == token_)
            return Action::Refuse;
        if (remaining < reserve) {
            if (request_.load() && ack_.load() != token_)
                return Action::Refuse;
            return Action::Proceed;
        }
        deadline_ = std::min(deadline_, target.raw_start - reserve);
        if (now > deadline_)
            return request_.load() && ack_.load() != token_ ? Action::Refuse : Action::Proceed;
        if (!request_.load() && ((sealed && (!target.consecutive || labelled)) ||
                                 deadline_ - now <= b.shutdown))
            request_.store(token_);
        if (failed_.load() == token_)
            return Action::Refuse;
        if (ack_.load() == token_ && (labelled || now == deadline_))
            return Action::Proceed;
        if (now == deadline_)
            return Action::Refuse;
        return Action::Wait;
    }
    template <class Pause> bool hold(Pause pause) {
        const auto id = request_.load();
        if (!id)
            return false;
        if (ack_.load() != id && failed_.load() != id) {
            const bool ok = pause();
            if (request_.load() == id)
                (ok ? ack_ : failed_).store(id);
        }
        return true;
    }

  private:
    std::optional<Bounds> bounds_;
    std::uint64_t original_start_ = 0, slot_ = 0, revision_ = 0, model_ = 0, deadline_ = 0;
    std::uint32_t token_ = 0;
    std::atomic<std::uint32_t> request_{0}, ack_{0}, failed_{0};
    bool active_ = false;
};
} // namespace wsprrypico::rf
