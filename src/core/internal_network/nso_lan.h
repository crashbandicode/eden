// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
import common.types;
import network;

namespace Network::NsoLan {

// A process-local test fixture. Configuration is read once, before the first guest request.
// No credentials or token material are stored in this file.
struct PortRedirect {
    IPv4Address address;
    u16 from;
    u16 to;
    std::optional<IPv4Address> target_address;
};

struct AutomaticTransport {
    std::string control_socket;
    std::string datagram_socket;
    IPv4Address instance_address;
};

struct Configuration {
    u64 account_id;
    std::map<std::string, std::string, std::less<>> dns;
    std::vector<IPv4Address> allowed_ips;
    std::vector<PortRedirect> ports;
    std::optional<AutomaticTransport> automatic_transport;
};

bool IsRequested();
const std::optional<Configuration>& GetConfiguration();
std::optional<Configuration> ParseConfiguration(std::string_view text);
// Publish once before starting the guest. The object remains immutable for this process.
// Explicit legacy fixture configuration takes precedence and cannot be overwritten.
bool InstallAutomaticConfiguration(std::string_view text, std::string_view expected_directory);
const AutomaticTransport* GetAutomaticTransport();
std::optional<std::string> ResolveHost(std::string_view host);
// Expand only the fixture's explicitly mapped NSD environment template; otherwise preserve input.
std::string ResolveServiceName(std::string_view service_name);

// Loopback, RFC 1918 private and link-local IPv4: this machine and devices on its local network.
constexpr bool IsLocalNetworkAddress(const IPv4Address& ip) {
    return ip[0] == 127 || ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) ||
           (ip[0] == 192 && ip[1] == 168) || (ip[0] == 169 && ip[1] == 254);
}
// Automatic LAN Online: guest listeners accept this machine and other local-network devices
// (for example a Switch); public peers and LAN Online's logical 10.253/10.254 ranges are refused.
// An explicit fixture accepts only its routed peers; disabled mode accepts everyone.
bool AllowsAcceptedPeer(const SockAddrIn& peer);
// Automatic mode reports a virtual 10.253.x.y address to the guest, which the host does not own.
// A TCP bind to it becomes a wildcard host bind; every other address is unchanged.
SockAddrIn BindAddress(SockAddrIn address, bool connection_based);

// User-listed outside destinations the guest may reach while LAN Online is on.
// Entries: "host", "host:443", "host:8000-8100", "*.example.com" (subdomains only) or an
// IPv4 literal, separated by whitespace, commas or semicolons. No port means any port.
struct ExtraDestination {
    std::string host; // normalized, without the "*." prefix
    bool subdomains;
    u16 first_port; // 0 = any port
    u16 last_port;
};
// Invalid entries are skipped; when `rejected` is given they are appended to it.
std::vector<ExtraDestination> ParseExtraDestinations(std::string_view text,
                                                     std::vector<std::string>* rejected = nullptr);
// Reads Settings::values.lan_online_extra_destinations on every call, so edits apply at once.
std::vector<ExtraDestination> GetExtraDestinations();
// Whether the guest may resolve this name through the host resolver (any listed port).
bool IsExtraDestinationHost(std::string_view host);
// Remember the IPv4 addresses a listed name resolved to, so connects to them can be routed.
void RememberExtraDestination(std::string_view host, std::span<const IPv4Address> addresses);
// Whether a destination is a listed literal address, or an address a listed name resolved to,
// on an allowed port. Removing the name from the setting revokes its remembered addresses.
bool AllowsExtraDestination(const SockAddrIn& address);

// A requested but invalid fixture denies traffic. Disabled mode returns the input unchanged.
std::optional<SockAddrIn> RouteDestination(SockAddrIn address, bool datagram = false);

} // namespace Network::NsoLan
