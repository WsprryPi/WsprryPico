// SPDX-License-Identifier: MIT
#include "history/boot_journal.hpp"
#include "history_fixture_crypto.hpp"
#include "standalone/storage.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <string>

using namespace wsprrypico;

namespace wsprrypico::history {
struct SenderBoundaryFixture {
    static void last_sequence(Sender& sender) { sender.completion_sequence_ = UINT64_MAX - 1; }
};
} // namespace wsprrypico::history

namespace {
class Flash : public standalone::Flash {
  public:
    Flash() { data.fill(255); }
    bool read(std::size_t offset, std::span<std::uint8_t> bytes) override {
        std::copy_n(data.begin() + offset, bytes.size(), bytes.begin());
        return true;
    }
    bool erase(std::size_t offset) override {
        ++erases;
        if (abort_erase && erases == abort_erase) {
            std::fill_n(data.begin() + offset + erase_cut, 4096 - erase_cut, 255);
            return false;
        }
        std::fill_n(data.begin() + offset, 4096, 255);
        return true;
    }
    bool program(std::size_t offset, std::span<const std::uint8_t> bytes) override {
        for (std::size_t index = 0; index < std::min(bytes.size(), program_cut); ++index)
            data.at(offset + index) &= bytes[index];
        return program_cut == 256;
    }

    std::array<std::uint8_t, 8192> data{};
    std::size_t program_cut = 256;
    std::size_t erase_cut = 0;
    unsigned erases = 0, abort_erase = 0;
};

history::Id identity(unsigned value) {
    history::Id id{};
    id[0] = static_cast<std::uint8_t>(value);
    return id;
}
history::Enrollment enrollment() {
    history::Enrollment result;
    result.pi = identity(1);
    result.assignment = identity(2);
    result.epoch = 1;
    result.receiver = {192, 0, 2, 1};
    result.port = 514;
    result.key.fill(23);
    result.route.fill(24);
    return result;
}
void sender_contract() {
    history::Id pico{};
    history::BootRecord scope;
    scope.generation = 2;
    scope.enrollment.epoch = 1;
    assert(history::parse_hex(std::string(32, '1'), pico));
    assert(history::parse_hex(std::string(32, '2'), scope.enrollment.pi));
    assert(history::parse_hex(std::string(32, '3'), scope.enrollment.assignment));
    assert(history::parse_hex(std::string(32, '4'), scope.boot));
    assert(history::parse_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", scope.enrollment.key));
    history::Sender sender(pico, &testing::history_mac);
    sender.scope(&scope);
    history::Completion finite{};
    history::Id identity{};
    assert(history::parse_hex("eeeeeeeeeeeeeeee18ec8f61a792ca00", identity));
    finite.correction = {21000, 1000, execution::CorrectionBackend::Direct, execution::CorrectionSource::Pps};
    finite.occurrence = 21;
    finite.planned = 1795968001000000000ULL;
    finite.actual = 5000000000ULL;
    finite.terminal = 115592000000ULL;
    finite.payload = 0x116a5291b8efdULL;
    finite.type = 2;
    finite.dial = 144488000;
    finite.dbm = 60;
    std::copy_n("ABC/AB1CDE", 10, finite.call.begin());
    std::copy_n("RR99XX", 6, finite.grid.begin());
    finite.selector = 2;
    finite.frame_index = 1;
    finite.frame_count = 2;
    finite.mode = history::Mode::Wspr;

    const auto sent = +[](void* out, std::string_view data) { *static_cast<std::string*>(out) = data; };
    std::string packet;
    for (unsigned skip = 0; skip < 16; ++skip)
        sender.lost_capture();
    sender.complete(finite, identity);
    constexpr std::string_view completion = R"WIRE(["wsprry-history-udp/1","completion","11111111111111111111111111111111","22222222222222222222222222222222","33333333333333333333333333333333","44444444444444444444444444444444","0000000000000002","1","17",["wspr","0000000000000015","18ec8f61a792ca00","000000012a05f200","0000001ae9d1f200",2,1,2,"ABC/AB1CDE","RR99XX",60,"116a5291b8efd",144488000,null,2,"p1d8a818a88"],"799abea341fa342abdaa6ec137ff02a1efa29b3962ed8527997729420dfc22fc"])WIRE";
    constexpr std::string_view receipt = R"WIRE(["wsprry-history-udp/1","ack","11111111111111111111111111111111","22222222222222222222222222222222","33333333333333333333333333333333","44444444444444444444444444444444","0000000000000002","1","17",["completion","c3e69e5a3c5816b1b87805f4ab39c9d8d5ef3e652503da96721340ca5836d9f3"],"3bc5373178405bf7c0ac95e4af9d1b9c8495199e4dfc37aeb7dd4f8101c37067"])WIRE";
    assert(sender.count() == 1);
    assert(!sender.acknowledge(receipt));
    for (unsigned wait = 0; wait < 60; ++wait)
        sender.poll(wait * 1000, false, sent, &packet);
    assert(packet.empty() && sender.count() == 1);
    sender.poll(60000, true, sent, &packet);
    assert(packet.find("\"gap\"") != std::string::npos);
    sender.poll(61000, true, sent, &packet);
    assert(packet == completion);
    finite.correction = {-300, -300, execution::CorrectionBackend::Si5351, execution::CorrectionSource::Manual};
    packet.clear();
    sender.poll(62000, true, sent, &packet);
    // An unacknowledged gap can take this send opportunity.
    if (packet != completion) sender.poll(63000, true, sent, &packet);
    assert(packet == completion);
    auto invalid = std::string(receipt);
    invalid[invalid.size() - 3] ^= 1;
    assert(!sender.acknowledge(invalid));
    assert(sender.acknowledge(receipt) && sender.count() == 0);
    assert(!sender.acknowledge(receipt));

    for (unsigned n = 0; n < history::Sender::capacity + 1; ++n)
        sender.complete(finite, identity);
    assert(sender.count() == history::Sender::capacity);
    scope.generation++;
    sender.scope(&scope);
    assert(sender.count() == 0 && !sender.acknowledge(receipt));
    for (unsigned n = 1; n <= history::Sender::capacity; ++n) {
        finite.occurrence = n;
        sender.complete(finite, identity);
    }
    for (unsigned n = 1; n <= history::Sender::capacity; ++n) {
        packet.clear();
        sender.poll(n * 1000, true, sent, &packet);
        const auto identity = "\"" + std::to_string(n) + "\",[\"wspr\",";
        assert(packet.find(identity) != std::string::npos);
    }
    auto widest = finite;
    widest.occurrence = widest.terminal = UINT64_MAX;
    widest.actual = UINT64_MAX - 110592000000ULL;
    widest.type = 3;
    widest.frame_count = widest.frame_index = 1;
    std::copy_n("<ABC/AB1CDE>", 12, widest.call.begin());
    widest.payload = 0x2e152ab8ec103ULL;
    widest.selector = execution::i2c_frame_selector(255);
    widest.placement_present = 1;
    widest.placement = -1;
    widest.correction = {-19500, 500, execution::CorrectionBackend::Si5351, execution::CorrectionSource::Pps};
    scope.generation = UINT64_MAX;
    scope.enrollment.epoch = UINT32_MAX;
    sender.scope(&scope);
    history::SenderBoundaryFixture::last_sequence(sender);
    sender.complete(widest, identity);
    packet.clear();
    sender.poll(0, true, sent, &packet);
    assert(packet.size() == history::Sender::max_datagram && packet.find("P13a7418894") != packet.npos);

    scope.retiring = true;
    sender.scope(&scope);
    sender.complete(finite, identity);
    packet.clear();
    sender.poll(999000, true, sent, &packet);
    assert(sender.count() == 0 && packet.empty());
}
} // namespace

int main() {
    sender_contract();
    Flash flash;
    history::BootJournal journal(flash);
    assert(journal.load() && journal.state() == history::BootJournal::State::Blank);
    assert(journal.install(enrollment(), identity(1), identity(2), {}));
    assert(!journal.reserve(identity(1)));
    for (unsigned boot = 2; boot < 47; ++boot)
        assert(journal.reserve(identity(boot)));
    assert(journal.record()->generation == 46);
    auto rotated = enrollment();
    rotated.epoch = 2;
    rotated.key.fill(45);
    assert(journal.install(rotated, identity(46), identity(3), {}));
    assert(journal.record()->generation == 46 && journal.record()->enrollment == rotated);
    assert(!journal.install(enrollment(), identity(46), identity(2), {}));
    assert(journal.retire(identity(4), {}));
    assert(journal.state() == history::BootJournal::State::Blank);
    assert(journal.install(enrollment(), identity(1), identity(2), {}));

    for (std::size_t cut = 0; cut < 256; ++cut) {
        auto interrupted = flash;
        interrupted.program_cut = cut;
        history::BootJournal writer(interrupted);
        assert(writer.load());
        assert(!writer.reserve(identity(2)));
        assert(writer.state() == history::BootJournal::State::Held);
        history::BootJournal reader(interrupted);
        if (cut == 0)
            assert(reader.load() && reader.record()->generation == 1);
        else
            assert(!reader.load() && reader.state() == history::BootJournal::State::Held);
    }

    // Program the tombstone separately from the installed record, then interrupt
    // first the installed-sector erase and then the final tombstone erase.
    for (const unsigned erase_stage : {2, 3}) {
        for (const unsigned cut : {0, 1, 128, 256, 1024, 4096}) {
            auto interrupted = flash;
            interrupted.abort_erase = interrupted.erases + erase_stage;
            interrupted.erase_cut = cut;
            history::BootJournal writer(interrupted);
            assert(writer.load());
            assert(!writer.retire(identity(3), {}));
            history::BootJournal reader(interrupted);
            (void)reader.load();
            assert(reader.state() != history::BootJournal::State::Installed);
            assert(reader.erase_for_reset());
        }
    }
}
