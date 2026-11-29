// SPDX-License-Identifier: MIT
#pragma once

#include "history/sender.hpp"
#include "lwip/udp.h"

namespace wsprrypico::standalone {

class PicoHistoryRoute {
  public:
    void poll(history::Sender*, const history::Enrollment*, std::uint64_t now_ms, bool permitted,
              std::uint64_t network_generation);
    static bool mac(const history::Digest&, std::string_view domain, std::string_view bytes, history::Digest&);

  private:
    static void receive(void*, udp_pcb*, pbuf*, const ip_addr_t*, u16_t);
    static void send(void*, std::string_view);

    udp_pcb* pcb_ = nullptr;
    netif* station_ = nullptr;
    ip_addr_t peer_{};
    std::uint16_t port_ = 0;
    std::array<std::uint32_t, 3> binding_{};
    std::uint64_t network_generation_ = UINT64_MAX;
    std::array<char, history::Sender::max_datagram> receive_buffer_{};
    std::size_t received_ = 0;
};

} // namespace wsprrypico::standalone
