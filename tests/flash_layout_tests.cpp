#include "standalone/pico/flash_layout.hpp"

#include <cstdlib>
#include <iostream>

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::cerr << __LINE__ << ": " #condition "\n";                                         \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

int main() {
    using namespace wsprrypico::standalone::flash_layout;
    CHECK(linked_flash_size == 0x3da000);
    std::size_t next = linked_flash_size;
    for (auto region : {SignalRegion::Station, SignalRegion::Wspr, SignalRegion::Qrss,
                        SignalRegion::Fskcw, SignalRegion::Dfcw, SignalRegion::Hardware,
                        SignalRegion::Commit}) {
        for (bool second : {false, true}) {
            CHECK(signal_base + signal_offset(region, second) == next);
            CHECK(signal_bank_size(region) == (region == SignalRegion::Wspr ? 8192 : 4096));
            next += signal_bank_size(region);
        }
    }
    CHECK(next == history_base);
    CHECK(history_base == 0x3ea000);
    CHECK(history_size == 2 * erase_sector_size);
    CHECK(history_base + history_size == udp_logging_base);
    CHECK(udp_logging_base == 0x3ec000);
    CHECK(udp_logging_size == 8192);
    CHECK(udp_logging_base + udp_logging_size == ntp_base);
    CHECK(ntp_base == 0x3ee000 && ntp_size == 8192);
    CHECK(ntp_base + ntp_size == progress_base);
    CHECK(progress_base == 0x3f0000);
    CHECK(progress_size == 8192);
    CHECK(progress_base + progress_size == diagnostic_base);
    CHECK(diagnostic_base == 0x3f2000);
    CHECK(diagnostic_base + erase_sector_size == access_base);
    CHECK(access_base == 0x3f3000);
    CHECK(access_base + access_size == btstack_base);
    CHECK(btstack_base == 0x3f5000);
    CHECK(btstack_base + btstack_size == profile_base);
    CHECK(profile_base == 0x3f7000);
    CHECK(profile_base + profile_size == standalone_base);
    CHECK(standalone_base == 0x3fb000);
    CHECK(standalone_base + standalone_size == boot_workaround_base);
    CHECK(boot_workaround_base == 0x3ff000);
    CHECK(boot_workaround_base + boot_workaround_size == physical_size);
    CHECK(access_size == 2 * erase_sector_size);
    CHECK(btstack_size == 2 * erase_sector_size);
    CHECK(profile_size == 2 * 8192);
    CHECK(profile_size % erase_sector_size == 0);
    std::cout << "flash layout tests passed\n";
}
