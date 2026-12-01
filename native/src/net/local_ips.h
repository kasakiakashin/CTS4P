#pragma once
// Enumerates active IPv4 addresses on this machine and tags known VPN/LAN
// adapters (Radmin VPN, Tailscale, ZeroTier, Hamachi, LAN) so a Direct-mode
// host can copy the right IP with one click.

#include <string>
#include <vector>

namespace cts4p::net {

struct LocalAddress {
    std::string ip;
    std::string label;    // e.g. "Radmin VPN", "Tailscale", "Rede local (LAN)"
    std::string adapter;  // Windows friendly name / description
    bool is_vpn = false;
    int priority = 10;    // lower sorts first
};

// Returns active, non-loopback, non-link-local IPv4 addresses sorted with VPNs first.
std::vector<LocalAddress> list_local_ipv4();

}  // namespace cts4p::net
