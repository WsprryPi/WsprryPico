// SPDX-License-Identifier: MIT
#pragma once

#include "history/sender.hpp"
#include "runtime/sha256.hpp"

namespace wsprrypico::testing {

inline bool history_mac(const history::Digest& key, std::string_view domain,
                        std::string_view value, history::Digest& output) {
    std::array<std::uint8_t, 64> inner_pad, outer_pad;
    inner_pad.fill(0x36);
    outer_pad.fill(0x5c);
    for (std::size_t i = 0; i < key.size(); ++i) {
        inner_pad[i] ^= key[i];
        outer_pad[i] ^= key[i];
    }
    const auto bytes = [](std::string_view text) {
        return std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    };
    execution::Sha256 inner;
    inner.update(inner_pad);
    inner.update(bytes(domain));
    inner.update(bytes(std::string_view("\0", 1)));
    inner.update(bytes(value));
    execution::Sha256 outer;
    outer.update(outer_pad);
    outer.update(inner.finish());
    output = outer.finish();
    return true;
}

} // namespace wsprrypico::testing
