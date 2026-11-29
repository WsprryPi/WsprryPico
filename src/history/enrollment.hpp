// SPDX-License-Identifier: MIT
#pragma once

#include "history/sender.hpp"
#include "network/http.hpp"

namespace wsprrypico::provisioning {
class RandomSource;
}

namespace wsprrypico::history {

class UsbEnrollment {
  public:
    UsbEnrollment(BootJournal& journal, Id pico, provisioning::RandomSource& random, Mac mac)
        : journal_(journal), pico_(pico), random_(random), mac_(mac) {}

    static bool owns(std::string_view path);
    void invalidate() { nonce_.reset(); }
    network::HttpResponse handle(const network::HttpRequest&, std::uint64_t connection,
                                 const Id& live_boot, bool live_generation, bool mutation_permitted,
                                 std::string_view profile, std::string_view ssid,
                                 std::string_view credential);

    std::optional<Digest> route_digest(const Digest&, std::string_view profile,
                                      std::string_view ssid, std::string_view credential) const;

  private:
    struct Nonce {
        Digest value;
        Id boot;
        std::uint64_t connection, revision;
    };

    network::HttpResponse report(const Id&, bool, const Digest* challenge);
    BootJournal& journal_;
    Id pico_;
    provisioning::RandomSource& random_;
    Mac mac_;
    std::optional<Nonce> nonce_;
};

} // namespace wsprrypico::history
