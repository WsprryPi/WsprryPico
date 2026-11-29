// SPDX-License-Identifier: MIT
#include "standalone/pico/history.hpp"

#include "lwip/ip.h"
#include "pico/cyw43_arch.h"
#include "mbedtls/md.h"

#include <algorithm>

namespace wsprrypico::standalone {

bool PicoHistoryRoute::mac(const history::Digest& key, std::string_view domain,
                          std::string_view bytes, history::Digest& tag) {
    std::array<std::uint8_t, 768> input{};
    if (domain.size() + 1 + bytes.size() > input.size())
        return false;
    std::copy(domain.begin(), domain.end(), input.begin());
    std::copy(bytes.begin(), bytes.end(), input.begin() + domain.size() + 1);
    const auto* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    const bool ok = info && mbedtls_md_hmac(info, key.data(), key.size(), input.data(),
                                           domain.size() + 1 + bytes.size(), tag.data()) == 0;
    volatile std::uint8_t* secret = input.data();
    for (std::size_t i = 0; i < input.size(); ++i)
        secret[i] = 0;
    return ok;
}

void PicoHistoryRoute::receive(void* context, udp_pcb*, pbuf* packet,
                               const ip_addr_t* address, u16_t port) {
    auto& route = *static_cast<PicoHistoryRoute*>(context);
    if (!packet)
        return;
    if (!route.received_ && address && ip_current_input_netif() == route.station_ &&
        ip_addr_cmp(address, &route.peer_) && port == route.port_ &&
        packet->tot_len && packet->tot_len <= route.receive_buffer_.size() &&
        pbuf_copy_partial(packet, route.receive_buffer_.data(), packet->tot_len, 0) == packet->tot_len)
        route.received_ = packet->tot_len;
    pbuf_free(packet);
}

void PicoHistoryRoute::send(void* context, std::string_view data) {
    auto& route = *static_cast<PicoHistoryRoute*>(context);
    if (data.size() + 28 > route.station_->mtu)
        return;
    if (auto* packet = pbuf_alloc(PBUF_TRANSPORT, static_cast<u16_t>(data.size()), PBUF_POOL)) {
        if (pbuf_take(packet, data.data(), static_cast<u16_t>(data.size())) == ERR_OK)
            (void)udp_sendto_if(route.pcb_, packet, &route.peer_, route.port_, route.station_);
        pbuf_free(packet);
    }
}

void PicoHistoryRoute::poll(history::Sender* sender, const history::Enrollment* enrollment,
                           std::uint64_t now, bool permitted, std::uint64_t generation) {
    station_ = &cyw43_state.netif[CYW43_ITF_STA];
    const auto* station = station_;
    const std::array<std::uint32_t, 3> observed{netif_ip4_addr(station)->addr,
        netif_ip4_netmask(station)->addr, netif_ip4_gw(station)->addr};
    ip_addr_t peer{};
    if (enrollment) {
        const auto& ip = enrollment->receiver;
        IP_ADDR4(&peer, ip[0], ip[1], ip[2], ip[3]);
    }
    const bool ready = sender && enrollment && permitted && netif_is_up(station) &&
        netif_is_link_up(station) && observed[0] &&
        !ip4_addr_isbroadcast(ip_2_ip4(&peer), station) &&
        !ip4_addr_cmp(ip_2_ip4(&peer), netif_ip4_addr(station));
    if (pcb_ && (!ready || observed != binding_ || generation != network_generation_ ||
                 !ip_addr_cmp(&peer, &peer_) || enrollment->port != port_)) {
        udp_remove(pcb_);
        pcb_ = nullptr;
        received_ = 0;
    }
    if (!ready)
        return;
    if (!pcb_) {
        pcb_ = udp_new_ip_type(IPADDR_TYPE_V4);
        if (!pcb_)
            return;
        udp_bind_netif(pcb_, station_);
        if (udp_bind(pcb_, netif_ip_addr4(station_), 0) != ERR_OK) {
            udp_remove(pcb_);
            pcb_ = nullptr;
            return;
        }
        binding_ = observed;
        network_generation_ = generation;
        peer_ = peer;
        port_ = enrollment->port;
        udp_recv(pcb_, &PicoHistoryRoute::receive, this);
    }
    if (received_) {
        (void)sender->acknowledge({receive_buffer_.data(), received_});
        received_ = 0;
    }
    sender->poll(now, true, &PicoHistoryRoute::send, this);
}

} // namespace wsprrypico::standalone
