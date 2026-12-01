#include "network/control_contract.hpp"
// SPDX-License-Identifier: MIT
#include "hardware/filter_settings.hpp"

#include "runtime/json.hpp"

#include <charconv>

namespace wsprrypico::hardware {
namespace {
bool name_valid(std::string_view s) {
    if (s.empty() || s.size() > 16 || s.front() == ' ' || s.back() == ' ')
        return false;
    for (const char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == ' ' || c == '-' || c == '_' || c == '/'))
            return false;
    return true;
}
template <typename Unsigned>
bool number(execution::json::Value v, Unsigned& n) {
    if (v.raw.empty() || v.type() < '0' || v.type() > '9')
        return false;
    const std::string raw(v.raw);
    const auto r = std::from_chars(raw.data(), raw.data() + raw.size(), n);
    return r.ec == std::errc{} && r.ptr == raw.data() + raw.size();
}
std::string validate_expander(const ExpanderSettings& e, const PinPlan& pins) {
    const bool address_valid =
        (e.variant == ExpanderVariant::Pcf8574 && e.address >= 0x20 && e.address <= 0x27) ||
        (e.variant == ExpanderVariant::Pcf8574A && e.address >= 0x38 && e.address <= 0x3f);
    if (!address_valid || !e.idle || e.pair >= i2c_pairs.size() ||
        (e.mode != FilterMode::Simple && e.mode != FilterMode::Binary) ||
        e.labels.size() != 8 || e.ranges.size() > e.maximum_ranges)
        return "invalid_filter_expander";
    if (pins.i2c_pair && *pins.i2c_pair != e.pair &&
        (*pins.i2c_pair >= i2c_pairs.size() ||
         i2c_pairs[*pins.i2c_pair].controller == i2c_pairs[e.pair].controller))
        return "filter_controller_conflict";
    for (const auto& label : e.labels)
        if (!name_valid(label))
            return "invalid_filter_channel_label";
    for (unsigned i = 0; i < e.ranges.size(); ++i) {
        const auto& r = e.ranges[i];
        if (!name_valid(r.name) || !r.low_hz || r.high_hz > 1'000'000'000 ||
            r.low_hz > r.high_hz || (r.channel && (*r.channel < 1 || *r.channel > 8)))
            return "invalid_filter_range";
        for (unsigned j = 0; j < i; ++j) {
            const auto& other = e.ranges[j];
            if (r.name == other.name)
                return "duplicate_filter_range";
            if (r.low_hz > other.high_hz || other.low_hz > r.high_hz)
                continue;
            if ((r.channel && other.channel && r.channel != other.channel) ||
                (r.binary && other.binary && r.binary != other.binary))
                return "ambiguous_filter_range";
        }
    }
    return {};
}
} // namespace

PinPlan with_filter_pins(const PinPlan& pins, const FilterSettings& filters) {
    auto combined = pins;
    if (filters.i2c) {
        const auto index = filters.i2c->pair;
        if (index < i2c_pairs.size() && pins.i2c_pair != index) {
            combined.lpf.push_back(i2c_pairs[index].sda);
            combined.lpf.push_back(i2c_pairs[index].scl);
        }
    } else {
        for (unsigned i = 0; i < filters.output_count && i < filters.outputs.size(); ++i)
            combined.lpf.push_back(filters.outputs[i].gp);
    }
    return combined;
}
std::string validate_filters(const FilterSettings& s, const PinPlan& pins) {
    if (s.output_count > s.outputs.size() || s.range_count > s.ranges.size() ||
        s.release_ms > s.maximum_delay_ms || s.settle_ms > s.maximum_delay_ms)
        return "filter_limits";
    if (s.i2c) {
        if (s.output_count || s.range_count || !pins.lpf.empty())
            return "mixed_filter_backends";
        if (auto error = validate_expander(*s.i2c, pins); !error.empty())
            return error;
    }
    for (unsigned i = 0; i < s.output_count; ++i) {
        const auto& o = s.outputs[i];
        if (!o.id || o.id > s.maximum_outputs || !name_valid(o.name))
            return "invalid_filter_selector";
        for (unsigned j = 0; j < i; ++j)
            if (s.outputs[j].id == o.id || s.outputs[j].name == o.name)
                return "duplicate_filter_selector";
    }
    const auto allocation = validate(with_filter_pins(pins, s));
    if (!allocation.valid())
        return "filter_" + allocation.error + "_" + allocation.role + "_" + allocation.owner;
    for (unsigned i = 0; i < s.range_count; ++i) {
        const auto& r = s.ranges[i];
        bool found = false;
        for (unsigned j = 0; j < s.output_count; ++j)
            found = found || s.outputs[j].id == r.selector;
        if (!found || !name_valid(r.name) || !r.low_hz || r.high_hz > 1'000'000'000 ||
            r.low_hz > r.high_hz)
            return "invalid_filter_range";
        for (unsigned j = 0; j < i; ++j) {
            const auto& p = s.ranges[j];
            if (p.name == r.name)
                return "duplicate_filter_range";
            if (p.selector != r.selector && r.low_hz <= p.high_hz && p.low_hz <= r.high_hz)
                return "ambiguous_filter_range";
        }
    }
    return {};
}
namespace {
std::optional<FilterSettings> parse_gpio(std::string_view text, bool current) {
    using namespace execution::json;
    if (text.size() > (current ? FilterSettings::maximum_document_bytes : FilterSettings::maximum_bytes))
        return {};
    const auto root = parse(text);
    if (!root || !(current ? fields(*root, {"backend","policy","release_ms","settle_ms","selectors","ranges"})
                           : fields(*root, {"policy","release_ms","settle_ms","selectors","ranges"})))
        return {};
    const auto policy = *root->get("policy");
    if (policy.type() != '"' ||
        (policy.string() != "fixed_manual" && policy.string() != "required"))
        return {};
    FilterSettings s;
    s.required = policy.string() == "required";
    if (!number(*root->get("release_ms"), s.release_ms) ||
        !number(*root->get("settle_ms"), s.settle_ms) || root->get("selectors")->type() != '[' ||
        root->get("ranges")->type() != '[')
        return {};
    const auto outputs = root->get("selectors")->elements(s.maximum_outputs + 1);
    const auto ranges = root->get("ranges")->elements(s.maximum_ranges + 1);
    if (outputs.size() > s.maximum_outputs || ranges.size() > s.maximum_ranges)
        return {};
    for (const auto v : outputs) {
        if (!fields(v, {"id", "name", "gp", "active_high"}))
            return {};
        auto& o = s.outputs[s.output_count++];
        if (!number(*v.get("id"), o.id) || !number(*v.get("gp"), o.gp) ||
            v.get("name")->type() != '"' ||
            (v.get("active_high")->raw != "true" && v.get("active_high")->raw != "false"))
            return {};
        o.name = v.get("name")->string();
        o.active_high = v.get("active_high")->boolean();
    }
    for (const auto v : ranges) {
        if (!fields(v, {"name", "selector", "low_hz", "high_hz"}))
            return {};
        auto& r = s.ranges[s.range_count++];
        if (v.get("name")->type() != '"' || !number(*v.get("selector"), r.selector) ||
            !number(*v.get("low_hz"), r.low_hz) || !number(*v.get("high_hz"), r.high_hz))
            return {};
        r.name = v.get("name")->string();
    }
    // Allocation against the actual saved pins is a separate mandatory check.
    // Parsing checks syntax/types only; semantic validation always takes pins.
    return s;
}
} // namespace
std::optional<FilterSettings> parse_filters(std::string_view text) { return parse_gpio(text, false); }
std::string serialize_filters(const FilterSettings& s) {
    using execution::json::quote;
    if (s.i2c || s.output_count > s.outputs.size() || s.range_count > s.ranges.size())
        return {};
    std::string out = "{\"policy\":" + quote(s.required ? "required" : "fixed_manual") +
                      ",\"release_ms\":" + std::to_string(s.release_ms) +
                      ",\"settle_ms\":" + std::to_string(s.settle_ms) + ",\"selectors\":[";
    for (unsigned i = 0; i < s.output_count; ++i) {
        const auto& o = s.outputs[i];
        if (i)
            out += ',';
        out += "{\"id\":" + std::to_string(o.id) + ",\"name\":" + quote(o.name) +
               ",\"gp\":" + std::to_string(o.gp) +
               ",\"active_high\":" + (o.active_high ? "true}" : "false}");
    }
    out += "],\"ranges\":[";
    for (unsigned i = 0; i < s.range_count; ++i) {
        const auto& r = s.ranges[i];
        if (i)
            out += ',';
        out += "{\"name\":" + quote(r.name) + ",\"selector\":" + std::to_string(r.selector) +
               ",\"low_hz\":" + std::to_string(r.low_hz) +
               ",\"high_hz\":" + std::to_string(r.high_hz) + "}";
    }
    return out + "]}";
}
std::string selector_document(const FilterSettings& s) {
    using execution::json::quote;
    if (!s.i2c) {
        auto text = serialize_filters(s);
        if (!text.empty()) text.insert(1, "\"backend\":\"gpio\",");
        return text;
    }
    if (s.output_count || s.range_count) return {};
    const auto& e = *s.i2c;
    if (!e.idle || e.pair >= i2c_pairs.size() || e.labels.size() != 8 ||
        e.ranges.size() > e.maximum_ranges) return {};
    const auto nullable = [](std::optional<std::uint8_t> n) { return n ? std::to_string(*n) : "null"; };
    std::string out = "{\"backend\":\"i2c\",\"policy\":";
    out += quote(s.required ? "required" : "fixed_manual");
    out += ",\"release_ms\":"; out += std::to_string(s.release_ms);
    out += ",\"settle_ms\":"; out += std::to_string(s.settle_ms);
    out += ",\"sda\":"; out += std::to_string(i2c_pairs[e.pair].sda);
    out += ",\"scl\":"; out += std::to_string(i2c_pairs[e.pair].scl);
    out += ",\"variant\":"; out += quote(e.variant == ExpanderVariant::Pcf8574 ? "pcf8574" : "pcf8574a");
    out += ",\"address\":"; out += std::to_string(e.address);
    out += ",\"mode\":"; out += quote(e.mode == FilterMode::Simple ? "simple" : "binary");
    out += ",\"inversion_mask\":"; out += std::to_string(e.inversion_mask);
    out += ",\"idle\":"; out += nullable(e.idle);
    out += ",\"intermediate\":"; out += nullable(e.intermediate);
    out += ",\"labels\":[";
    for (unsigned i = 0; i < e.labels.size(); ++i) {
        if (i) out += ',';
        out += quote(e.labels[i]);
    }
    out += "],\"ranges\":[";
    for (unsigned i = 0; i < e.ranges.size(); ++i) {
        if (i) out += ',';
        const auto& r = e.ranges[i];
        out += "{\"name\":"; out += quote(r.name);
        out += ",\"low_hz\":"; out += std::to_string(r.low_hz);
        out += ",\"high_hz\":"; out += std::to_string(r.high_hz);
        out += ",\"channel\":"; out += nullable(r.channel);
        out += ",\"binary\":"; out += nullable(r.binary);
        out += '}';
    }
    return out + "]}";
}
namespace {
std::optional<FilterSettings> parse_expander(execution::json::Value root) {
    using namespace execution::json;
    if (!fields(root, {"backend","policy","release_ms","settle_ms",
        "sda","scl","variant","address","mode","inversion_mask","idle","intermediate","labels","ranges"})) return {};
    const auto token = [&](const char* key, const char* a, const char* b) {
        const auto v = *root.get(key);
        return v.type() == '"' && (v.string() == a || v.string() == b);
    };
    if (!token("policy","fixed_manual","required") || !token("variant","pcf8574","pcf8574a") ||
        !token("mode","simple","binary")) return {};
    FilterSettings s;
    auto& e = s.i2c.emplace();
    s.required = root.get("policy")->string() == "required";
    e.mode = root.get("mode")->string() == "simple" ? FilterMode::Simple : FilterMode::Binary;
    e.variant = root.get("variant")->string() == "pcf8574" ? ExpanderVariant::Pcf8574 : ExpanderVariant::Pcf8574A;
    unsigned sda, scl, addr, mask;
    auto byte = [](Value v, std::optional<std::uint8_t>& result) {
        if (v.raw == "null") { result.reset(); return true; }
        unsigned n;
        if (!number(v, n) || n > 255) return false;
        result = static_cast<std::uint8_t>(n);
        return true;
    };
    if (!number(*root.get("release_ms"),s.release_ms) || !number(*root.get("settle_ms"),s.settle_ms) ||
        s.release_ms > s.maximum_delay_ms || s.settle_ms > s.maximum_delay_ms ||
        !number(*root.get("sda"),sda) || !number(*root.get("scl"),scl) ||
        !number(*root.get("address"),addr) || addr > 127 ||
        !number(*root.get("inversion_mask"),mask) || mask > 255 ||
        !byte(*root.get("idle"),e.idle) || !e.idle || !byte(*root.get("intermediate"),e.intermediate) ||
        root.get("labels")->type() != '[' || root.get("ranges")->type() != '[') return {};
    for (; e.pair < i2c_pairs.size(); ++e.pair)
        if (i2c_pairs[e.pair].sda == sda && i2c_pairs[e.pair].scl == scl) break;
    e.address = addr;
    e.inversion_mask = mask;
    for (auto v : root.get("labels")->elements(9)) {
        if (v.type() != '"' || e.labels.size() >= 8) return {};
        e.labels.push_back(v.string());
    }
    for (auto v : root.get("ranges")->elements(e.maximum_ranges + 1)) {
        if (e.ranges.size() >= e.maximum_ranges || !fields(v, {"name","channel","binary","low_hz","high_hz"}) ||
            v.get("name")->type() != '"') return {};
        auto& r = e.ranges.emplace_back();
        r.name = v.get("name")->string();
        if (!number(*v.get("low_hz"),r.low_hz) || !number(*v.get("high_hz"),r.high_hz) ||
            !byte(*v.get("channel"),r.channel) || !byte(*v.get("binary"),r.binary)) return {};
    }
    if (!validate_expander(e, {}).empty()) return {};
    return s;
}
} // namespace
std::optional<FilterSettings> parse_selector_document(std::string_view text) {
    using namespace execution::json;
    if (text.size() > FilterSettings::maximum_document_bytes) return {};
    const auto root = parse(text);
    if (!root || root->type() != '{') return {};
    const auto backend = root->get("backend");
    if (!backend || backend->type() != '"') return {};
    if (backend->string() == "gpio") return parse_gpio(text, true);
    if (backend->string() != "i2c") return {};
    return parse_expander(*root);
}
std::string filter_capabilities() {
    return std::string(network::control_descriptor("filter_selector"));
}
} // namespace wsprrypico::hardware
