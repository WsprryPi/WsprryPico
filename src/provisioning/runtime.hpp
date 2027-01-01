#pragma once

#include "provisioning/consumer_profile.hpp"
#include "provisioning/network_profile.hpp"
#include "provisioning/storage.hpp"
#include "standalone/config.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace wsprrypico::provisioning {
enum class RuntimeSource {
    Factory,
    Provisioned,
    NetworkOnly,
    ConsumerPreClock,
    Unprovisioned,
    Fault
};
enum class RuntimeFault { None, Storage, Malformed, WrongDevice };
enum class BuildBundleState { Absent, Matching, Mismatched };

struct BuildBundleDescriptor {
    std::string_view device_id;
    std::string_view hostname;
    unsigned port = 0;
    std::string_view certificate;
    std::string_view private_key;
    std::string_view client_ca;
};

BuildBundleState classify_build_bundle(std::string_view actual_device_id,
                                       const BuildBundleDescriptor& bundle);

// Owns provisioned strings for the complete lifetime of platform adapters.
// Factory requires a matching device-bound build bundle. A generic image with
// an erased profile journal is Unprovisioned; ambiguous storage fails closed.
class RuntimeProfile {
  public:
    RuntimeProfile() = default;
    ~RuntimeProfile();
    RuntimeProfile(const RuntimeProfile&) = delete;
    RuntimeProfile& operator=(const RuntimeProfile&) = delete;
    bool load(const ProfileStore& store, std::string_view actual_device_id,
              BuildBundleState build_bundle);
    RuntimeSource source() const {
        return source_;
    }
    RuntimeFault fault() const {
        return fault_;
    }
    bool control_healthy(const ProfileStore& store) const {
        return store.healthy() && fault_ == RuntimeFault::None && generation_ == store.sequence();
    }
    // A single verified station-authority transfer may retain pre-transfer
    // login transcripts. Any other profile load/change revokes this exception.
    bool session_generation_current(std::uint64_t generation, const ProfileStore& store) const {
        return control_healthy(store) &&
               (generation == generation_ || station_source_generation_ == generation);
    }
    bool standalone_boot_ready(const ProfileStore& store, bool standalone_configured) const {
        // Browser commissioning remains ConsumerPreClock structurally. A saved
        // standalone configuration must survive restart without a new STOP;
        // JobService independently checks the actual clock at every launch.
        return control_healthy(store) && source_ != RuntimeSource::Unprovisioned &&
               source_ != RuntimeSource::NetworkOnly &&
               (source_ != RuntimeSource::ConsumerPreClock ||
                (has_consumer_profile_ &&
                 (consumer_profile_.usb_managed || standalone_configured)));
    }
    bool consumer_selected(const ProfileStore& store) const {
        return consumer_selected_ || store.source() == ProfileSource::ConsumerProfile;
    }
    bool consumer_browser_selected(const ProfileStore& store) const {
        // Saving Wi-Fi establishes browser authentication without a station claim.
        // Callers still require control_healthy() before admitting that authority.
        return consumer_selected(store) || store.source() == ProfileSource::NetworkOnly;
    }
    std::uint64_t authentication_generation() const {
        return station_source_generation_.value_or(generation_);
    }
    std::uint64_t generation() const {
        return generation_;
    }
    const Profile* profile() const {
        return has_profile_ ? &profile_ : nullptr;
    }
    const NetworkProfile* network_profile() const {
        return has_network_profile_ ? &network_profile_ : nullptr;
    }
    const ConsumerProfile* consumer_profile() const {
        return has_consumer_profile_ ? &consumer_profile_ : nullptr;
    }
    // Station data is owned by Signal. Keep the original authentication source.
    void use_signal_station() {
        consumer_profile_.callsign.clear();
        consumer_profile_.locator.clear();
        consumer_profile_.power_dbm = 0;
        signal_station_ = true;
    }
    std::optional<standalone::Config> overlay(const standalone::Config& base) const;
    // Redacted committed selection for USB INFO. This is structural readback,
    // not post-clock TLS admission. Never serialize credentials or owner keys.
    std::string consumer_readback_json() const;

  private:
    friend class LocalSettings;
    bool signal_station_ = false;
    void select_config_station(std::uint64_t generation) noexcept;
    std::optional<std::uint64_t> station_source_generation_;
    void clear();
    RuntimeSource source_ = RuntimeSource::Fault;
    RuntimeFault fault_ = RuntimeFault::Storage;
    // Once selected, a read/reconcile fault cannot reopen engineering authority
    // in this boot. An authorized reset completes with a new boot.
    bool consumer_selected_ = false;
    std::uint64_t generation_ = 0;
    Profile profile_{};
    bool has_profile_ = false;
    NetworkProfile network_profile_{};
    bool has_network_profile_ = false;
    ConsumerProfile consumer_profile_{};
    bool has_consumer_profile_ = false;
};
} // namespace wsprrypico::provisioning
