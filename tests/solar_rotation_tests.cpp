// SPDX-License-Identifier: MIT
#include "standalone/solar.hpp"

#include <cassert>
using namespace wsprrypico;
using namespace standalone;
int main() {
    using enum Period;
    auto list = [](std::string_view s, Period p = Basic) { return DialList::parse(s, p).value(); };
    assert(
        (list("20m 40m 0 30m").hz == std::vector<std::uint32_t>{14095600, 7038600, 0, 10138700}));
    std::string text = "14095600, 14.0956MHz, 20m";
    assert(list(text).entered == text && list(text).hz == std::vector<std::uint32_t>(3, 14095600));
    for (auto bad : {"20m@5H", "20m 8m", "-1", "14095600.01", "1..1MHz", "1e7", "4294967296000",
                     "MHz", ",", "14.0956001MHz", "159998497", "6502"})
        assert(!DialList::parse(bad, Basic));
    assert(list("").hz == std::vector<std::uint32_t>{0} && list("", Day).hz.empty());
    std::string full;
    for (int i = 0; i < 32; ++i)
        full += "14.095600MHz, ";
    assert(list(full).hz.size() == 32 && !DialList::parse(full + "0", Night));
    using D = hardware::GpsSettings::Daylight;
    for (auto d : {D::Always, D::Day, D::Night, D::DayManual, D::NightManual})
        for (int mask = 0; mask < 4; ++mask) {
            Config c;
            c.gps.emplace();
            c.gps->daylight = d;
            c.gray_line.morning.enabled = mask & 1;
            c.gray_line.evening.enabled = mask & 2;
            c.gray_line.evening.wspr_dial_frequency_hz = 14095600;
            auto s = SolarSettings::migrate(c);
            assert(s.enabled == (mask || d != D::Always));
            assert(s.ordinary_gps == (d == D::Day || d == D::Night));
            assert(s.day == (d == D::Always || d == D::Day || d == D::DayManual));
            assert(s.night == (d == D::Always || d == D::Night || d == D::NightManual));
            assert(!SolarRotation{}.preview(s, Evening));
        }
    SolarSettings s;
    SolarRotation r;
    assert(s.select({}, {}) == Basic);
    s.enabled = true;
    time::gps::SolarPosition day{-0.833, true, -20, 20}, night{-0.834, false, -20, 20};
    assert(!s.select({}, {}));
    assert(s.select(day, {}) == Day);
    assert(s.select(night, {}) == Night);
    s.windows.evening.enabled = true;
    assert(!s.select(day, {}));
    for (auto angle : {-6., 0., 5.999, 6.}) {
        auto pos = night;
        pos.elevation_degrees = angle;
        assert(s.select(day, pos) == (angle < 6 ? Evening : Day));
    }
    s.lists[0] = list("20m 0 40m");
    s.lists[3] = list("40m 20m");
    s.lists[4] = list("30m 20m");
    std::uint64_t t = 0;
    auto take = [&](Period p, unsigned hz) {
        auto v = r.preview(s, p);
        assert(v && v->hz == hz && v == r.preview(s, p));
        assert(r.consume(s, *v, ++t));
        assert(!r.consume(s, *r.preview(s, p), t));
    };
    take(Day, 14095600);
    take(Morning, 7038600);
    take(Evening, 10138700);
    take(Night, 0);
    auto next = s;
    next.lists[0] = list("14095600,0,40m");
    next.lists[3] = list("20m 40m");
    r.applied(s, next);
    s = next;
    assert(r.preview(s, Morning)->index == 0 && r.preview(s, Evening)->index == 1);
    take(Evening, 14095600);
    next.lists[3] = list("", Morning);
    r.applied(s, next);
    s = next;
    take(Morning, 7038600);
    take(Day, 14095600);
    assert(r.preview(s, Day)->index == 1 && SolarRotation{}.preview(s, Day)->index == 0);
}
