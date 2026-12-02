#pragma once

#include "network_support.hpp"

namespace network_test {
struct Media : provisioning::Media {
    std::array<std::uint8_t, provisioning::profile_media_size> data{};
    unsigned writes = 0, fail_at = 0;
    Media() {
        data.fill(255);
    }
    bool read(std::size_t at, std::span<std::uint8_t> bytes) override {
        if (at > data.size() || bytes.size() > data.size() - at)
            return false;
        std::copy_n(data.begin() + at, bytes.size(), bytes.begin());
        return true;
    }
    bool erase(std::size_t at) override {
        if (at > data.size() - provisioning::profile_slot_size)
            return false;
        std::fill_n(data.begin() + at, provisioning::profile_slot_size, 255);
        return true;
    }
    bool program(std::size_t at, std::span<const std::uint8_t> bytes) override {
        if (++writes == fail_at)
            return false;
        if (at > data.size() || bytes.size() > data.size() - at)
            return false;
        for (std::size_t i = 0; i < bytes.size(); ++i)
            data[at + i] &= bytes[i];
        return true;
    }
};
struct Platform : provisioning::ConsumerClaimCommitPlatform {
    bool safe_to_commit() override {
        return false;
    } // USB authority is independent.
    std::uint64_t monotonic_now_ms() override {
        return 100;
    }
    bool station_ready(std::string_view) override {
        return false;
    }
    std::optional<std::uint64_t> trusted_utc_now() override {
        return {};
    }
    std::string_view local_hostname() override {
        return "default.local";
    }
    bool valid_owner_point(std::string_view) override {
        return false;
    }
    bool generate_tls(std::string_view, std::string_view, std::uint64_t,
                      provisioning::ConsumerTls&) override {
        return false;
    }
    bool valid_tls(const provisioning::ConsumerTls&, std::string_view, std::uint64_t) override {
        return false;
    }
};
} // namespace network_test
