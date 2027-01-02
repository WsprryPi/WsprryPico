// SPDX-License-Identifier: MIT
#pragma once
#include <cassert>
#include <cstdint>

struct Device {
    unsigned input_sync_bypass = 0, fdebug = 0, claims = 0, down = 0;
    bool available = false, claimed = false, ready = false;
} device;
using PIO = Device*;
constexpr int clk2_pps_program = 0, PIO_FIFO_JOIN_RX = 0, PICO_OK = 0;
constexpr int pio_x = 0, pio_null = 0, PIO_FDEBUG_RXSTALL_LSB = 0;
std::uint64_t us = 0;
auto time_us_64() { return us; }
bool pio_claim_free_sm_and_add_program(const int*, PIO* p, unsigned*, unsigned*) {
    ++device.claims;
    assert(!device.claimed);
    if (!device.available)
        return false;
    *p = &device;
    device.claimed = true;
    return true;
}
void pio_remove_program_and_unclaim_sm(const int*, PIO p, unsigned, unsigned) {
    assert(p->claimed);
    p->claimed = false;
}
int pio_get_gpio_base(PIO) { return 0; }
int clk2_pps_program_get_default_config(unsigned) { return 0; }
void sm_config_set_in_pins(int*, unsigned) {}
void sm_config_set_jmp_pin(int*, unsigned) {}
void sm_config_set_fifo_join(int*, int) {}
int pio_sm_init(PIO p, unsigned, unsigned, int*) {
    p->ready = false;
    return PICO_OK;
}
int pio_encode_mov_not(int, int) { return 0; }
void pio_sm_exec(PIO, unsigned, int) {}
void pio_sm_set_enabled(PIO, unsigned, bool) {}
bool pio_sm_is_rx_fifo_full(PIO, unsigned) { return false; }
bool pio_sm_is_rx_fifo_empty(PIO p, unsigned) { return !p->ready; }
unsigned pio_sm_get(PIO p, unsigned) {
    p->ready = false;
    return p->down;
}
