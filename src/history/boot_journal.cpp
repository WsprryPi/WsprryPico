// SPDX-License-Identifier: MIT
#include "history/boot_journal.hpp"

#include "standalone/storage.hpp"

#include <algorithm>
#include <limits>

namespace wsprrypico::history {
namespace {

constexpr std::array<std::uint8_t, 4> magic{'P', 'H', 'J', '1'};
constexpr std::size_t pages_per_sector = BootJournal::sector_size / BootJournal::page_size;

bool filled(std::span<const std::uint8_t> data, std::uint8_t value) {
    return std::all_of(data.begin(), data.end(), [value](auto byte) { return byte == value; });
}

std::uint64_t read_le(std::span<const std::uint8_t> bytes) {
    std::uint64_t value = 0;
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it)
        value = value << 8 | *it;
    return value;
}

void write_le(std::span<std::uint8_t> bytes, std::uint64_t value) {
    for (auto& byte : bytes) {
        byte = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

std::uint32_t crc32(std::span<const std::uint8_t> data) {
    std::uint32_t crc = 0xffffffffU;
    for (const auto byte : data) {
        crc ^= byte;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
    }
    return ~crc;
}

bool has_binding(const BootRecord& record) {
    const auto& e = record.enrollment;
    return record.revision && record.generation && e.epoch && !filled(record.boot, 0) &&
           !filled(e.pi, 0) && !filled(e.assignment, 0) && !filled(record.operation, 0);
}

bool valid(const BootRecord& record) {
    if (!has_binding(record))
        return false;
    const auto& e = record.enrollment;
    if (record.retiring)
        return !e.port && filled(e.receiver, 0) && filled(e.key, 0) && filled(e.route, 0);
    return e.port && e.receiver[0] && e.receiver[0] != 127 && e.receiver[0] < 224 &&
           !(e.receiver[0] == 169 && e.receiver[1] == 254) && !filled(e.key, 0);
}

bool successor(const BootRecord& previous, const BootRecord& next) {
    if (previous.retiring || previous.revision == UINT64_MAX ||
        next.revision != previous.revision + 1 || previous.enrollment.pi != next.enrollment.pi ||
        previous.enrollment.assignment != next.enrollment.assignment)
        return false;
    const auto& old = previous.enrollment;
    const auto& current = next.enrollment;
    const bool same_boot = previous.boot == next.boot && previous.generation == next.generation;
    const bool new_boot = previous.boot != next.boot && previous.generation != UINT64_MAX &&
                          next.generation == previous.generation + 1;
    if (next.retiring)
        return same_boot && old.epoch == current.epoch && previous.operation != next.operation;
    if (old.epoch == current.epoch)
        return new_boot && old == current && previous.operation == next.operation &&
               previous.request == next.request;
    return (same_boot || new_boot) && old.epoch != UINT32_MAX &&
           current.epoch == old.epoch + 1 && current.key != old.key &&
           previous.operation != next.operation;
}

} // namespace

BootJournal::Page BootJournal::encode(const BootRecord& record) {
    Page page{};
    auto bytes = std::span(page);
    const auto& e = record.enrollment;
    std::copy(magic.begin(), magic.end(), page.begin());
    page[4] = record.retiring ? 2 : 1;
    write_le(bytes.subspan<8, 8>(), record.revision);
    write_le(bytes.subspan<16, 8>(), record.generation);
    write_le(bytes.subspan<24, 4>(), e.epoch);
    std::copy(e.receiver.begin(), e.receiver.end(), page.begin() + 28);
    write_le(bytes.subspan<32, 2>(), e.port);
    std::copy(record.boot.begin(), record.boot.end(), page.begin() + 36);
    std::copy(e.pi.begin(), e.pi.end(), page.begin() + 52);
    std::copy(e.assignment.begin(), e.assignment.end(), page.begin() + 68);
    std::copy(record.operation.begin(), record.operation.end(), page.begin() + 84);
    std::copy(e.key.begin(), e.key.end(), page.begin() + 100);
    std::copy(e.route.begin(), e.route.end(), page.begin() + 132);
    std::copy(record.request.begin(), record.request.end(), page.begin() + 164);
    write_le(bytes.last<4>(), crc32(bytes.first<252>()));
    return page;
}

std::optional<BootRecord> BootJournal::decode(const Page& page) {
    const auto bytes = std::span(page);
    if (!std::equal(magic.begin(), magic.end(), page.begin()) || (page[4] != 1 && page[4] != 2) ||
        read_le(bytes.last<4>()) != crc32(bytes.first<252>()))
        return std::nullopt;

    BootRecord record;
    auto& e = record.enrollment;
    record.retiring = page[4] == 2;
    record.revision = read_le(bytes.subspan<8, 8>());
    record.generation = read_le(bytes.subspan<16, 8>());
    e.epoch = static_cast<std::uint32_t>(read_le(bytes.subspan<24, 4>()));
    std::copy_n(page.begin() + 28, e.receiver.size(), e.receiver.begin());
    e.port = static_cast<std::uint16_t>(read_le(bytes.subspan<32, 2>()));
    std::copy_n(page.begin() + 36, record.boot.size(), record.boot.begin());
    std::copy_n(page.begin() + 52, e.pi.size(), e.pi.begin());
    std::copy_n(page.begin() + 68, e.assignment.size(), e.assignment.begin());
    std::copy_n(page.begin() + 84, record.operation.size(), record.operation.begin());
    std::copy_n(page.begin() + 100, e.key.size(), e.key.begin());
    std::copy_n(page.begin() + 132, e.route.size(), e.route.begin());
    std::copy_n(page.begin() + 164, record.request.size(), record.request.begin());
    if (!valid(record) || encode(record) != page)
        return std::nullopt;
    return record;
}

bool BootJournal::scan_sector(std::size_t start, Sector& sector) {
    Page bytes{};
    for (std::size_t index = 0; index < pages_per_sector; ++index) {
        if (!flash_.read(start + index * page_size, bytes))
            return false;
        if (filled(bytes, 255))
            continue;
        const auto current = decode(bytes);
        if (sector.pages != index || !current ||
            (sector.last && (current->retiring || !successor(*sector.last, *current))) ||
            (current->retiring && index != 0))
            return false;
        if (!sector.first)
            sector.first = current;
        sector.last = current;
        ++sector.pages;
    }
    return true;
}

bool BootJournal::hold() {
    record_.reset();
    state_ = State::Held;
    return false;
}

bool BootJournal::load() {
    Sector first, second;
    if (!scan_sector(0, first) || !scan_sector(sector_size, second))
        return hold();

    active_ = 0;
    if (!first.last && !second.last) {
        record_.reset();
        pages_ = 0;
        state_ = State::Blank;
        return true;
    }
    if (second.last && (!first.last || first.last->revision < second.last->revision))
        active_ = sector_size;
    const auto& newest = active_ ? second : first;
    const auto& older = active_ ? first : second;
    if (older.last &&
        (!successor(*older.last, *newest.first) ||
         (newest.last->retiring ? newest.pages != 1 : older.pages != pages_per_sector)))
        return hold();

    record_ = newest.last;
    pages_ = newest.pages;
    state_ = record_->retiring ? State::Retiring : State::Installed;
    return true;
}

bool BootJournal::erase(std::size_t start) {
    Page page{};
    if (!flash_.erase(start))
        return false;
    for (std::size_t offset = 0; offset < sector_size; offset += page_size) {
        if (!flash_.read(start + offset, page) || !filled(page, 255))
            return false;
    }
    return true;
}

bool BootJournal::append(const BootRecord& record, bool separate_sector) {
    if (!valid(record) || (record_ && !successor(*record_, record)))
        return false;
    auto address = active_ + pages_ * page_size;
    if (separate_sector || pages_ == pages_per_sector) {
        address = sector_size - active_;
        if (!erase(address))
            return hold();
    }
    const auto bytes = encode(record);
    Page readback{};
    if (!flash_.program(address, bytes) || !flash_.read(address, readback) || readback != bytes ||
        !load() || record_ != record)
        return hold();
    return true;
}

bool BootJournal::install(const Enrollment& enrollment, const Id& boot, const Id& operation,
                          const Digest& request) {
    BootRecord next{false, 1, 1, boot, operation, enrollment, request};
    if (state_ == State::Blank)
        return enrollment.epoch == 1 && append(next);
    if (state_ != State::Installed || record_->revision == UINT64_MAX ||
        (boot != record_->boot && record_->generation == UINT64_MAX))
        return false;
    next.revision = record_->revision + 1;
    next.generation = record_->generation + (boot != record_->boot);
    return append(next);
}

bool BootJournal::reserve(const Id& boot) {
    if (state_ != State::Installed || boot == record_->boot || record_->revision == UINT64_MAX ||
        record_->generation == UINT64_MAX)
        return false;
    auto next = *record_;
    ++next.revision;
    ++next.generation;
    next.boot = boot;
    return append(next);
}

bool BootJournal::retire(const Id& operation, const Digest& request) {
    if (state_ != State::Installed || record_->revision == UINT64_MAX)
        return false;
    auto next = *record_;
    ++next.revision;
    next.retiring = true;
    next.operation = operation;
    next.request = request;
    next.enrollment.receiver = {};
    next.enrollment.port = 0;
    next.enrollment.key = {};
    next.enrollment.route = {};
    return append(next, true) && resume_retirement();
}

bool BootJournal::resume_retirement() {
    if (state_ != State::Retiring)
        return false;
    if (!erase(sector_size - active_) || !erase(active_))
        return hold();
    return load() && state_ == State::Blank;
}

bool BootJournal::erase_for_reset() {
    hold();
    return erase(0) && erase(sector_size) && load() && state_ == State::Blank;
}

} // namespace wsprrypico::history
