// SPDX-License-Identifier: MIT
#include "history/enrollment.hpp"

#include "provisioning/local_access.hpp"
#include "runtime/json.hpp"
#include "runtime/sha256.hpp"

#include <algorithm>
#include <charconv>

namespace wsprrypico::history {
namespace json = execution::json;
namespace {

constexpr std::string_view contract = "wsprry-history-enrollment/1";
constexpr std::string_view status_path = "/api/usb/v1/history-enrollment/status";
constexpr std::string_view install_path = "/api/usb/v1/history-enrollment/install";
constexpr std::string_view retire_path = "/api/usb/v1/history-enrollment/retire";

std::string hex(std::span<const std::uint8_t> data) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string value;
    value.reserve(data.size() * 2);
    for (auto byte : data) {
        value.push_back(digits[byte >> 4]);
        value.push_back(digits[byte & 15]);
    }
    return value;
}
std::string hex(std::string_view data) {
    return hex(std::span(reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
}
std::string fixed(std::uint64_t number) {
    std::array<std::uint8_t, 8> bytes{};
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it) {
        *it = static_cast<std::uint8_t>(number);
        number >>= 8;
    }
    return hex(bytes);
}
bool nonzero(std::span<const std::uint8_t> bytes) {
    return std::any_of(bytes.begin(), bytes.end(), [](auto byte) { return byte != 0; });
}
bool field(const json::Value& value, std::span<std::uint8_t> bytes) {
    if (value.type() != '"' || value.raw.size() != 2 * bytes.size() + 2)
        return false;
    constexpr std::string_view digits = "0123456789abcdef";
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto first = digits.find(value.raw[2 * i + 1]);
        const auto second = digits.find(value.raw[2 * i + 2]);
        if (first == digits.npos || second == digits.npos)
            return false;
        bytes[i] = static_cast<std::uint8_t>(first << 4 | second);
    }
    return nonzero(bytes);
}
bool ipv4(std::string_view input, std::array<std::uint8_t, 4>& result) {
    for (unsigned i = 0; i < result.size(); ++i) {
        const auto dot = input.find('.');
        if ((dot == input.npos) != (i == result.size() - 1))
            return false;
        const auto octet = input.substr(0, dot);
        if (octet.empty() || octet.size() > 3 || (octet.size() > 1 && octet.front() == '0'))
            return false;
        unsigned part = 0;
        const auto end = octet.data() + octet.size();
        const auto parsed = std::from_chars(octet.data(), end, part);
        if (parsed.ec != std::errc{} || parsed.ptr != end || part > 255)
            return false;
        result[i] = static_cast<std::uint8_t>(part);
        if (dot != input.npos)
            input.remove_prefix(dot + 1);
    }
    return result[0] && result[0] != 127 && result[0] < 224 &&
           !(result[0] == 169 && result[1] == 254);
}
network::HttpResponse reply(unsigned status, std::string payload) {
    return {status, std::move(payload), "application/json", {}};
}
network::HttpResponse error(unsigned status, std::string_view name) {
    return reply(status, "[" + json::quote(contract) + "," + json::quote(name) + "]");
}
struct ScrubKey {
    Digest& key;
    ~ScrubKey() {
        volatile std::uint8_t* bytes = key.data();
        for (std::size_t i = 0; i < key.size(); ++i)
            bytes[i] = 0;
    }
};
} // namespace

bool UsbEnrollment::owns(std::string_view path) {
    return path == status_path || path == install_path || path == retire_path;
}

std::optional<Digest> UsbEnrollment::route_digest(const Digest& key, std::string_view profile,
                                                  std::string_view ssid, std::string_view credential) const {
    if ((profile != "factory" && profile != "field") || ssid.empty() || ssid.size() > 32 ||
        credential.size() > 64)
        return {};
    std::string data = "[" + json::quote(profile) + "," + json::quote(hex(ssid)) + "," +
                       json::quote(hex(credential)) + "]";
    Digest digest{};
    const bool signed_data = mac_(key, "wsprry-history-enrollment/1 station-profile", data, digest);
    volatile char* secret = data.data();
    for (std::size_t i = 0; i < data.size(); ++i)
        secret[i] = 0;
    return signed_data ? std::optional(digest) : std::nullopt;
}

network::HttpResponse UsbEnrollment::report(const Id& live_boot, bool live_generation,
                                            const Digest* challenge) {
    if (journal_.state() == BootJournal::State::Held)
        return error(503, "unavailable");
    const auto& record = journal_.record();
    const bool installed = record && !record->retiring && record->boot == live_boot && live_generation;
    const std::string_view state = !record ? "blank" : record->retiring ? "retiring" :
                                   installed ? "installed" : "held";
    auto value = "[" + json::quote(contract) + ",\"state\"," + json::quote(hex(pico_)) + "," +
                 json::quote(hex(live_boot)) + "," + json::quote(fixed(record ? record->revision : 0)) +
                 "," + json::quote(state) + ",";
    if (record) {
        const auto& e = record->enrollment;
        value += json::quote(hex(e.pi)) + "," + json::quote(hex(e.assignment)) + "," +
                 json::quote(std::to_string(e.epoch)) + "," + json::quote(hex(record->operation)) + ",";
    } else {
        value += "null,null,null,null,";
    }
    value += json::quote(fixed(record ? record->generation : 0)) + "," +
             (record ? json::quote(hex(record->boot)) : "null") + "," +
             (challenge ? json::quote(hex(*challenge)) : "null") + "," +
             (challenge ? json::quote(hex(nonce_->value)) : "null") + "]";
    Digest proof{};
    if (installed && challenge &&
        !mac_(record->enrollment.key, "wsprry-history-enrollment/1 installed", value, proof))
        return error(503, "unavailable");
    value.pop_back();
    value += "," + (installed && challenge ? json::quote(hex(proof)) : "null") + "]";
    return reply(200, std::move(value));
}

network::HttpResponse UsbEnrollment::handle(const network::HttpRequest& request,
                                             std::uint64_t connection, const Id& live_boot,
                                             bool live_generation, bool mutation_permitted,
                                             std::string_view profile, std::string_view ssid,
                                             std::string_view credential) {
    const auto match = request.headers.find("if-match");
    if (request.method != "POST" || !owns(request.path) || request.body.size() > 512 ||
        (match != request.headers.end() && !match->second.empty()) ||
        request.body.find_first_of(" \\\t\r\n") != std::string::npos)
        return error(400, "invalid");
    const auto value = json::parse_array(request.body, 1);
    if (!value || value->type() != '[')
        return error(400, "invalid");
    const auto fields = value->elements(16);
    const bool status = request.path == status_path;
    const bool install = request.path == install_path;
    const auto kind = status ? "status" : install ? "install" : "retire";
    const std::size_t count = status ? 5 : install ? 15 : 10;
    Id pico{}, boot{};
    if (fields.size() != count || fields[0].string() != contract || fields[1].string() != kind ||
        !field(fields[2], pico) || !field(fields[3], boot))
        return error(400, "invalid");
    if (pico != pico_ || boot != live_boot)
        return error(403, "refused");
    if (journal_.state() == BootJournal::State::Held)
        return error(503, "unavailable");
    const auto revision = journal_.record() ? journal_.record()->revision : 0;
    if (status) {
        invalidate();
        Digest challenge{}, device_nonce{};
        if (!field(fields[4], challenge))
            return error(400, "invalid");
        if (!random_.fill(device_nonce) || !nonzero(device_nonce))
            return error(503, "unavailable");
        nonce_ = Nonce{device_nonce, live_boot, connection, revision};
        return report(live_boot, live_generation, &challenge);
    }

    const auto expected = fields[4].string();
    std::array<std::uint8_t, 8> revision_bytes{};
    Digest nonce{};
    Id operation{};
    Enrollment binding;
    ScrubKey clear{binding.key};
    std::uint64_t epoch = 0;
    if (fields[4].type() != '"' || !parse_hex(expected, revision_bytes) || !field(fields[5], nonce) ||
        !field(fields[6], operation) || !field(fields[7], binding.pi) ||
        !field(fields[8], binding.assignment) || !json::decimal(fields[9], epoch, true) ||
        epoch > UINT32_MAX)
        return error(400, "invalid");
    binding.epoch = static_cast<std::uint32_t>(epoch);
    if (install) {
        const auto port = fields[12].integer();
        if (!field(fields[10], binding.key) || !ipv4(fields[11].string(), binding.receiver) ||
            fields[12].raw != std::to_string(port) || port <= 0 || port > 65535 ||
            fields[13].string() != profile || fields[14].string() != hex(ssid))
            return error(400, "invalid");
        binding.port = static_cast<std::uint16_t>(port);
        const auto digest = route_digest(binding.key, profile, ssid, credential);
        if (!digest)
            return error(503, "unavailable");
        binding.route = *digest;
    }
    if (!nonce_ || nonce_->connection != connection || nonce_->boot != live_boot ||
        nonce_->revision != revision || nonce_->value != nonce)
        return error(409, "conflict");
    invalidate();

    // The nonce is single-use, but excluded from idempotent operation identity.
    const auto nonce_start = request.body.find(",\"" + fields[5].string() + "\",");
    if (nonce_start == request.body.npos)
        return error(400, "invalid");
    execution::Sha256 sha;
    const std::string_view body(request.body);
    const auto add = [&sha](std::string_view part) {
        sha.update(std::span(reinterpret_cast<const std::uint8_t*>(part.data()), part.size()));
    };
    add(body.substr(0, nonce_start + 1));
    add("null");
    add(body.substr(nonce_start + 67));
    const auto request_digest = sha.finish();
    const auto& current = journal_.record();
    if (current && current->retiring && !install && expected == fixed(revision) &&
        current->operation == operation && current->enrollment.pi == binding.pi &&
        current->enrollment.assignment == binding.assignment && current->enrollment.epoch == binding.epoch) {
        if (!mutation_permitted)
            return error(409, "conflict");
        return journal_.resume_retirement() ? report(live_boot, false, nullptr) : error(503, "unavailable");
    }
    if (current && current->operation == operation) {
        if (current->request != request_digest)
            return error(409, "conflict");
        if (install)
            return report(live_boot, live_generation, nullptr);
        if (!mutation_permitted)
            return error(409, "conflict");
        return journal_.resume_retirement() ? report(live_boot, false, nullptr) : error(503, "unavailable");
    }
    if (expected != fixed(revision) || !mutation_permitted)
        return error(409, "conflict");
    if (!install && (!current || current->enrollment.pi != binding.pi ||
                        current->enrollment.assignment != binding.assignment ||
                        current->enrollment.epoch != binding.epoch))
        return error(403, "refused");
    if (install && current && (current->retiring || current->enrollment.pi != binding.pi ||
                                  current->enrollment.assignment != binding.assignment ||
                                  current->enrollment.epoch == UINT32_MAX ||
                                  binding.epoch != current->enrollment.epoch + 1))
        return error(409, "conflict");
    if (install ? !journal_.install(binding, boot, operation, request_digest)
                : !journal_.retire(operation, request_digest))
        return error(503, "unavailable");
    return report(live_boot, install, nullptr);
}

} // namespace wsprrypico::history
