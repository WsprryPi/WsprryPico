#include "provisioning/reset_storage.hpp"
#include "history/boot_journal.hpp"
#include "standalone/pico/flash_layout.hpp"

#include "logging/udp_settings.hpp"
#include "provisioning/consumer_profile.hpp"

#include <algorithm>
#include <array>
namespace wsprrypico::provisioning {
bool ResetStorageTargets::preserve_operational(const ProfileStore& profiles) {
    // Provisioning reset scrubs credential drafts as well as profile trust.
    if (!store_.erase_progress())
        return false;
    if (!store_.healthy() && !store_.load(true))
        return false;
    auto config = store_.config();
    if (!store_.signal_layout() && profiles.source() == ProfileSource::ConsumerProfile) {
        auto consumer = parse_consumer_profile(profiles.data());
        if (!consumer)
            return false;
        if (!config)
            config = standalone::factory_config();
        config->callsign = consumer->callsign;
        config->locator = consumer->locator;
        config->power_dbm = consumer->power_dbm;
        scrub(*consumer);
    }
    if (!config)
        return true;
    config->ssid.clear();
    config->password.clear();
    config->ntp_ipv4 = standalone::default_time_server;
    // Scrubbing credentials must not apply WSPR or change the selected profile.
    if (!store_.save(*config))
        return false;
    return store_.purge_config_history(flash_);
}
bool ResetStorageTargets::clear_profile(ProfileStore& profiles, ProfileSource target) {
    if (target != ProfileSource::Unprovisioned)
        return false;
    // Resume can re-erase an incomplete journal because durable intent is in
    // the independent access journal and operational preservation precedes this.
    if (!media_.erase(0) || !media_.erase(profile_slot_size))
        return false;
    return profiles.load() && profiles.select(target);
}
bool ResetStorageTargets::erase_history() {
    return !history_ || (history_->load() && history_->state() == history::BootJournal::State::Blank) ||
           history_->erase_for_reset();
}
bool ResetStorageTargets::erase_operational() {
    if (udp_ && !udp_->clear())
        return false;
    if (ntp_ && !ntp_->erase())
        return false;
    if (!store_.erase_progress())
        return false;
    for (std::size_t offset = 0; offset < 16 * 1024; offset += 4096)
        if (!flash_.erase(offset))
            return false;
    if (signal_) {
        using namespace standalone::flash_layout;
        for (std::size_t pos = 0; pos < signal_size; pos += erase_sector_size)
            if (!signal_->erase(pos))
                return false;
    }
    return store_.load(true);
}
bool ResetStorageTargets::operational_erased() const {
    if (udp_ && (!udp_->healthy() || !(udp_->settings() == logging::UdpSettings{})))
        return false;
    if (ntp_ && !ntp_->erased())
        return false;
    std::array<std::uint8_t, 256> bytes{};
    for (std::size_t offset = 0; offset < 16 * 1024; offset += bytes.size()) {
        if (!flash_.read(offset, bytes) ||
            !std::all_of(bytes.begin(), bytes.end(), [](auto b) { return b == 255; }))
            return false;
    }
    if (signal_) {
        for (std::size_t pos = 0; pos < standalone::flash_layout::signal_size; pos += bytes.size())
            if (!signal_->read(pos, bytes) ||
                !std::all_of(bytes.begin(), bytes.end(), [](auto b) { return b == 255; }))
                return false;
    }
    return store_.healthy() && !store_.config() && !store_.message_schedule() &&
           !store_.message_in_flight() && store_.watermark() == 0;
}
} // namespace wsprrypico::provisioning
