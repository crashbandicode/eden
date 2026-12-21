// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/nat_probe.h"

#include <algorithm>
#include <string_view>

namespace Network::P2P {

namespace {

/// Minimal bencode reader: enough to walk a dictionary and skip any value.
class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> data_) : data{data_} {}

    bool AtEnd() const {
        return pos >= data.size();
    }
    std::uint8_t Peek() const {
        return pos < data.size() ? data[pos] : 0;
    }
    bool Consume(std::uint8_t c) {
        if (Peek() != c) {
            return false;
        }
        ++pos;
        return true;
    }

    /// Reads "<len>:<bytes>".
    std::optional<std::span<const std::uint8_t>> String() {
        std::size_t len = 0;
        std::size_t digits = 0;
        while (pos < data.size() && data[pos] >= '0' && data[pos] <= '9') {
            len = len * 10 + (data[pos] - '0');
            ++pos;
            if (++digits > 6) {
                return std::nullopt;
            }
        }
        if (digits == 0 || !Consume(':') || data.size() - pos < len) {
            return std::nullopt;
        }
        const auto out = data.subspan(pos, len);
        pos += len;
        return out;
    }

    bool Skip(int depth = 0) {
        if (depth > 16 || AtEnd()) {
            return false;
        }
        const std::uint8_t c = Peek();
        if (c == 'i') {
            ++pos;
            while (pos < data.size() && data[pos] != 'e') {
                ++pos;
            }
            return Consume('e');
        }
        if (c == 'l' || c == 'd') {
            ++pos;
            while (!AtEnd() && Peek() != 'e') {
                if (c == 'd' && !String()) {
                    return false;
                }
                if (!Skip(depth + 1)) {
                    return false;
                }
            }
            return Consume('e');
        }
        return String().has_value();
    }

private:
    std::span<const std::uint8_t> data;
    std::size_t pos = 0;
};

} // namespace

std::optional<KrpcMeta> ParseKrpcMeta(std::span<const std::uint8_t> message) {
    Reader reader{message};
    if (!reader.Consume('d')) {
        return std::nullopt;
    }
    KrpcMeta meta;
    while (!reader.AtEnd() && reader.Peek() != 'e') {
        const auto key = reader.String();
        if (!key) {
            return std::nullopt;
        }
        const std::string_view name(reinterpret_cast<const char*>(key->data()), key->size());
        const bool is_string = reader.Peek() >= '0' && reader.Peek() <= '9';
        if (is_string && (name == "ip" || name == "t" || name == "y")) {
            const auto value = reader.String();
            if (!value) {
                return std::nullopt;
            }
            const auto& v = *value;
            if (name == "ip" && v.size() == 6) { // 18 bytes would be IPv6: ignored
                Endpoint ep;
                ep.ip = (std::uint32_t{v[0]} << 24) | (std::uint32_t{v[1]} << 16) |
                        (std::uint32_t{v[2]} << 8) | std::uint32_t{v[3]};
                ep.port = static_cast<std::uint16_t>((v[4] << 8) | v[5]);
                if (ep.IsValid()) {
                    meta.ip = ep;
                }
            } else if (name == "t" && v.size() <= meta.tid.size()) {
                std::copy(v.begin(), v.end(), meta.tid.begin());
                meta.tid_size = static_cast<std::uint8_t>(v.size());
            } else if (name == "y" && v.size() == 1) {
                meta.type = static_cast<char>(v[0]);
            }
            continue;
        }
        if (!reader.Skip()) {
            return std::nullopt;
        }
    }
    if (!reader.Consume('e')) {
        return std::nullopt;
    }
    return meta;
}

std::optional<KrpcDetail> ParseKrpcDetail(std::span<const std::uint8_t> message) {
    const auto meta = ParseKrpcMeta(message);
    if (!meta) {
        return std::nullopt;
    }
    KrpcDetail out;
    out.meta = *meta;
    const auto name_of = [](std::span<const std::uint8_t> s) {
        return std::string_view(reinterpret_cast<const char*>(s.data()), s.size());
    };
    Reader reader{message};
    reader.Consume('d');
    while (!reader.AtEnd() && reader.Peek() != 'e') {
        const auto key = reader.String();
        if (!key) {
            return std::nullopt;
        }
        const auto name = name_of(*key);
        if (name == "q" && reader.Peek() >= '0' && reader.Peek() <= '9') {
            const auto v = reader.String();
            if (!v || v->size() > 32) {
                return std::nullopt;
            }
            out.query = std::string(name_of(*v));
            continue;
        }
        if ((name == "a" || name == "r") && reader.Peek() == 'd') {
            reader.Consume('d');
            while (!reader.AtEnd() && reader.Peek() != 'e') {
                const auto inner = reader.String();
                if (!inner) {
                    return std::nullopt;
                }
                const auto iname = name_of(*inner);
                if (iname == "info_hash" && reader.Peek() >= '0' && reader.Peek() <= '9') {
                    const auto v = reader.String();
                    if (!v) {
                        return std::nullopt;
                    }
                    if (v->size() == 20) {
                        Id20 id;
                        std::copy(v->begin(), v->end(), id.begin());
                        out.info_hash = id;
                    }
                    continue;
                }
                if (iname == "values" && reader.Peek() == 'l') {
                    reader.Consume('l');
                    while (!reader.AtEnd() && reader.Peek() != 'e') {
                        const auto v = reader.String();
                        if (!v) {
                            return std::nullopt;
                        }
                        if (v->size() == 6 && out.values.size() < 256) {
                            const auto& b = *v;
                            out.values.push_back(
                                {(std::uint32_t{b[0]} << 24) | (std::uint32_t{b[1]} << 16) |
                                     (std::uint32_t{b[2]} << 8) | std::uint32_t{b[3]},
                                 static_cast<std::uint16_t>((b[4] << 8) | b[5])});
                        }
                    }
                    if (!reader.Consume('e')) {
                        return std::nullopt;
                    }
                    continue;
                }
                if (iname == "token" && reader.Peek() >= '0' && reader.Peek() <= '9') {
                    const auto v = reader.String();
                    if (!v) {
                        return std::nullopt;
                    }
                    out.token_size = static_cast<int>(v->size());
                    continue;
                }
                if (iname == "nodes") {
                    out.has_nodes = true;
                }
                if (!reader.Skip()) {
                    return std::nullopt;
                }
            }
            if (!reader.Consume('e')) {
                return std::nullopt;
            }
            continue;
        }
        if (!reader.Skip()) {
            return std::nullopt;
        }
    }
    return out;
}

std::optional<Endpoint> ParseBep42Ip(std::span<const std::uint8_t> message) {
    const auto meta = ParseKrpcMeta(message);
    return meta ? meta->ip : std::nullopt;
}

void NatObserver::AddSample(const Endpoint& node, const Endpoint& observed) {
    if (samples.size() >= MaxSamples ||
        std::any_of(samples.begin(), samples.end(),
                    [&](const Sample& s) { return s.node == node; })) {
        return;
    }
    samples.push_back({node, observed});
}

namespace {
/// Most common value and its count.
template <typename Key>
std::pair<Key, std::size_t> Mode(const std::vector<Key>& values) {
    std::pair<Key, std::size_t> best{};
    for (const auto& v : values) {
        const auto n = static_cast<std::size_t>(std::count(values.begin(), values.end(), v));
        if (n > best.second) {
            best = {v, n};
        }
    }
    return best;
}

/// At least two thirds agree. A single node reporting a wrong address must not decide the class.
bool Agrees(std::size_t count, std::size_t total) {
    return count * 3 >= total * 2;
}
} // namespace

NatClass NatObserver::Classify(std::size_t min_nodes) const {
    if (samples.size() < min_nodes) {
        return NatClass::Unknown;
    }
    std::vector<Endpoint> endpoints;
    std::vector<std::uint32_t> ips;
    for (const auto& s : samples) {
        endpoints.push_back(s.observed);
        ips.push_back(s.observed.ip);
    }
    if (Agrees(Mode(endpoints).second, samples.size())) {
        return NatClass::EndpointIndependent;
    }
    if (Agrees(Mode(ips).second, samples.size())) {
        return NatClass::EndpointDependent;
    }
    return NatClass::Inconsistent;
}

std::optional<Endpoint> NatObserver::PublicEndpoint(std::size_t min_nodes) const {
    if (Classify(min_nodes) != NatClass::EndpointIndependent) {
        return std::nullopt;
    }
    std::vector<Endpoint> endpoints;
    for (const auto& s : samples) {
        endpoints.push_back(s.observed);
    }
    return Mode(endpoints).first;
}

} // namespace Network::P2P
