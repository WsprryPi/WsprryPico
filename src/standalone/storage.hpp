#pragma once
#include "hardware/filter_settings.hpp"
#include "logging/logger.hpp"
#include "standalone/config.hpp"
#include "standalone/message_schedule.hpp"
#include "standalone/solar.hpp"
#include "standalone/signal_journal.hpp"

#include <span>

namespace wsprrypico::standalone {
class Progress;
// Four 4 KiB sectors: two configuration banks, two append-only watermark banks.
class Flash {
  public:
    virtual ~Flash() = default;
    virtual bool read(std::size_t offset, std::span<std::uint8_t> data) = 0;
    virtual bool erase(std::size_t sector_offset) = 0;
    virtual bool program(std::size_t offset, std::span<const std::uint8_t> page) = 0;
};
class Journal {
  public:
    Journal(Flash& flash, std::size_t base, std::size_t record_size)
        : flash_(flash), base_(base), size_(record_size) {}
    bool load(bool reset_recovery = false);
    bool load_settings(bool reset_recovery = false);
    bool append_sector(std::string data);
    bool purge_history();
    bool append(std::string data);
    bool workspace_refused() const { return workspace_refused_; }
    void clear_workspace_refusal() { workspace_refused_ = false; }
    const std::string& data() const {
        return data_;
    }
    bool healthy() const {
        return healthy_;
    }
    std::uint64_t sequence() const {
        return sequence_;
    }
    std::size_t latest_offset() const {
        return latest_;
    }
    std::size_t record_size() const {
        return size_;
    }

  private:
    Flash& flash_;
    std::size_t base_, size_;
    bool healthy_ = false;
    std::uint64_t sequence_ = 0;
    std::size_t latest_ = 0;
    bool workspace_refused_ = false;
    std::string data_;
};
class Store {
  public:
    explicit Store(Flash& flash) : config_(flash, 0, 2048), cursor_(flash, 8192, 256) {}
    bool load(bool reset_recovery = false);
    void signal_journal(SignalJournal& journal) { signal_ = &journal; }
    bool signal_layout() const { return signal_ != nullptr; }
    bool cw_selected() const {
        return signal_ && signal_->selection().mode != SignalJournal::Mode::Wspr;
    }
    // Saving configuration never implicitly applies or selects a signal profile.
    bool save(const Config& config) { return save_config(config, Intent::Preserve); }
    bool apply_wspr(const Config& config) { return save_config(config, Intent::ApplyWspr); }
    const std::optional<SolarSettings>& solar() const { return solar_; }
    bool can_restore_solar(const SolarSettings& settings) const;
    bool restore_solar(const SolarSettings& settings);
    bool apply_solar(const SolarSettings& settings);
    SolarRotation& rotation() { return rotation_; }
    // One journal record disables both native schedules without changing their
    // settings, cursor, logging, or hardware configuration.
    bool disable_schedules();
    bool save_filters(const hardware::FilterSettings& settings);
    const hardware::FilterSettings& filters() const {
        return filters_;
    }
    bool save_logging(logging::Settings settings);
    logging::Settings logging_settings() const {
        return logging_;
    }
    bool reserve(std::uint64_t utc_ns);
    bool skip(std::uint64_t utc_ns);
    std::uint64_t wspr_watermark() const { return wspr_watermark_; }
    bool reserve_message(std::uint64_t utc_ns);
    bool clear_message_flight();
    bool save_message_schedule(const std::optional<MessageSchedule>& schedule);
    bool config_fits(const Config& config) const;
    std::uint64_t last_message_start() const {
        return last_message_start_;
    }
    bool message_schedule_fits(const std::optional<MessageSchedule>& schedule) const;
    const std::optional<MessageSchedule>& message_schedule() const {
        return message_;
    }
    std::string cw_profiles_json(bool drafts = false) const;
    std::string signal_selection_json() const;
    bool can_select(std::string_view mode) const;
    bool select_signal(std::string_view mode);
    bool save_cw_draft(const MessageSchedule& draft);
    bool message_in_flight() const {
        return message_in_flight_;
    }
    static constexpr std::size_t max_state_bytes = 1984;
    std::optional<std::size_t> capacity_refusal() const { return capacity_refusal_; }
    bool commit_workspace_refused() const { return config_.workspace_refused(); }
    void clear_capacity_refusal() { capacity_refusal_.reset(); config_.clear_workspace_refusal(); }
    std::size_t stored_bytes() const { return config_.data().size(); }
    bool purge_config_history(Flash& flash);
    void progress(Progress& value) {
        progress_ = &value;
    }
    bool erase_progress();
    const std::optional<Config>& config() const {
        return current_;
    }
    std::uint64_t watermark() const {
        return watermark_;
    }
    bool healthy() const;
    std::uint64_t config_sequence() const {
        return signal_ ? signal_->revision() : config_.sequence();
    }
    std::size_t config_offset() const {
        return config_.latest_offset();
    }
    std::size_t config_record_size() const {
        return config_.record_size();
    }
    std::uint64_t cursor_sequence() const {
        return cursor_.sequence();
    }
    std::size_t cursor_offset() const {
        return cursor_.latest_offset();
    }
    std::size_t cursor_record_size() const {
        return cursor_.record_size();
    }

  private:
    bool fits(std::size_t bytes) const {
        capacity_refusal_ = !signal_ && bytes > max_state_bytes ? std::optional(bytes) : std::nullopt;
        return !capacity_refusal_;
    }
    mutable std::optional<std::size_t> capacity_refusal_;
    SignalJournal* signal_ = nullptr;
    std::array<std::string, 3> cw_records_, cw_drafts_;
    void restore_cw_overrides();
    using Overrides = std::array<std::uint64_t, 4>;
    std::array<Overrides, 3> cw_overrides_{};
    bool decode_state(std::string_view state, bool migrating);
    bool load_signal();
    enum class Intent { Preserve, ApplyWspr, ApplyCw, SelectCw };
    bool save_config(const Config&, Intent);
    bool publish_signal(const std::optional<Config>&, const std::optional<MessageSchedule>&,
                        const std::optional<SolarSettings>&, logging::Settings,
                        const hardware::FilterSettings&, bool initialize = false, Intent intent = Intent::Preserve);
    bool append_settings(std::string text);
    std::optional<SolarSettings> solar_;
    SolarRotation rotation_;
    Journal config_, cursor_;
    logging::Settings logging_;
    hardware::FilterSettings filters_;
    std::optional<Config> current_;
    std::uint64_t wspr_watermark_ = 0, watermark_ = 0, last_message_start_ = 0;
    std::optional<MessageSchedule> message_;
    bool message_in_flight_ = false;
    bool reserve_cursor(std::uint64_t utc_ns, bool flight);
    bool healthy_ = false;
    Progress* progress_ = nullptr;
};
} // namespace wsprrypico::standalone
