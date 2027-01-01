#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#define LWIP_ASSERT(message, expression) assert((expression) && (message))
using u16_t = std::uint16_t;
using err_t = int;
inline constexpr int ERR_OK = 0, ERR_ABRT = -1, ERR_MEM = -2;
inline constexpr int IPADDR_TYPE_V4 = 0, TCP_WRITE_FLAG_COPY = 1;
inline constexpr const void* IP_ANY_TYPE = nullptr;
struct pbuf {
    u16_t tot_len;
    const void* payload;
};
struct tcp_pcb {
    void* arg = nullptr;
    err_t (*accept)(void*, tcp_pcb*, err_t) = nullptr;
    err_t (*receive)(void*, tcp_pcb*, pbuf*, err_t) = nullptr;
    err_t (*sent)(void*, tcp_pcb*, u16_t) = nullptr;
    void (*error)(void*, err_t) = nullptr;
    bool backlog_pending = false;
    unsigned interface = 1, pending = 0, writes = 0;
    bool listener = false, closed = false, aborted = false, no_memory = false;
    bool close_fails = false, write_fails = false;
    std::string wire;
};
tcp_pcb* tcp_new_ip_type(int);
err_t tcp_bind(tcp_pcb*, const void*, unsigned);
tcp_pcb* tcp_listen_with_backlog(tcp_pcb*, int);
void tcp_arg(tcp_pcb*, void*);
void tcp_accept(tcp_pcb*, err_t (*)(void*, tcp_pcb*, err_t));
void tcp_recv(tcp_pcb*, err_t (*)(void*, tcp_pcb*, pbuf*, err_t));
void tcp_err(tcp_pcb*, void (*)(void*, err_t));
void tcp_sent(tcp_pcb*, err_t (*)(void*, tcp_pcb*, u16_t));
void tcp_abort(tcp_pcb*);
err_t tcp_close(tcp_pcb*);
unsigned tcp_sndbuf(tcp_pcb*);
err_t tcp_write(tcp_pcb*, const void*, u16_t, int);
err_t tcp_output(tcp_pcb*);
void tcp_recved(tcp_pcb*, u16_t);
u16_t pbuf_copy_partial(const pbuf*, void*, u16_t, u16_t);
void pbuf_free(pbuf*);

inline unsigned pending_accepts = 0;
inline void tcp_backlog_delayed(tcp_pcb* pcb) {
    assert(!pcb->backlog_pending && pending_accepts < 2);
    pcb->backlog_pending = true;
    ++pending_accepts;
}
inline void tcp_backlog_accepted(tcp_pcb* pcb) {
    if (pcb->backlog_pending) {
        assert(pending_accepts);
        pcb->backlog_pending = false;
        --pending_accepts;
    }
}
