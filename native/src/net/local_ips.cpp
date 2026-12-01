#include "net/local_ips.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <vector>

#include "core/paths.h"

namespace cts4p::net {
namespace {

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool contains_icase(const std::string& hay, const char* needle) {
    return to_lower_ascii(hay).find(needle) != std::string::npos;
}

bool is_rfc1918(uint8_t a, uint8_t b) {
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
}

bool is_cgnat(uint8_t a, uint8_t b) { return a == 100 && b >= 64 && b <= 127; }

void classify(const uint8_t oct[4], const std::string& info, ULONG if_type, LocalAddress& out) {
    if (contains_icase(info, "radmin") || oct[0] == 26) {
        out.label = "Radmin VPN";
        out.is_vpn = true;
        out.priority = 0;
    } else if (contains_icase(info, "tailscale") || is_cgnat(oct[0], oct[1])) {
        out.label = "Tailscale";
        out.is_vpn = true;
        out.priority = 1;
    } else if (contains_icase(info, "zerotier")) {
        out.label = "ZeroTier";
        out.is_vpn = true;
        out.priority = 2;
    } else if (contains_icase(info, "hamachi") || oct[0] == 25) {
        out.label = "Hamachi";
        out.is_vpn = true;
        out.priority = 3;
    } else if (if_type == IF_TYPE_TUNNEL || contains_icase(info, "vpn") || contains_icase(info, "wireguard") ||
               contains_icase(info, "wintun") || contains_icase(info, "openvpn") || contains_icase(info, "tap-windows")) {
        out.label = "VPN";
        out.is_vpn = true;
        out.priority = 4;
    } else if (is_rfc1918(oct[0], oct[1])) {
        out.label = "Rede local (LAN)";
        out.is_vpn = false;
        out.priority = 5;
    } else {
        out.label = "Outro IP";
        out.is_vpn = false;
        out.priority = 6;
    }
}

}  // namespace

std::vector<LocalAddress> list_local_ipv4() {
    std::vector<LocalAddress> result;
    ULONG size = 16 * 1024;
    std::vector<std::byte> buf(size);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return result;

    for (auto* aa = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); aa != nullptr; aa = aa->Next) {
        if (aa->OperStatus != IfOperStatusUp) continue;
        if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

        const std::string friendly = aa->FriendlyName ? paths::to_utf8(aa->FriendlyName) : "";
        const std::string desc = aa->Description ? paths::to_utf8(aa->Description) : "";
        const std::string combined = friendly + " " + desc;
        // Skip virtual switch / WSL / Docker internal adapters unless explicitly VPN.
        const bool internal_vm = contains_icase(combined, "vEthernet") || contains_icase(combined, "WSL") ||
                                 contains_icase(combined, "Hyper-V") || contains_icase(combined, "VirtualBox") ||
                                 contains_icase(combined, "VMware");

        for (auto* ua = aa->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
            const uint8_t* b = reinterpret_cast<const uint8_t*>(&sin->sin_addr);
            if (b[0] == 127 || b[0] == 0) continue;                   // loopback / unspecified
            if (b[0] == 169 && b[1] == 254) continue;                 // APIPA link-local
            char ip_buf[INET_ADDRSTRLEN]{};
            if (!inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf))) continue;

            LocalAddress entry;
            entry.ip = ip_buf;
            entry.adapter = !friendly.empty() ? friendly : desc;
            classify(b, combined, aa->IfType, entry);
            if (internal_vm && !entry.is_vpn) entry.priority = 9;
            result.push_back(std::move(entry));
        }
    }
    std::stable_sort(result.begin(), result.end(), [](const LocalAddress& a, const LocalAddress& b) {
        if (a.priority != b.priority) return a.priority < b.priority;
        return a.ip < b.ip;
    });
    return result;
}

}  // namespace cts4p::net
