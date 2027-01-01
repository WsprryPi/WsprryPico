#include "standalone/storage.hpp"

#include "standalone/progress.hpp"
#include "standalone/solar_record.hpp"
#include "runtime/input_buffer.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <utility>

namespace wsprrypico::standalone {
namespace {
void put(std::span<std::uint8_t> out, std::uint64_t n) {
    for (auto& byte : out) {
        byte = static_cast<std::uint8_t>(n);
        n >>= 8;
    }
}
std::uint64_t get(std::span<const std::uint8_t> in) {
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < in.size(); ++i)
        n |= std::uint64_t{in[i]} << (8 * i);
    return n;
}
std::uint32_t crc32(std::span<const std::uint8_t> bytes) {
    std::uint32_t crc = 0xffffffffU;
    for (auto byte : bytes) {
        crc ^= byte;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
    }
    return ~crc;
}
constexpr std::uint64_t legacy_magic = 0x32524f5453505757ULL;
constexpr std::uint64_t sector_magic = 0x33524f5453505757ULL;
bool erased(std::span<const std::uint8_t> bytes) {
    return std::all_of(bytes.begin(), bytes.end(), [](auto byte) { return byte == 255; });
}
} // namespace
bool Journal::load_settings(bool reset_recovery) {
    // An old-format reader must continue to reject a sector-format bank.
    // Only the configuration and draft owners opt in to mixed-bank migration.
    size_ = 2048;
    std::array<std::uint8_t, 8> magic{};
    for (std::size_t bank : {0, 4096}) {
        if (!flash_.read(base_ + bank, magic))
            return healthy_ = false;
        if (get(magic) == sector_magic)
            size_ = 4096;
    }
    return load(reset_recovery);
}
bool Journal::append_sector(std::string data) {
    if (size_ != 2048 && size_ != 4096)
        return false;
    const auto prior = size_;
    size_ = 4096;
    if (append(std::move(data)))
        return true;
    size_ = prior;
    return false;
}
bool Journal::load(bool reset_recovery) {
    healthy_ = false;
    sequence_ = 0;
    data_.clear();
    if ((size_ != 256 && size_ != 2048 && size_ != 4096) || base_ % 4096 || base_ > 8192)
        return false;
    std::vector<std::uint8_t> record(size_);
    bool ignored_torn_record = false;
    // A sector-sized reader can migrate a pair of old half-sector records.
    // Never reinterpret a damaged sector record as an older valid generation.
    std::uint64_t newest_legacy = 0, oldest_sector = UINT64_MAX;
    for (std::size_t offset = 0; offset < 8192; offset += size_) {
        if (!flash_.read(base_ + offset, record))
            return false;
        const auto bank = std::span(record);
        const bool wide = size_ == 4096 && get(bank.first(8)) == sector_magic;
        const auto stride = wide ? size_ : std::min<std::size_t>(size_, 2048);
        for (std::size_t pos = 0; pos < size_; pos += stride) {
            const auto bytes = bank.subspan(pos, stride);
            if (erased(bytes))
                continue;
            const auto seq = get(bytes.subspan(8, 8)), length = get(bytes.subspan(16, 4));
            if (get(bytes.first(8)) != (wide ? sector_magic : legacy_magic) || !seq ||
                length > stride - 64 || get(bytes.last(4)) != crc32(bytes.first(stride - 4))) {
                if (!reset_recovery)
                    return false;
                ignored_torn_record = true;
                continue;
            }
            if (wide)
                oldest_sector = std::min(oldest_sector, seq);
            else
                newest_legacy = std::max(newest_legacy, seq);
            if (seq == sequence_)
                return false;
            if (seq > sequence_) {
                sequence_ = seq;
                latest_ = offset + pos;
                data_.assign(reinterpret_cast<const char*>(bytes.data() + 32), length);
            }
        }
    }
    if (size_ == 4096 && oldest_sector != UINT64_MAX && newest_legacy >= oldest_sector)
        return false;
    if (ignored_torn_record && sequence_ == 0)
        return false;
    healthy_ = true;
    return true;
}
bool Journal::append(std::string data) {
    workspace_refused_ = false;
    if (!healthy_ || data.size() > size_ - 64 ||
        sequence_ == std::numeric_limits<std::uint64_t>::max())
        return false;
    execution::InputBuffer workspace;
    if (!workspace.reserve(2 * size_)) {
        workspace_refused_ = true;
        return false;
    }
    std::span<std::uint8_t> record(workspace.data(), size_);
    std::span<std::uint8_t> verified(workspace.data() + size_, size_);
    std::size_t offset = sequence_ ? latest_ + size_ : 0;
    const auto bank = sequence_ ? latest_ / 4096 : 0;
    // Use only erased slots in the current bank. Any damaged record latches
    // a fault at boot rather than silently rolling back configuration.
    for (; offset < (bank + 1) * 4096; offset += size_) {
        if (!flash_.read(base_ + offset, record)) {
            healthy_ = false;
            return false;
        }
        if (erased(record))
            break;
    }
    if (offset >= (bank + 1) * 4096) {
        offset = (1 - bank) * 4096;
        if (!flash_.erase(base_ + offset)) {
            healthy_ = false;
            return false;
        }
    }
    std::fill(record.begin(), record.end(), 255);
    auto bytes = std::span(record);
    put(bytes.first(8), size_ == 4096 ? sector_magic : legacy_magic);
    put(bytes.subspan(8, 8), sequence_ + 1);
    put(bytes.subspan(16, 4), data.size());
    std::copy(data.begin(), data.end(), record.begin() + 32);
    const auto checksum = crc32(bytes.first(size_ - 4));
    put(bytes.last(4), checksum);
    for (std::size_t page = 0; page < size_; page += 256)
        if (!flash_.program(base_ + offset + page, bytes.subspan(page, 256))) {
            healthy_ = false;
            return false;
        }
    if (!flash_.read(base_ + offset, verified) || !std::equal(record.begin(), record.end(), verified.begin())) {
        healthy_ = false;
        return false;
    }
    latest_ = offset;
    ++sequence_;
    data_ = std::move(data);
    return true;
}
namespace {
using Daylight = hardware::GpsSettings::Daylight;
constexpr const char* gps_fields[] = {
    "enabled", "receiver", "rx_gp", "pps_gp", "tx_gp", "baud", "pps_active_high",
    "pairing_qualified", "utc_second_offset", "pps_offset_ns", "minimum_message_delay_ms",
    "maximum_message_delay_ms", "receiver_uncertainty_us", "capture_uncertainty_us",
    "location", "position_maximum_age_s", "automatic_rf_calibration", "calibration_maximum_age_s"};
constexpr const char* beacon_policies[] = {"always", "day", "night", "day_manual", "night_manual"};

// Storage marker 4 replaces the private version field with a one-byte policy.
// Only GPS fields that differ from its fixed storage defaults occupy flash.
std::string stored_config(const Config& config) {
    if (!config.gps)
        return serialize_config(config);
    const auto default_text = hardware::serialize_gps({});
    const auto supplied_text = hardware::serialize_gps(*config.gps);
    const auto defaults = *execution::json::parse(default_text), supplied = *execution::json::parse(supplied_text);
    std::string sparse = "{";
    for (const auto name : gps_fields) {
        const auto value = supplied.get(name)->raw;
        if (value == std::string(defaults.get(name)->raw))
            continue;
        if (sparse.size() > 1)
            sparse += ',';
        sparse += execution::json::quote(name) + ":" + std::string(value);
    }
    sparse += '}';
    auto base = config;
    base.gps.reset();
    auto text = serialize_config(base);
    text.replace(0, std::string_view("{\"version\":1").size(),
                 "{\"beacon\":" + std::to_string(static_cast<unsigned>(config.gps->daylight)));
    if (sparse != "{}") {
        text.pop_back();
        text += ",\"gps\":" + sparse + "}";
    }
    return text;
}

std::optional<Config> parse_stored_config(std::string text) {
    const auto root = execution::json::parse(text);
    const auto gps = root ? root->get("gps") : std::nullopt;
    const auto version = root ? root->get("version") : std::nullopt;
    if (const auto beacon = root ? root->get("beacon") : std::nullopt) {
        if (version || !text.starts_with("{\"beacon\":") || beacon->raw.size() != 1 ||
            beacon->type() < '0' || beacon->type() > '4' ||
            (gps && !execution::json::fields(*gps, {}, {
                "enabled", "receiver", "rx_gp", "pps_gp", "tx_gp", "baud", "pps_active_high",
                "pairing_qualified", "utc_second_offset", "pps_offset_ns", "minimum_message_delay_ms",
                "maximum_message_delay_ms", "receiver_uncertainty_us", "capture_uncertainty_us",
                "location", "position_maximum_age_s", "automatic_rf_calibration", "calibration_maximum_age_s"})))
            return {};
        const auto default_text = hardware::serialize_gps({});
        const auto defaults = *execution::json::parse(default_text);
        std::string expanded = "{";
        for (const auto name : gps_fields) {
            if (expanded.size() > 1)
                expanded += ',';
            const auto selected = gps ? gps->get(name) : std::nullopt;
            expanded += execution::json::quote(name) + ":" +
                        std::string(selected ? selected->raw : defaults.get(name)->raw);
        }
        expanded += ",\"daylight\":" + execution::json::quote(beacon_policies[beacon->type() - '0']) + "}";
        const auto timeout = root->get("ntp_timeout_s");
        const bool unlimited = timeout && timeout->raw == "0";
        if (gps)
            text.replace(gps->raw.offset(), gps->raw.size(), expanded);
        else {
            text.pop_back();
            text += ",\"gps\":" + expanded + "}";
        }
        text.replace(0, std::string_view("{\"beacon\":0").size(),
                     unlimited ? "{\"version\":2" : "{\"version\":1");
        return parse_config(text);
    }
    if (version && version->raw.size() == 1 && version->type() >= '3' && version->type() <= '6') {
        const auto digit = version->type();
        const auto policy = digit <= '4' ? Daylight::DayManual : Daylight::NightManual;
        text[version->raw.offset()] = digit == '3' || digit == '5' ? '1' : '2';
        if (gps) {
            const auto field = gps->get("daylight");
            if (!field || field->raw != "\"day\"")
                return {};
            text.replace(field->raw.offset(), field->raw.size(),
                         policy == Daylight::DayManual ? "\"day_manual\"" : "\"night_manual\"");
        }
        auto decoded = parse_config(text);
        if (decoded && !gps) {
            decoded->gps.emplace();
            decoded->gps->daylight = policy;
        }
        return decoded;
    }
    // Read the compact encoding from earlier candidates as well as full objects.
    if (gps && (gps->raw == "\"day_manual\"" || gps->raw == "\"night_manual\"")) {
        hardware::GpsSettings defaults;
        defaults.daylight = gps->raw == "\"day_manual\"" ? Daylight::DayManual : Daylight::NightManual;
        text.replace(gps->raw.offset(), gps->raw.size(), hardware::serialize_gps(defaults));
    }
    return parse_config(text);
}

// Private /5 encoding. The enclosing journal supplies length, CRC, and revision.
// Mode assignments occupy separate tuple fields, so zero survives every round trip.
std::string stored_expander(const hardware::FilterSettings& settings) {
    using execution::json::quote;
    const auto& chip = *settings.i2c;
    auto byte = [](std::optional<std::uint8_t> v) {
        return v ? std::to_string(*v) : std::string("null");
    };
    std::string text = "[" + std::to_string(settings.required) + "," +
        std::to_string(settings.release_ms) + "," + std::to_string(settings.settle_ms) + "," +
        std::to_string(chip.pair) + "," + std::to_string(chip.variant == hardware::ExpanderVariant::Pcf8574A) +
        "," + std::to_string(chip.address) + "," + std::to_string(chip.inversion_mask) + "," +
        byte(chip.idle) + "," + byte(chip.intermediate) + "," +
        std::to_string(chip.mode == hardware::FilterMode::Binary) + ",[";
    for (unsigned i = 0; i < chip.labels.size(); ++i) {
        if (i) text += ',';
        text += quote(chip.labels[i]);
    }
    text += "],[";
    for (unsigned i = 0; i < chip.ranges.size(); ++i) {
        const auto& range = chip.ranges[i];
        if (i) text += ',';
        text += "[" + quote(range.name) + "," + std::to_string(range.low_hz) + "," +
            std::to_string(range.high_hz) + "," + byte(range.channel) + "," + byte(range.binary) + "]";
    }
    return text + "]]";
}

bool load_expander(execution::json::Value value, hardware::FilterSettings& result) {
    using execution::json::Value;
    auto integer = [](Value v, unsigned maximum, auto& out) {
        if (v.type() < '0' || v.type() > '9' || v.raw.size() > 10)
            return false;
        const std::string token(v.raw);
        unsigned n = 0;
        const auto conversion = std::from_chars(token.data(), token.data() + token.size(), n);
        if (conversion.ec != std::errc{} || conversion.ptr != token.data() + token.size() ||
            n > maximum)
            return false;
        out = n;
        return true;
    };
    auto nullable = [&](Value v, unsigned limit, std::optional<std::uint8_t>& out) {
        if (v.raw == "null") {
            out.reset();
            return true;
        }
        std::uint8_t n = 0;
        if (!integer(v, limit, n))
            return false;
        out = n;
        return true;
    };
    if (value.type() != '[')
        return false;
    const auto fields = value.elements(13);
    if (fields.size() != 12 || fields[10].type() != '[' || fields[11].type() != '[')
        return false;
    auto& chip = result.i2c.emplace();
    unsigned required, variant, mode;
    if (!integer(fields[0], 1, required) ||
        !integer(fields[1], result.maximum_delay_ms, result.release_ms) ||
        !integer(fields[2], result.maximum_delay_ms, result.settle_ms) ||
        !integer(fields[3], hardware::i2c_pairs.size() - 1, chip.pair) ||
        !integer(fields[4], 1, variant) || !integer(fields[5], 127, chip.address) ||
        !integer(fields[6], 255, chip.inversion_mask) || !nullable(fields[7], 255, chip.idle) ||
        !chip.idle || !nullable(fields[8], 255, chip.intermediate) || !integer(fields[9], 1, mode))
        return false;
    result.required = required != 0;
    chip.variant = variant ? hardware::ExpanderVariant::Pcf8574A : hardware::ExpanderVariant::Pcf8574;
    chip.mode = mode ? hardware::FilterMode::Binary : hardware::FilterMode::Simple;
    const auto labels = fields[10].elements(9);
    if (labels.size() != 8)
        return false;
    chip.labels.reserve(8);
    for (const auto& label : labels) {
        if (label.type() != '"') return false;
        chip.labels.push_back(label.string());
    }
    const auto ranges = fields[11].elements(chip.maximum_ranges + 1);
    if (ranges.size() > chip.maximum_ranges)
        return false;
    chip.ranges.reserve(ranges.size());
    for (const auto& r : ranges) {
        if (r.type() != '[') return false;
        const auto row = r.elements(6);
        if (row.size() != 5 || row[0].type() != '"') return false;
        auto& range = chip.ranges.emplace_back();
        range.name = row[0].string();
        if (!integer(row[1], 1'000'000'000, range.low_hz) ||
            !integer(row[2], 1'000'000'000, range.high_hz) ||
            !nullable(row[3], 8, range.channel) || !nullable(row[4], 255, range.binary))
            return false;
    }
    return true;
}

std::string state_record(const std::optional<Config>& config,
                         const std::optional<MessageSchedule>& schedule,
                         logging::Settings logging = {},
                         const hardware::FilterSettings& filters = {}) {
    const auto c = config ? stored_config(*config) : "null";
    // Only serialized fields determine whether the default GPIO record can be omitted.
    if (filters.i2c || filters.required || filters.output_count || filters.range_count ||
        filters.release_ms != hardware::FilterSettings::default_delay_ms ||
        filters.settle_ms != hardware::FilterSettings::default_delay_ms)
        return std::string(filters.i2c ? "{\"schema\":\"standalone-state/5\",\"config\":"
                                       : "{\"schema\":\"standalone-state/4\",\"config\":") +
               c + ",\"message_schedule\":" +
               (schedule ? serialize_message_schedule(*schedule) : "null") +
               ",\"logging\":{\"enabled\":" + (logging.enabled ? "true" : "false") +
               ",\"maximum_severity\":" + std::to_string(logging.maximum_severity) +
               "},\"filter_selector\":" + (filters.i2c ? stored_expander(filters) : hardware::serialize_filters(filters)) + "}";
    if (logging.enabled || logging.maximum_severity != 6)
        return "{\"schema\":\"standalone-state/4\",\"config\":" + c + ",\"message_schedule\":" +
               (schedule ? serialize_message_schedule(*schedule) : "null") +
               ",\"logging\":{\"enabled\":" + (logging.enabled ? "true" : "false") +
               ",\"maximum_severity\":" + std::to_string(logging.maximum_severity) + "}}";
    if (!schedule)
        return config ? c : "";
    return "{\"schema\":\"standalone-state/3\",\"config\":" + c +
           ",\"message_schedule\":" + serialize_message_schedule(*schedule) + "}";
}
} // namespace
namespace {
constexpr size_t solar_prefix = 4 + 1 + 2 * 17;
unsigned cw_index(const MessageSchedule& m) {
    return m.message.mode == "qrss" ? 0 : m.message.mode == "fskcw" ? 1 : 2;
}
}
bool Store::publish_signal(const std::optional<Config>& config,
                           const std::optional<MessageSchedule>& message,
                           const std::optional<SolarSettings>& solar, logging::Settings logging,
                           const hardware::FilterSettings& filters, bool initialize, Intent intent) {
    auto hw = config;
    std::string station, wspr;
    auto number = [&](uint64_t value, unsigned width) {
        for (; width; --width, value >>= 8) wspr.push_back(static_cast<char>(value & 255));
    };
    if (hw) {
        station = hw->callsign + '\0' + hw->locator + '\0';
        number(hw->power_dbm, 1);
        number(hw->wspr_dial_frequency_hz.value_or(0), 4);
        number(hw->expires_utc_s, 8);
        number(hw->schedules.size(), 1);
        for (auto entry : hw->schedules) {
            number(entry.period_s, 4);
            number(entry.phase_s, 4);
        }
        hw->callsign.clear();
        hw->locator.clear();
        hw->power_dbm = 0;
        hw->enabled = false;
        hw->wspr_dial_frequency_hz.reset();
        hw->expires_utc_s = 0;
        hw->schedules.clear();
    }
    auto overrides = cw_overrides_;
    if (!solar && solar_) overrides = {}; // Explicit removal of the complete Solar policy.
    if (solar) {
        auto shared = *solar;
        auto& pair = overrides[static_cast<unsigned>(signal_->selection().last_cw) - 1];
        pair = {shared.windows.morning.message_frequency_nhz.value_or(0),
                shared.windows.evening.message_frequency_nhz.value_or(0),
                shared.day_message_nhz.value_or(0), shared.night_message_nhz.value_or(0)};
        shared.day_message_nhz.reset();
        shared.night_message_nhz.reset();
        shared.windows.morning.message_frequency_nhz.reset();
        shared.windows.evening.message_frequency_nhz.reset();
        auto bytes = SolarRecord::encode(shared);
        if (!hw || !bytes || bytes->size() < solar_prefix) return false;
        station.append(*bytes, 0, solar_prefix);
        wspr.append(*bytes, solar_prefix);
    }
    auto hardware = state_record(hw, {}, logging, filters);
    auto selection = signal_->selection();
    auto profiles = cw_records_;
    if (message) {
        auto inactive = *message;
        inactive.enabled = false;
        profiles[cw_index(inactive)] = serialize_message_schedule(inactive);
    }
    using Mode = SignalJournal::Mode;
    if (intent == Intent::ApplyWspr && config && !config->enabled && (!message || !message->enabled) &&
        !config->callsign.empty() && !config->schedules.empty()) {
        selection.mode = Mode::Wspr;
        selection.applied |= 1;
    }
    if (intent == Intent::ApplyCw || intent == Intent::SelectCw) {
        if (message) {
            unsigned mode = 1 + cw_index(*message);
            selection.last_cw = selection.mode = static_cast<Mode>(mode);
            selection.applied |= 1u << mode;
        } else {
            unsigned mode = static_cast<unsigned>(selection.last_cw);
            profiles[mode - 1].clear();
            selection.applied &= ~(1u << mode);
        }
    }
    if ((config && config->enabled && selection.mode != Mode::Wspr) ||
        (message && message->enabled && static_cast<unsigned>(selection.mode) != 1 + cw_index(*message)))
        return false;
    selection.enabled = (config && config->enabled) || (message && message->enabled);
    const auto clear = intent == Intent::ApplyCw && message && !message->enabled && (!message_ || !message_->enabled)
                           ? cw_index(*message) : 3u;
    std::array<std::string, 3> encoded;
    for (unsigned i = 0; i < encoded.size(); ++i) {
        const bool draft = i != clear && !cw_drafts_[i].empty();
        if (profiles[i].empty() && overrides[i] == Overrides{} && !draft) continue;
        for (unsigned k = 0; k < overrides[i].size(); ++k) {
            // The older 16-byte header is followed by JSON, a draft separator or EOF.
            if (k == 2) encoded[i].push_back('D');
            auto hz = overrides[i][k];
            for (unsigned byte = 0; byte < 8; ++byte, hz >>= 8)
                encoded[i].push_back(static_cast<char>(hz & 255));
        }
        encoded[i] += profiles[i];
        if (draft) {
            encoded[i].push_back('\0');
            encoded[i] += cw_drafts_[i];
        }
    }
    SignalJournal::Records records{station, wspr, encoded[0], encoded[1], encoded[2], hardware};
    if (!(initialize ? signal_->initialize(records)
                     : signal_->commit(signal_->revision(), selection, records))) {
        if (initialize || !signal_->policy_refused()) healthy_ = false;
        return false;
    }
    if (clear < cw_drafts_.size()) cw_drafts_[clear].clear();
    cw_records_ = std::move(profiles);
    cw_overrides_ = overrides;
    return true;
}
bool Store::load_signal() {
    if (!signal_->load()) return false;
    auto selection = signal_->selection();
    auto read = [&](unsigned index, std::string& out) {
        auto region = static_cast<SignalJournal::Region>(index);
        out.resize(signal_->length(region));
        size_t length = 0;
        return signal_->read(region, {reinterpret_cast<uint8_t*>(out.data()), out.size()}, length)
               && length == out.size();
    };
    std::string hardware, station, wspr;
    if (!read(5, hardware) || !read(0, station) || !read(1, wspr) ||
        (!hardware.empty() && !decode_state(hardware, false)) || message_) return false;
    if (current_) {
        auto& c = *current_;
        auto split = station.find('\0');
        if (split == station.npos || wspr.size() < 14 || c.enabled) return false;
        auto end = station.find('\0', split + 1);
        if (end == station.npos) return false;
        c.callsign = station.substr(0, split);
        c.locator = station.substr(split + 1, end - split - 1);
        size_t pos = 0;
        auto number = [&](unsigned width) {
            uint64_t value = 0;
            for (unsigned i = 0; i < width; ++i)
                value |= uint64_t(static_cast<uint8_t>(wspr[pos++])) << (8 * i);
            return value;
        };
        c.power_dbm = number(1);
        if (auto dial = number(4)) c.wspr_dial_frequency_hz = dial;
        c.expires_utc_s = number(8);
        auto count = number(1);
        if (count > 8 || wspr.size() < pos + 8 * count) return false;
        for (; count; --count)
            c.schedules.push_back({static_cast<uint32_t>(number(4)), static_cast<uint32_t>(number(4))});
        if (++end != station.size()) {
            if (station.size() - end != solar_prefix) return false;
            solar_ = SolarRecord::decode(station.substr(end) + wspr.substr(pos));
            if (!solar_) return false;
        } else if (pos != wspr.size()) return false;
        c.enabled = selection.enabled && selection.mode == SignalJournal::Mode::Wspr;
        if (!parse_config(serialize_config(c)) || !validate_rf_configuration(c, filters_).empty())
            return false;
    } else if (!station.empty() || !wspr.empty() || (selection.applied & 1)) return false;
    for (unsigned i = 0; i < 3; ++i) {
        auto& bytes = cw_records_[i];
        if (!read(i + 2, bytes)) return false;
        auto& pair = cw_overrides_[i];
        pair = {};
        if (!bytes.empty()) {
            if (bytes.size() < 16) return false;
            auto raw = std::span(reinterpret_cast<const std::uint8_t*>(bytes.data()), 16);
            pair = {get(raw.first(8)), get(raw.last(8))};
            bytes.erase(0, 16);
            if (bytes.starts_with('D')) {
                if (bytes.size() < 17) return false;
                raw = std::span(reinterpret_cast<const std::uint8_t*>(bytes.data() + 1), 16);
                pair[2] = get(raw.first(8));
                pair[3] = get(raw.last(8));
                bytes.erase(0, 17);
            }
        }
        if (solar_ && static_cast<unsigned>(selection.last_cw) == i + 1) {
            if (pair[2]) solar_->day_message_nhz = pair[2];
            if (pair[3]) solar_->night_message_nhz = pair[3];
            if (pair[0]) solar_->windows.morning.message_frequency_nhz = pair[0];
            if (pair[1]) solar_->windows.evening.message_frequency_nhz = pair[1];
        }
        cw_drafts_[i].clear();
        if (auto split = bytes.find('\0'); split != std::string::npos) {
            auto draft = bytes.substr(split + 1);
            auto parsed = execution::json::parse(draft);
            if (!parsed) return false;
            auto m = parse_message_schedule(*parsed);
            if (!m || m->enabled || cw_index(*m) != i || serialize_message_schedule(*m) != draft)
                return false;
            cw_drafts_[i] = std::move(draft);
            bytes.resize(split);
        }
        if (bool(selection.applied & (2u << i)) != !bytes.empty()) return false;
        if (bytes.empty()) continue;
        auto parsed = execution::json::parse(bytes);
        if (!parsed) return false;
        auto m = parse_message_schedule(*parsed);
        if (!m || m->enabled || cw_index(*m) != i) return false;
        if (static_cast<unsigned>(selection.last_cw) == i + 1) {
            m->enabled = selection.enabled && selection.mode == selection.last_cw;
            message_ = std::move(m);
        }
    }
    return true;
}
bool Store::decode_state(std::string_view state, bool migrating) {
    const auto root = execution::json::parse(state);
    if (!root)
        return false;
    if (root->get("schema")) {
        const bool filters = root->get("filter_selector").has_value();
        const bool expander = root->get("schema")->string() == "standalone-state/5";
        const bool logs = expander || root->get("schema")->string() == "standalone-state/4";
        if (expander && !filters)
            return false;
        if (logs) {
            if (!execution::json::fields(*root, {"schema", "config", "message_schedule", "logging"},
                                   {"filter_selector"}))
                return false;
            if (expander) {
                if (!load_expander(*root->get("filter_selector"), filters_))
                    return false;
            } else if (filters) {
                const auto selected =
                    hardware::parse_filters(std::string(root->get("filter_selector")->raw));
                if (!selected)
                    return false;
                filters_ = *selected;
            }
            const auto settings = *root->get("logging");
            const auto severity = settings.get("maximum_severity");
            if (!execution::json::fields(settings, {"enabled", "maximum_severity"}) ||
                (settings.get("enabled")->raw != "true" &&
                 settings.get("enabled")->raw != "false") ||
                !severity || severity->raw.size() != 1 || severity->integer() < 0 ||
                severity->integer() > 7 || severity->type() < '0' || severity->type() > '7')
                return false;
            logging_ = {settings.get("enabled")->raw == "true",
                        static_cast<unsigned>(severity->integer())};
        } else if (!execution::json::fields(*root, {"schema", "config", "message_schedule"}) ||
                   root->get("schema")->string() != "standalone-state/3")
            return false;
        if (root->get("config")->raw != "null") {
            current_ = parse_stored_config(std::string(root->get("config")->raw));
            if (!current_)
                return false;
        }
        if (!(current_ ? validate_rf_configuration(*current_, filters_)
                       : hardware::validate_filters(filters_, hardware::PinPlan{}))
                 .empty())
            return false;
        if (migrating && root->get("message_schedule")->raw != "null") {
            const auto legacy = *root->get("message_schedule");
            // Old Signal data cannot grant permission or supply a profile.
            if (!legacy.get("enabled") || legacy.get("enabled")->raw != "false")
                return false;
        } else if (root->get("message_schedule")->raw != "null") {
            message_ = parse_message_schedule(*root->get("message_schedule"));
            if (!message_ || (!solar_ && current_ && current_->enabled && message_->enabled))
                return false;
        } else if (!logs)
            return false;
    } else {
        current_ = parse_stored_config(std::string(state));
        if (!current_)
            return false;
    }
    return true;
}
bool Store::load(bool reset_recovery) {
    healthy_ = false;
    current_.reset();
    solar_.reset();
    rotation_ = {};
    logging_ = {};
    filters_ = {};
    message_.reset();
    message_in_flight_ = false;
    wspr_watermark_ = 0;
    watermark_ = 0;
    last_message_start_ = 0;
    if (!config_.load_settings(reset_recovery) || !cursor_.load())
        return false;
    const bool converted = signal_ && config_.data() == "signal-layout/1";
    if (converted) {
        if (!load_signal()) return false;
    } else if (!config_.data().empty()) {
        auto state = std::string_view(config_.data());
        if (config_.record_size() == 4096) {
            const auto split = state.find('\0');
            if (split > max_state_bytes)
                return false;
            solar_ = SolarRecord::decode(state.substr(split + 1));
            if (!solar_)
                return false;
            state = state.substr(0, split);
        }
        if (!decode_state(state, signal_ != nullptr))
            return false;
    }
    if (solar_ && (!current_ || (current_->enabled && solar_->lists[0].hz.empty())))
        return false;
    if (!cursor_.data().empty()) {
        const auto& value = cursor_.data();
        if (value.starts_with("WSC3")) {
            if ((!solar_ && !converted) || value.size() != 29)
                return false;
            const auto bytes = std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
            watermark_ = get(bytes.subspan(4, 8));
            last_message_start_ = get(bytes.subspan(12, 8));
            wspr_watermark_ = get(bytes.subspan(20, 8));
            message_in_flight_ = bytes[28] == 1;
            if (bytes[28] > 1 || last_message_start_ > watermark_ ||
                (message_in_flight_ && (!watermark_ || last_message_start_ != watermark_)) ||
                (!watermark_ && !wspr_watermark_))
                return false;
        } else if (value.starts_with('{')) {
            const auto cursor = execution::json::parse(value);
            if (!cursor ||
                !execution::json::fields(*cursor, {"schema", "watermark_ns", "message_in_flight",
                                             "last_message_start_ns"}) ||
                cursor->get("schema")->string() != "standalone-cursor/2" ||
                !execution::json::decimal(*cursor->get("watermark_ns"), watermark_, true))
                return false;
            if (!execution::json::decimal(*cursor->get("last_message_start_ns"), last_message_start_) ||
                last_message_start_ > watermark_)
                return false;
            const auto flight = cursor->get("message_in_flight")->raw;
            if (flight != "true" && flight != "false")
                return false;
            message_in_flight_ = flight == "true";
            if (message_in_flight_ && last_message_start_ != watermark_)
                return false;
        } else {
            const auto result =
                std::from_chars(value.data(), value.data() + value.size(), watermark_);
            if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
                watermark_ == 0)
                return false;
        }
    }
    if (signal_ && !converted && !reset_recovery) {
        if ((current_ && current_->enabled) || (progress_ && !progress_->discard_legacy_signal()))
            return false;
        if (current_) {
            auto& c = *current_;
            c.callsign.clear();
            c.locator.clear();
            c.power_dbm = 0;
            c.schedules.clear();
            c.expires_utc_s = 0;
            c.wspr_dial_frequency_hz.reset();
            c.gray_line = {};
            if (c.gps) c.gps->daylight = hardware::GpsSettings::Daylight::Always;
            if (!parse_config(serialize_config(c))) return false;
        }
        solar_.reset();
        message_.reset();
        cw_records_ = {};
        cw_drafts_ = {};
        cw_overrides_ = {};
        if (signal_->load()) {
            // Only a completed unpublished first generation can resume migration.
            if (signal_->revision() != 1 || signal_->selection() != SignalJournal::Selection{})
                return false;
            const auto retained = current_;
            const auto filters = filters_;
            const auto logging = logging_;
            if (!load_signal() || current_ != retained || filters_ != filters ||
                logging_.enabled != logging.enabled || logging_.maximum_severity != logging.maximum_severity ||
                message_ || solar_) return false;
        } else if (!publish_signal(current_, {}, {}, logging_, filters_, true)) return false;
        if (!config_.append("signal-layout/1")) return false;
    }
    // Retain the validated hardware plan from a mixed legacy record. Neither
    // schedule can be admitted from conflicting saved permissions.
    if (current_ && current_->enabled && message_ && message_->enabled) {
        current_->enabled = false;
        message_->enabled = false;
    }
    if (!cursor_.data().starts_with("WSC3"))
        wspr_watermark_ = watermark_;
    healthy_ = true;
    return true;
}
bool Store::append_settings(std::string text) {
    if (!solar_)
        return config_.append(std::move(text));
    auto packed = SolarRecord::encode(*solar_);
    if (!packed)
        return false;
    text.push_back('\0');
    text += *packed;
    return config_.append_sector(std::move(text));
}
bool Store::can_restore_solar(const SolarSettings& settings) const {
    if (!healthy() || !signal_ || !current_ || !solar_ || message_in_flight_ ||
        current_->enabled || (message_ && message_->enabled) || signal_->selection().enabled)
        return false;
    const auto packed = SolarRecord::encode(settings);
    return packed && packed == SolarRecord::encode(SolarSettings::migrate(*current_));
}
bool Store::restore_solar(const SolarSettings& settings) {
    if (!can_restore_solar(settings) ||
        !publish_signal(current_, message_, {}, logging_, filters_))
        return false;
    solar_.reset();
    rotation_ = {};
    return true;
}
bool Store::apply_solar(const SolarSettings& settings) {
    if (!healthy() || !current_ || settings.lists[0].hz.empty() || message_in_flight_)
        return false;
    auto packed = SolarRecord::encode(settings);
    if (!packed)
        return false;
    auto selected = settings;
    auto previous = solar_.value_or(SolarSettings::migrate(*current_));
    auto state = state_record(current_, message_, logging_, filters_);
    if (!fits(state.size()))
        return false;
    state.push_back('\0');
    state += *packed;
    if (signal_ ? !publish_signal(current_, message_, selected, logging_, filters_)
                : !config_.append_sector(std::move(state))) {
        if (!signal_) healthy_ = config_.workspace_refused();
        return false;
    }
    rotation_.applied(previous, selected);
    solar_ = std::move(selected);
    return true;
}
bool Store::save_config(const Config& config, Intent intent) {
    // A single-dial or legacy beacon edit cannot replace an applied Solar policy.
    if (solar_ && (!current_ || config.wspr_dial_frequency_hz != current_->wspr_dial_frequency_hz ||
                   config.gray_line != current_->gray_line ||
                   config.gps.value_or(hardware::GpsSettings{}).daylight !=
                       current_->gps.value_or(hardware::GpsSettings{}).daylight))
        return false;
    if (signal_ && config.enabled) {
        auto applied = config;
        applied.enabled = current_ && current_->enabled;
        if (!current_ || applied != *current_ || signal_->selection().mode != SignalJournal::Mode::Wspr ||
            !(signal_->selection().applied & 1)) return false;
    }
    const auto legacy = serialize_config(config);
    auto text = state_record(config, message_, logging_, filters_);
    if (!healthy() || !parse_config(legacy) || !fits(text.size()) ||
        !validate_rf_configuration(config, filters_).empty() ||
        (config.enabled && message_ && message_->enabled))
        return false;
    auto selected = config; // Allocate the runtime copy before the durable append.
    if (signal_ ? !publish_signal(config, message_, solar_, logging_, filters_, false, intent)
                : !append_settings(std::move(text))) {
        if (!signal_) healthy_ = config_.workspace_refused();
        return false;
    }
    current_ = std::move(selected);
    return true;
}
bool Store::disable_schedules() {
    if (!healthy())
        return false;
    if ((!current_ || !current_->enabled) && (!message_ || !message_->enabled))
        return true;
    auto config = current_;
    auto message = message_;
    if (config)
        config->enabled = false;
    if (message)
        message->enabled = false;
    auto text = state_record(config, message, logging_, filters_);
    if (!fits(text.size()))
        return false;
    if (signal_ ? !publish_signal(config, message, solar_, logging_, filters_)
                : !append_settings(std::move(text))) {
        if (!signal_) healthy_ = config_.workspace_refused();
        return false;
    }
    current_ = std::move(config);
    message_ = std::move(message);
    return true;
}
bool Store::save_logging(logging::Settings settings) {
    if (!healthy() || settings.maximum_severity > 7)
        return false;
    auto text = state_record(current_, message_, settings, filters_);
    if (!fits(text.size()))
        return false;
    if (signal_ ? !publish_signal(current_, message_, solar_, settings, filters_)
                : !append_settings(std::move(text))) {
        if (!signal_) healthy_ = config_.workspace_refused();
        return false;
    }
    logging_ = settings;
    return true;
}
bool Store::config_fits(const Config& config) const {
    return fits(state_record(config, message_, logging_, filters_).size());
}
namespace {
constexpr std::array<std::string_view, 4> mode_names{"wspr","qrss","fskcw","dfcw"};
}
std::string Store::signal_selection_json() const {
    const bool cw = message_ && message_->enabled;
    const auto index = signal_ ? static_cast<unsigned>(signal_->selection().mode)
                               : cw ? 1 + cw_index(*message_) : 0;
    const bool ready = signal_ ? (signal_->selection().applied & 1) != 0
                               : current_ && !current_->schedules.empty();
    return "{\"mode\":" + execution::json::quote(mode_names[index]) +
           ",\"enabled\":" + (cw || (current_ && current_->enabled) ? "true" : "false") +
           ",\"wspr_applied\":" + (ready ? "true}" : "false}");
}
bool Store::can_select(std::string_view mode) const {
    if (!signal_ || !healthy()) return false;
    const auto it = std::find(mode_names.begin(), mode_names.end(), mode);
    return it != mode_names.end() && (signal_->selection().applied & (1u << (it - mode_names.begin())));
}
bool Store::select_signal(std::string_view mode) {
    if (!can_select(mode) || signal_->selection().enabled || message_in_flight_) return false;
    if (mode == "wspr") return current_ && apply_wspr(*current_);
    const auto index = std::find(mode_names.begin(), mode_names.end(), mode) - mode_names.begin() - 1;
    const auto parsed = execution::json::parse(cw_records_[index]);
    if (!parsed) return false;
    auto selected = parse_message_schedule(*parsed);
    if (!selected || selected->enabled || selected->message.mode != mode) return false;
    // Select an applied record without clearing its independent draft.
    if (!publish_signal(current_, selected, solar_, logging_, filters_, false, Intent::SelectCw)) return false;
    message_ = std::move(selected);
    restore_cw_overrides();
    return true;
}
bool Store::save_cw_draft(const MessageSchedule& draft) {
    if (!healthy() || !signal_ || draft.enabled ||
        (message_ && message_->enabled && message_->message.mode == draft.message.mode))
        return false;
    auto encoded = serialize_message_schedule(draft);
    auto parsed = execution::json::parse(encoded);
    if (!parsed || !parse_message_schedule(*parsed)) return false;
    auto& target = cw_drafts_[cw_index(draft)];
    if (target == encoded) return true;
    target.swap(encoded);
    if (publish_signal(current_, message_, solar_, logging_, filters_)) return true;
    target.swap(encoded);
    return false;
}
std::string Store::cw_profiles_json(bool drafts) const {
    std::string out = "{";
    constexpr const char* keys[] = {"\"qrss\":", ",\"fskcw\":", ",\"dfcw\":"};
    for (unsigned i = 0; i < cw_records_.size(); ++i) {
        out += keys[i];
        if (drafts) {
            out += cw_drafts_[i].empty() ? "null" : cw_drafts_[i];
        } else if (message_ && cw_index(*message_) == i) {
            auto saved = *message_;
            saved.enabled = false;
            out += serialize_message_schedule(saved);
        } else {
            out += cw_records_[i].empty() ? "null" : cw_records_[i];
        }
    }
    return out + "}";
}
bool Store::message_schedule_fits(const std::optional<MessageSchedule>& schedule) const {
    return fits(state_record(current_, schedule, logging_, filters_).size());
}
bool Store::save_message_schedule(const std::optional<MessageSchedule>& schedule) {
    if (!healthy() || !message_schedule_fits(schedule) ||
        (schedule && schedule->enabled && current_ && current_->enabled))
        return false;
    // A selection refusal must not enter the flash failure path. A pause
    // can only remove permission from the exact applied CW profile.
    if (signal_ && schedule && current_ && current_->enabled) return false;
    if (signal_ && message_ && message_->enabled) {
        if (!schedule || schedule->enabled) return false;
        auto paused = *message_;
        paused.enabled = false;
        if (serialize_message_schedule(paused) != serialize_message_schedule(*schedule)) return false;
    }
    if (schedule) {
        if (signal_ && schedule->enabled) {
            auto applied = *schedule;
            applied.enabled = false;
            if (static_cast<unsigned>(signal_->selection().mode) != 1 + cw_index(applied) ||
                serialize_message_schedule(applied) != cw_records_[cw_index(applied)]) return false;
        }
        const auto encoded = serialize_message_schedule(*schedule);
        const auto parsed = execution::json::parse(encoded);
        if (!parsed || !parse_message_schedule(*parsed))
            return false;
    }
    auto selected = schedule;
    if (signal_ ? !publish_signal(current_, selected, solar_, logging_, filters_, false, Intent::ApplyCw)
                : !append_settings(state_record(current_, schedule, logging_, filters_))) {
        if (!signal_) healthy_ = config_.workspace_refused();
        return false;
    }
    message_ = std::move(selected);
    restore_cw_overrides();
    return true;
}
void Store::restore_cw_overrides() {
    if (signal_ && message_ && solar_) {
        const auto& pair = cw_overrides_[cw_index(*message_)];
        solar_->day_message_nhz.reset();
        solar_->night_message_nhz.reset();
        if (pair[2]) solar_->day_message_nhz = pair[2];
        if (pair[3]) solar_->night_message_nhz = pair[3];
        auto& windows = solar_->windows;
        windows.morning.message_frequency_nhz.reset();
        windows.evening.message_frequency_nhz.reset();
        if (pair[0]) windows.morning.message_frequency_nhz = pair[0];
        if (pair[1]) windows.evening.message_frequency_nhz = pair[1];
    }
}
bool Store::save_filters(const hardware::FilterSettings& settings) {
    if (!healthy() ||
        !(current_ ? validate_rf_configuration(*current_, settings)
                   : hardware::validate_filters(settings, hardware::PinPlan{}))
             .empty() ||
        hardware::selector_document(settings).size() > hardware::FilterSettings::maximum_document_bytes)
        return false;
    auto selected = settings;
    auto text = state_record(current_, message_, logging_, selected);
    if (!fits(text.size()))
        return false;
    if (signal_ ? !publish_signal(current_, message_, solar_, logging_, selected)
                : !append_settings(std::move(text))) {
        if (!signal_) healthy_ = config_.workspace_refused();
        return false;
    }
    filters_ = std::move(selected);
    return true;
}
bool Store::reserve_cursor(std::uint64_t utc_ns, bool flight) {
    const auto message_start = flight ? utc_ns : last_message_start_;
    auto data =
        message_ || flight || message_start
            ? "{\"schema\":\"standalone-cursor/2\",\"watermark_ns\":" +
                  execution::json::quote(std::to_string(utc_ns)) +
                  ",\"message_in_flight\":" + (flight ? "true" : "false") +
                  ",\"last_message_start_ns\":" + execution::json::quote(std::to_string(message_start)) +
                  "}"
            : std::to_string(utc_ns);
    if (solar_) {
        data.assign("WSC3");
        data.resize(29);
        auto bytes = std::span(reinterpret_cast<std::uint8_t*>(data.data()), data.size());
        put(bytes.subspan(4, 8), utc_ns);
        put(bytes.subspan(12, 8), message_start);
        put(bytes.subspan(20, 8), wspr_watermark_);
        bytes[28] = flight;
    }
    if (!cursor_.append(data)) {
        healthy_ = false;
        return false;
    }
    watermark_ = utc_ns;
    last_message_start_ = message_start;
    message_in_flight_ = flight;
    return true;
}
bool Store::reserve(std::uint64_t utc_ns) {
    if (!healthy() || message_in_flight_ || utc_ns <= std::max(watermark_, wspr_watermark_))
        return false;
    wspr_watermark_ = utc_ns;
    return reserve_cursor(utc_ns, false);
}
bool Store::skip(std::uint64_t utc_ns) {
    if (!healthy() || !solar_ || utc_ns <= wspr_watermark_)
        return false;
    wspr_watermark_ = utc_ns;
    // The persisted flight barrier forces recovery on interruption. Fold the
    // skip into its clearance instead of touching flash during a keyed job.
    return message_in_flight_ || reserve_cursor(watermark_, false);
}
bool Store::reserve_message(std::uint64_t utc_ns) {
    return healthy() && !message_in_flight_ && utc_ns > watermark_ && reserve_cursor(utc_ns, true);
}
bool Store::clear_message_flight() {
    return healthy() && (!message_in_flight_ || reserve_cursor(watermark_, false));
}
bool Store::healthy() const {
    return healthy_ && (!progress_ || progress_->healthy());
}
bool Store::erase_progress() {
    return !progress_ || progress_->erase();
}
} // namespace wsprrypico::standalone

namespace wsprrypico::standalone {
bool Journal::purge_history() {
    if (!healthy_ || !sequence_ || sequence_ == std::numeric_limits<std::uint64_t>::max())
        return false;
    const auto original_bank = latest_ / 4096;
    const auto offset = (1 - original_bank) * 4096;
    if (!flash_.erase(base_ + offset))
        return false;
    std::vector<std::uint8_t> record(size_, 255);
    auto bytes = std::span(record);
    put(bytes.first(8), size_ == 4096 ? sector_magic : legacy_magic);
    put(bytes.subspan(8, 8), sequence_ + 1);
    put(bytes.subspan(16, 4), data_.size());
    std::copy(data_.begin(), data_.end(), record.begin() + 32);
    put(bytes.last(4), crc32(bytes.first(size_ - 4)));
    for (std::size_t page = 0; page < size_; page += 256)
        if (!flash_.program(base_ + offset + page, bytes.subspan(page, 256)))
            return false;
    std::vector<std::uint8_t> verified(size_);
    if (!flash_.read(base_ + offset, verified) || verified != record)
        return false;
    latest_ = offset;
    ++sequence_;
    if (!flash_.erase(base_ + original_bank * 4096))
        return false;
    std::array<std::uint8_t, 256> erased_page{};
    for (std::size_t page = 0; page < 4096; page += erased_page.size())
        if (!flash_.read(base_ + original_bank * 4096 + page, erased_page) || !erased(erased_page))
            return false;
    return load();
}
bool Store::purge_config_history(Flash&) {
    if (!healthy_ || !current_ || (signal_ && !signal_->purge_hardware_history()) || !config_.purge_history()) {
        healthy_ = false;
        return false;
    }
    return load();
}
} // namespace wsprrypico::standalone
