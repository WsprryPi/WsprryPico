// SPDX-License-Identifier: MIT
#include "rf/feedback_handoff.hpp"
#include "rf/si5351_plan.hpp"
#include "time/rolling_calibration.hpp"

#include <cassert>
using namespace wsprrypico;
using namespace time::gps;
int main() {
    using H = rf::FeedbackHandoff;
    H handoff;
    auto t = H::Target{1, 1, 1, 120 * second, second};
    auto now = 110 * second + 592'000'000;
    assert(handoff.poll(t, now, 116 * second, false, false) == H::Action::Proceed);
    handoff.qualify({100'000'000, 200'000'000, 100'000'000, 1'500'000'000, 10'000'000});
    assert(handoff.poll(t, now, 116 * second, false, false) == H::Action::Wait);
    assert(handoff.poll(t, 116 * second, 116 * second, true, false) == H::Action::Wait);
    assert(handoff.hold([] { return true; }));
    assert(handoff.poll(t, 117 * second, 116 * second, true, true) == H::Action::Proceed);
    handoff.cancel();
    assert(!handoff.hold([] { return false; }));
    assert(handoff.poll(t, now, 116 * second, false, false) == H::Action::Proceed);
    ++t.slot;
    assert(handoff.poll(t, now, 116 * second + 1, false, false) == H::Action::Proceed);
    ++t.slot;
    assert(handoff.poll(t, now, 116 * second, false, false) == H::Action::Wait);
    assert(handoff.poll(t, 116 * second, 116 * second, true, false) == H::Action::Wait);
    assert(handoff.hold([] { return false; }));
    assert(handoff.poll(t, 117 * second, 116 * second, true, true) == H::Action::Refuse);
    handoff.cancel();
    ++t.slot;
    assert(handoff.poll(t, now, 116 * second, false, false) == H::Action::Wait);
    ++t.model;
    assert(handoff.poll(t, now, 116 * second, false, false) == H::Action::Proceed);
    assert(!handoff.hold([] { return true; }));
    for (const auto gap_ms : {0, 4999, 5000, 9408, 10000, 30000, 60000, 129408}) {
        H gate;
        gate.qualify({100'000'000, 200'000'000, 100'000'000, 1'500'000'000, 10'000'000});
        const auto start = 200 * second;
        const auto decision = start - std::min(10 * second, std::uint64_t(gap_ms) * 1'000'000);
        const auto end = decision + 5 * second + 408'000'000;
        const auto status = gate.poll({1, 1, 1, start, second}, decision, end, false, false);
        assert((status == H::Action::Wait) == (gap_ms >= 9408));
        if (status == H::Action::Wait) {
            assert(gate.poll({1, 1, 1, start, second}, start - 2'510'000'000, end, false, false) ==
                   H::Action::Wait);
            assert(gate.hold([] { return true; }));
            assert(gate.poll({1, 1, 1, start, second}, start - 2'500'000'000, end, false, false) ==
                   H::Action::Proceed);
        }
    }
    // RF cleanup may complete before the worker publishes its new epoch.
    for (int scenario = 0; scenario < 5; ++scenario) {
        H gap;
        gap.qualify({100'000'000, 200'000'000, 100'000'000, 1'400'000'000, 50'000'000});
        H::Target next{120 * second, 1, 1, 120 * second, second, true};
        if (scenario == 1) {
            assert(gap.poll(next, 111 * second, {}) == H::Action::Proceed);
            continue;
        }
        assert(gap.poll(next, now, {}) == H::Action::Wait);
        ++next.model;
        next.raw_start += scenario == 2 ? 200'000'000 : 1000;
        if (scenario == 2) {
            assert(gap.poll(next, 112 * second, {}) == H::Action::Proceed);
            continue;
        }
        assert(gap.poll(next, 116 * second, {116 * second, true, false}) == H::Action::Wait);
        assert(!gap.hold([] { return false; }));
        const bool ready = scenario == 0;
        const auto request = ready ? 117 * second : 117 * second + 450'000'000;
        assert(gap.poll(next, request, {116 * second, ready, ready}) == H::Action::Wait);
        assert(gap.hold([&] { return scenario != 4; }));
        assert(gap.poll(next, 117 * second + 500'000'000, {116 * second, ready, ready}) ==
               (scenario == 4 ? H::Action::Refuse : H::Action::Proceed));
    }
    using Source = RollingCalibration::Source;
    RollingCalibration timer(Source::Timer), clk(Source::Clk2);
    PpsCalibration stock;
    std::uint32_t down = 123;
    for (unsigned n = 0; n <= 910; ++n) {
        Observation o{(n + 1) * (second + 2000), (n + 1) * second, 100, n + 1};
        assert(stock.observe(o, {}, 0));
        assert(timer.timer(o));
        assert(clk.clk2(o, down, 1, 1, 10'000'000, 50));
        down -= 9'999'970;
        const auto a = timer.evaluate(o.raw_ns, second, true, {});
        const auto b = clk.evaluate(o.raw_ns, second, true, {});
        assert(bool(a.best) == (n >= 10));
        assert(bool(b.best) == (n >= 5));
        if (a.best) {
            assert(a.best->oscillator_error_ppb == 2000);
            assert(a.best->span_ns == (n >= 60 ? 60 : n >= 30 ? 30 : 10) * second);
            assert(a.best->observed_raw_ns == o.raw_ns);
            assert(stock.timer()->oscillator_error_ppb == 2000);
            if (n == 61)
                assert(stock.timer()->observed_raw_ns < o.raw_ns);
        }
        if (b.best) {
            assert(b.best->oscillator_error_ppb == -3000);
            assert(b.best->fresh(o.raw_ns, second));
            if (n == 5) {
                auto wrong = *b.best;
                wrong.pio_count = false;
                assert(!wrong.fresh(o.raw_ns, second));
                wrong.pio_count = true;
                wrong.span_ns = 6 * second;
                assert(!wrong.fresh(o.raw_ns, second));
            }
            assert(!clk.evaluate(o.raw_ns, second, false, {}).best);
            assert(!clk.evaluate(o.raw_ns + second + 1, second, true, {}).best);
        }
    }
    // Opposite clock errors and colliding local generation numbers must
    // never transfer a retained correction between physical oscillators.
    RollingCalibration conflict(Source::Timer);
    for (unsigned i = 1; i <= 31; ++i)
        assert(conflict.timer({i * second + (i > 21 ? (i - 21) * 10000 : 0), i * second, 10, i}));
    const auto disputed = conflict.evaluate(32 * second, 60 * second, true, {});
    assert(!disputed.best && disputed.candidates[1].reason == RollingCalibration::Reason::Conflict);
    const auto trained = conflict.evaluate(32 * second, 60 * second, true, {0, 0, 8000, 0});
    assert(trained.best && trained.best->span_ns == 10 * second);
    timer.commit(trained);
    assert(!timer.evaluate(912 * second, 60 * second, true, {}).candidates.back().value.generation);
    conflict.commit(trained);
    assert(conflict.evaluate(32 * second, 60 * second, true, {0, 0, 8000, 0})
               .candidates.back()
               .value.generation);
    conflict.invalidate();
    conflict.commit(trained);
    assert(!conflict.evaluate(32 * second, 60 * second, true, {}).best);
    clk.gap();
    assert(clk.clk2({912 * second, 912 * second, 100, 912}, 1, 2, 1, 10'000'000, 50));
    assert(!clk.evaluate(912 * second, 0, true, {}).best);
    assert(clk.clk2({913 * second, 913 * second, 100, 913}, 1, 3, 2, 10'000'000, 50));
    assert(!clk.evaluate(913 * second, 60 * second, true, {}).best);
    using namespace rf::si5351;
    for (auto hz : {25000000U, 27000000U}) {
        Configuration c{hz, Reference::Crystal, 8, Output::Clk0, Output::Clk2, 2, true};
        auto ref = plan_reference(c);
        assert(ref && valid_reference_plan(*ref));
        assert(ref->output.achieved_hz == 10'000'000 && ref->output.multisynth.integer == 88);
        for (auto correction : {-1000, 1000}) {
            const std::uint64_t carrier[]{14'097'100'000'000'000};
            auto r = plan(c, carrier, correction, 0.001L);
            assert(r.plan && r.plan->loopback == ref->output && r.plan->loopback_pll == ref->pll);
            assert((r.plan->tones()[0].achieved_hz < 14'097'100) == (correction > 0));
        }
    }
}
