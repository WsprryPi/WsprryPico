// SPDX-License-Identifier: MIT
#include "rf/pico/clk2_observer.hpp"

int main() {
    using namespace wsprrypico;
    using time::gps::second;
    rf::Clk2Observer observer;
    auto poll = [&](unsigned epoch, std::uint64_t now, bool ack = false) {
        us = now / 1000;
        observer.poll(epoch, 3, now, ack);
    };
    poll(1, second);
    device.available = true;
    poll(1, second + 1);
    assert(device.claims == 1);
    poll(1, 2 * second);
    assert(device.claimed);
    poll(1, 5 * second); // No PPS.
    assert(!device.claimed);
    poll(1, 6 * second);
    assert(device.claimed);
    device.ready = true;
    poll(1, 7 * second); // Uncertain edge after long poll gap.
    assert(!device.claimed);
    poll(1, 8 * second);
    assert(device.claimed);
    auto edge = [&](unsigned n) {
        auto now = n * second;
        poll(1, now - 1000);
        device.ready = true;
        device.down = 0u - n * 10'000'000u;
        poll(1, now);
        observer.observe({now, now, 1000, n, now}, 1, 10'000'000, 1000, false);
    };
    for (unsigned n = 9; n < 14; ++n)
        edge(n);
    device.fdebug = 1;
    poll(1, 13 * second + 1000);
    device.fdebug = 0;
    for (unsigned n = 14; n < 19; ++n)
        edge(n);
    assert(!observer.estimates.evaluate(19 * second, 60 * second, true, {}).best);
    edge(19);
    auto result = observer.estimates.evaluate(19 * second, 60 * second, true, {});
    assert(result.best && result.best->span_ns == 5 * second);
    poll(0, 20 * second, true);
    poll(0, 21 * second, true);
    assert(!device.claimed && observer.progress(21 * second).sealed);
    poll(0, 22 * second);
    assert(!device.claimed && !observer.progress(22 * second).sealed);
    poll(2, 22 * second + 1);
    assert(device.claimed);
}
