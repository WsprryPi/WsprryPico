// SPDX-License-Identifier: MIT
#include "history/sender.hpp"

#include "runtime/sha256.hpp"
#include "rf/job_service.hpp"
#include "rf/calibration.hpp"

#include <algorithm>
#include <charconv>

namespace wsprrypico::history {
namespace {
constexpr std::string_view version = "wsprry-history-udp/1";
constexpr char hex_chars[] = "0123456789abcdef";

template <typename Packet>
bool quoted_hex(Packet& packet, std::span<const std::uint8_t> data) {
    if (!packet.append("\""))
        return false;
    for (const auto byte : data) {
        const char hex[2] = {hex_chars[byte >> 4], hex_chars[byte & 15]};
        if (!packet.append({hex, 2}))
            return false;
    }
    return packet.append("\"");
}

template <typename Packet>
bool number(Packet& packet, std::uint64_t value) {
    char bytes[20];
    const auto converted = std::to_chars(bytes, bytes + sizeof(bytes), value);
    return converted.ec == std::errc{} && packet.append("\"") &&
           packet.append({bytes, static_cast<std::size_t>(converted.ptr - bytes)}) &&
           packet.append("\"");
}

template <typename Packet>
bool quoted(Packet& packet, std::string_view value) {
    return packet.append("\"") && packet.append(value) && packet.append("\"");
}

std::string_view token(std::string_view& input, std::string_view separator) {
    if (!input.starts_with("\""))
        return {};
    input.remove_prefix(1);
    const auto end = input.find(separator);
    if (end == std::string_view::npos)
        return {};
    const auto value = input.substr(0, end);
    input.remove_prefix(end + separator.size());
    return value;
}

bool valid_correction(const execution::AppliedCorrection& value) {
    using execution::CorrectionBackend;
    using execution::CorrectionSource;
    const auto in_range = [](std::int32_t ppb) {
        return ppb >= -rf::correction_limit_ppb && ppb <= rf::correction_limit_ppb;
    };
    if (value.backend == CorrectionBackend::Unknown)
        return value == execution::AppliedCorrection{};
    if (value.backend != CorrectionBackend::Direct && value.backend != CorrectionBackend::Si5351)
        return false;
    if (!in_range(value.effective_ppb)) return false;
    switch (value.source) {
    case CorrectionSource::Unknown: return value.manual_ppb == 0;
    case CorrectionSource::Manual: return value.manual_ppb == value.effective_ppb;
    case CorrectionSource::Pps: return in_range(value.manual_ppb);
    }
    return false;
}

template <typename Packet>
bool append_correction(Packet& packet, const execution::AppliedCorrection& value) {
    using execution::CorrectionBackend;
    using execution::CorrectionSource;
    if (value.backend == CorrectionBackend::Unknown)
        return quoted(packet, "u");
    const bool direct = value.backend == CorrectionBackend::Direct;
    char wire[11];
    switch (value.source) {
    case CorrectionSource::Manual: wire[0] = direct ? 'm' : 'M'; break;
    case CorrectionSource::Pps: wire[0] = direct ? 'p' : 'P'; break;
    case CorrectionSource::Unknown: wire[0] = direct ? 'e' : 'E'; break;
    }
    const auto word = [](char* out, std::int32_t ppb) {
        auto biased = static_cast<unsigned>(ppb + rf::correction_limit_ppb);
        for (unsigned i = 5; i; --i, biased >>= 4)
            out[i - 1] = hex_chars[biased & 15];
    };
    word(wire + 1, value.effective_ppb);
    if (value.source != CorrectionSource::Pps)
        return quoted(packet, {wire, 6});
    word(wire + 6, value.manual_ppb);
    return quoted(packet, {wire, sizeof(wire)});
}

bool equal_bytes(std::string_view first, std::string_view second) {
    if (first.size() != second.size())
        return false;
    unsigned difference = 0;
    for (std::size_t i = 0; i < first.size(); ++i)
        difference |= static_cast<unsigned char>(first[i] ^ second[i]);
    return difference == 0;
}

std::uint64_t due(std::uint64_t now, std::uint8_t& attempts) {
    const auto delay = 1000ULL << attempts;
    attempts = std::min<std::uint8_t>(5, attempts + 1);
    return now <= UINT64_MAX - delay ? now + delay : UINT64_MAX;
}
} // namespace

bool parse_hex(std::string_view text, std::span<std::uint8_t> bytes) {
    if (text.size() != bytes.size() * 2)
        return false;
    constexpr std::string_view digits(hex_chars);
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        const auto high = digits.find(text[index * 2]);
        const auto low = digits.find(text[index * 2 + 1]);
        if (high == digits.npos || low == digits.npos)
            return false;
        bytes[index] = static_cast<std::uint8_t>(high << 4 | low);
    }
    return true;
}

bool Sender::Packet::append(std::string_view text) {
    if (text.size() > bytes.size() - length)
        return false;
    std::copy(text.begin(), text.end(), bytes.begin() + length);
    length += text.size();
    return true;
}

void Sender::scope(const BootRecord* record) {
    if (record && !record->retiring && scope_ && scope_->boot == record->boot &&
        scope_->generation == record->generation && scope_->enrollment == record->enrollment)
        return;
    if (record && !record->retiring)
        scope_ = *record;
    else
        scope_.reset();
    for (auto& slot : records_)
        slot.sequence = 0;
    count_ = completion_sequence_ = gap_sequence_ = next_send_ = 0;
    gap_.reset();
    accumulating_.reset();
    gap_retry_ = {};
    chances_since_gap_ = 0;
    urgent_gap_ = exhausted_ = false;
}

void Sender::note_loss(Loss reason, std::uint64_t sequence) {
    urgent_gap_ = true;
    if (!accumulating_) {
        accumulating_ = Gap{reason, sequence, sequence};
        return;
    }
    auto& pending = *accumulating_;
    if (pending.reason != reason) {
        pending = {Loss::Multiple, 0, 0};
        return;
    }
    const auto first = std::min(sequence, pending.first);
    const auto last = std::max(sequence, pending.last);
    if (!sequence || !pending.first ||
        (sequence < pending.first && pending.first - sequence > 1) ||
        (sequence > pending.last && sequence - pending.last > 1)) {
        pending.first = pending.last = 0;
    } else {
        pending.first = first;
        pending.last = last;
    }
}

void Sender::evict() {
    if (completion_sequence_ <= capacity)
        return;
    auto& oldest = records_[(completion_sequence_ - 1) % capacity];
    if (oldest.sequence) {
        note_loss(Loss::Overflow, oldest.sequence);
        oldest.sequence = 0;
        --count_;
    }
}

std::uint64_t Sender::next_completion() {
    if (!scope_ || exhausted_)
        return 0;
    if (completion_sequence_ == UINT64_MAX) {
        exhausted_ = true;
        note_loss(Loss::Exhausted, 0);
        return 0;
    }
    ++completion_sequence_;
    evict();
    return completion_sequence_;
}

void Sender::capture(const execution::Job& job, std::uint64_t occurrence, std::uint64_t planned,
                     std::optional<std::uint64_t> started, std::uint64_t terminal, std::uint16_t selector) {
    Completion completion{};
    completion.occurrence = occurrence;
    completion.planned = planned;
    completion.actual = started.value_or(0);
    completion.terminal = terminal;
    completion.selector = selector;
    completion.duration = job.total_duration_ns;
    if (job.mode == "wspr") {
        if (!job.native_frame || job.total_duration_ns != 110592000000ULL) {
            lost_capture();
            return;
        }
        const auto& frame = *job.native_frame;
        const auto delta = frame.index == 2 ? 120000000000ULL : 0ULL;
        if (planned <= delta || frame.first_utc_ns != planned - delta) {
            lost_capture();
            return;
        }
        completion.correction = job.applied_correction;
        completion.mode = Mode::Wspr;
        completion.payload = frame.payload;
        completion.call = frame.call;
        completion.grid = frame.grid;
        completion.dbm = frame.power_dbm;
        completion.type = frame.type;
        completion.dial = frame.dial_hz;
        completion.frame_index = frame.index;
        completion.frame_count = frame.count;
    } else if (job.mode == "qrss") completion.mode = Mode::Qrss;
    else if (job.mode == "fskcw") completion.mode = Mode::Fskcw;
    else if (job.mode == "dfcw") completion.mode = Mode::Dfcw;
    else return;
    Id identity{};
    if (!parse_hex(job.job_id, identity)) {
        lost_capture();
        return;
    }
    complete(completion, identity);
}

void Sender::complete(const Completion& input, const Id& identity) {
    const auto sequence = next_completion();
    if (!sequence)
        return;
    if (!input.occurrence || !input.planned || !input.terminal ||
        input.actual > input.terminal || (input.mode != Mode::Wspr && !input.duration)) {
        note_loss(Loss::Evidence, sequence);
        return;
    }
    if (input.mode == Mode::Wspr) {
        Id job{};
        std::fill_n(job.begin(), 8, 0xee);
        for (unsigned i = 0; i < 8; ++i)
            job[15 - i] = static_cast<std::uint8_t>(input.planned >> (8 * i));
        if (!valid_correction(input.correction) || !execution::valid_frame_selector(input.selector) || job != identity || input.payload >> 50 || !input.frame_index ||
            input.frame_index > input.frame_count || input.frame_count > 2 ||
            input.type < 1 || input.type > 3 || !input.call[0] || !input.grid[0] || !input.dial) {
            note_loss(Loss::Evidence, sequence);
            return;
        }
    }
    auto& slot = records_[(sequence - 1) % capacity];
    slot = {input, sequence, 0, 0};
    if (input.mode != Mode::Wspr) slot.completion.keyed_job = identity;
    ++count_;
}

void Sender::lost_capture() {
    if (const auto sequence = next_completion())
        note_loss(Loss::Capture, sequence);
}

bool Sender::header(Packet& packet, std::string_view kind, std::uint64_t sequence) {
    std::array<std::uint8_t, 8> generation{};
    for (unsigned i = 0; i < generation.size(); ++i)
        generation[i] = static_cast<std::uint8_t>(scope_->generation >> ((7 - i) * 8));
    const auto& e = scope_->enrollment;
    return packet.append("[") && quoted(packet, version) && packet.append(",") &&
        quoted(packet, kind) && packet.append(",") && quoted_hex(packet, device_) &&
        packet.append(",") && quoted_hex(packet, e.pi) && packet.append(",") &&
        quoted_hex(packet, e.assignment) && packet.append(",") && quoted_hex(packet, scope_->boot) &&
        packet.append(",") && quoted_hex(packet, generation) && packet.append(",") &&
        number(packet, e.epoch) && packet.append(",") && number(packet, sequence) &&
        packet.append(",[");
}

bool Sender::unsigned_record(Packet& packet, const Pending& pending) {
    constexpr std::array modes{"wspr", "qrss", "fskcw", "dfcw"};
    const auto& c = pending.completion;
    if (c.mode == Mode::Wspr) {
        const auto hx = [&](std::uint64_t n, unsigned digits) {
            char text[16];
            for (unsigned i = digits; i; --i, n >>= 4) text[i-1] = hex_chars[n & 15];
            return !n && quoted(packet, {text, digits});
        };
        const auto dec = [&](unsigned n) {
            char text[10];
            const auto end = std::to_chars(text, text+sizeof(text), n);
            return end.ec == std::errc{} && packet.append({text, static_cast<std::size_t>(end.ptr-text)});
        };
        const auto field = [&](const auto& arr) {
            return quoted(packet, {arr.data(), static_cast<std::size_t>(std::find(arr.begin(),arr.end(),0)-arr.begin())});
        };
        return header(packet, "completion", pending.sequence) && quoted(packet,"wspr") &&
            packet.append(",") && hx(c.occurrence,16) && packet.append(",") && hx(c.planned,16) &&
            packet.append(",") && (c.actual ? hx(c.actual,16) : packet.append("null")) &&
            packet.append(",") && hx(c.terminal,16) && packet.append(",") && dec(c.type) &&
            packet.append(",") && dec(c.frame_index) && packet.append(",") && dec(c.frame_count) &&
            packet.append(",") && field(c.call) && packet.append(",") && field(c.grid) &&
            packet.append(",") && dec(c.dbm) && packet.append(",") && hx(c.payload,13) &&
            packet.append(",") && dec(c.dial) && packet.append(",") &&
            (c.placement_present ? hx(static_cast<std::uint64_t>(c.placement),16) : packet.append("null")) &&
            packet.append(",") && dec(c.selector) && packet.append(",") && append_correction(packet, c.correction) && packet.append("]]");
    }
    if (!header(packet, "completion", pending.sequence) || !quoted_hex(packet, c.keyed_job) ||
        !packet.append(",") || !number(packet, c.occurrence) || !packet.append(",") ||
        !quoted(packet, modes[static_cast<unsigned>(c.mode)]) || !packet.append(",") ||
        !number(packet, c.planned) || !packet.append(",") ||
        !(c.actual ? number(packet, c.actual) : packet.append("null")) || !packet.append(",") ||
        !number(packet, c.terminal) || !packet.append(",") || !number(packet, c.duration) ||
        !packet.append(","))
        return false;
    return packet.append("null]]");
}

bool Sender::unsigned_record(Packet& packet, const Gap& gap, std::uint64_t sequence) {
    constexpr std::array reasons{"overflow", "capture_loss", "evidence_unavailable", "multiple_losses",
                                 "sequence_exhausted"};
    return header(packet, "gap", sequence) && quoted(packet, reasons[static_cast<unsigned>(gap.reason)]) &&
           packet.append(",") &&
           (gap.first ? number(packet, gap.first) && packet.append(",") && number(packet, gap.last)
                      : packet.append("null,null")) && packet.append("]]");
}

bool Sender::sign(Packet& packet, std::string_view direction) {
    Digest tag{};
    if (!mac_(scope_->enrollment.key, direction, packet.view(), tag))
        return false;
    --packet.length;
    return packet.append(",") && quoted_hex(packet, tag) && packet.append("]");
}

void Sender::poll(std::uint64_t now, bool route_ready, Send send, void* context) {
    if (!scope_ || !route_ready || now < next_send_)
        return;
    if (!gap_ && accumulating_ && gap_sequence_ < UINT64_MAX) {
        ++gap_sequence_;
        if (gap_sequence_ == UINT64_MAX) {
            exhausted_ = true;
            gap_ = Gap{Loss::Exhausted, 0, 0};
        } else {
            gap_ = accumulating_;
        }
        accumulating_.reset();
        gap_retry_ = {};
    }
    Pending* ready = nullptr;
    for (auto& item : records_)
        if (item.sequence && item.due <= now && (!ready || item.due < ready->due ||
            (item.due == ready->due && item.sequence < ready->sequence)))
            ready = &item;
    const bool gap_ready = gap_ && gap_retry_.due <= now;
    if (!ready && !gap_ready)
        return;

    Packet packet;
    bool encoded;
    if (gap_ready && (urgent_gap_ || !ready || chances_since_gap_ >= 3)) {
        gap_retry_.due = due(now, gap_retry_.attempts);
        chances_since_gap_ = 0;
        urgent_gap_ = false;
        encoded = unsigned_record(packet, *gap_, gap_sequence_);
    } else {
        ready->due = due(now, ready->attempts);
        chances_since_gap_ = std::min(3U, chances_since_gap_ + 1);
        encoded = unsigned_record(packet, *ready);
    }
    next_send_ = now <= UINT64_MAX - 1000 ? now + 1000 : UINT64_MAX;
    if (encoded && sign(packet, "wsprry-history-udp/1 pico-to-pi"))
        send(context, packet.view());
}

bool Sender::match_ack(std::string_view bytes, std::string_view type, std::uint64_t sequence,
                       Packet& original) {
    const auto digest = execution::sha256(std::span(
        reinterpret_cast<const std::uint8_t*>(original.bytes.data()), original.length));
    Packet expected;
    return header(expected, "ack", sequence) && quoted(expected, type) && expected.append(",") &&
           quoted_hex(expected, digest) && expected.append("]]") &&
           sign(expected, "wsprry-history-udp/1 pi-to-pico") && equal_bytes(bytes, expected.view());
}

bool Sender::acknowledge(std::string_view data) {
    constexpr std::string_view ack_prefix = "[\"wsprry-history-udp/1\",\"ack\",";
    if (!scope_ || data.size() > max_datagram || !data.starts_with(ack_prefix))
        return false;
    auto input = data.substr(ack_prefix.size());
    for (std::size_t index = 0; index < 6; ++index)
        if (token(input, "\",").empty())
            return false;
    const auto raw_sequence = token(input, "\",");
    if (raw_sequence.empty())
        return false;
    std::uint64_t sequence = 0;
    const auto end = raw_sequence.data() + raw_sequence.size();
    const auto parsed = std::from_chars(raw_sequence.data(), end, sequence);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !sequence || !input.starts_with("["))
        return false;
    input.remove_prefix(1);
    const auto type = token(input, "\",");
    Packet original;
    if (type == "gap" && gap_ && sequence == gap_sequence_ && gap_retry_.attempts &&
        unsigned_record(original, *gap_, sequence) && match_ack(data, type, sequence, original)) {
        gap_.reset();
        return true;
    }
    const auto index = (sequence - 1) % capacity;
    auto& pending = records_[index];
    if (type != "completion" || pending.sequence != sequence || !pending.attempts ||
        !unsigned_record(original, pending) || !match_ack(data, type, sequence, original))
        return false;
    pending.sequence = 0;
    --count_;
    return true;
}

} // namespace wsprrypico::history
