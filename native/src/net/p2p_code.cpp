#include "net/p2p_code.h"

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <utility>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

#include <nlohmann/json.hpp>

#include "sync/compress.h"

namespace cts4p::net::p2p_code {
namespace {

using json = nlohmann::json;

constexpr const char* kOfferPrefix = "CTS4P-O1-";
constexpr const char* kAnswerPrefix = "CTS4P-A1-";
// v2: only the fields WebRTC needs (ICE credentials, DTLS fingerprint, candidates) in binary;
// the SDP is rebuilt on the other side. Much shorter. Anything unusual falls back to v1.
constexpr const char* kOfferPrefix2 = "CTS4P-O2-";
constexpr const char* kAnswerPrefix2 = "CTS4P-A2-";
constexpr size_t kMaxRawSdpJson = 64 * 1024;

constexpr char kB64Url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string b64url_encode(const std::vector<std::byte>& in) {
    std::string out;
    out.reserve((in.size() * 4 + 2) / 3);
    size_t i = 0;
    while (i + 3 <= in.size()) {
        const uint32_t v = (static_cast<uint32_t>(std::to_integer<uint8_t>(in[i])) << 16) |
                           (static_cast<uint32_t>(std::to_integer<uint8_t>(in[i + 1])) << 8) |
                           static_cast<uint32_t>(std::to_integer<uint8_t>(in[i + 2]));
        out.push_back(kB64Url[(v >> 18) & 63]);
        out.push_back(kB64Url[(v >> 12) & 63]);
        out.push_back(kB64Url[(v >> 6) & 63]);
        out.push_back(kB64Url[v & 63]);
        i += 3;
    }
    const size_t rem = in.size() - i;
    if (rem == 1) {
        const uint32_t v = static_cast<uint32_t>(std::to_integer<uint8_t>(in[i])) << 16;
        out.push_back(kB64Url[(v >> 18) & 63]);
        out.push_back(kB64Url[(v >> 12) & 63]);
    } else if (rem == 2) {
        const uint32_t v = (static_cast<uint32_t>(std::to_integer<uint8_t>(in[i])) << 16) |
                           (static_cast<uint32_t>(std::to_integer<uint8_t>(in[i + 1])) << 8);
        out.push_back(kB64Url[(v >> 18) & 63]);
        out.push_back(kB64Url[(v >> 12) & 63]);
        out.push_back(kB64Url[(v >> 6) & 63]);
    }
    return out;
}

std::optional<std::vector<std::byte>> b64url_decode(const std::string& in) {
    static const std::array<int8_t, 256> kDec = [] {
        std::array<int8_t, 256> t{};
        t.fill(-1);
        for (int8_t i = 0; i < 64; ++i) t[static_cast<uint8_t>(kB64Url[i])] = i;
        t[static_cast<uint8_t>('+')] = 62;
        t[static_cast<uint8_t>('/')] = 63;
        return t;
    }();
    std::vector<std::byte> out;
    out.reserve((in.size() * 3) / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
        if (c == '=') break;
        const int8_t v = kDec[c];
        if (v < 0) return std::nullopt;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::byte>((acc >> bits) & 0xFFu));
        }
    }
    return out;
}

std::string strip_whitespace(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (!std::isspace(c)) out.push_back(static_cast<char>(c));
    }
    return out;
}

// ---------------------------------------------------------------- v2 compact SDP
struct Cand {
    std::string foundation;
    uint8_t component = 1;
    uint32_t priority = 0;
    std::vector<uint8_t> addr;  // 4 or 16 bytes
    uint16_t port = 0;
    uint8_t type = 0;           // 0 host, 1 srflx, 2 prflx, 3 relay
    bool has_raddr = false;
    std::vector<uint8_t> raddr;
    uint16_t rport = 0;
};

const char* const kCandTypes[] = {"host", "srflx", "prflx", "relay"};
const char* const kSetups[] = {"actpass", "active", "passive"};

bool parse_ip(const std::string& text, std::vector<uint8_t>& out) {
    in_addr a4{};
    in6_addr a6{};
    if (inet_pton(AF_INET, text.c_str(), &a4) == 1) {
        const auto* p = reinterpret_cast<const uint8_t*>(&a4);
        out.assign(p, p + 4);
        return true;
    }
    if (inet_pton(AF_INET6, text.c_str(), &a6) == 1) {
        const auto* p = reinterpret_cast<const uint8_t*>(&a6);
        out.assign(p, p + 16);
        return true;
    }
    return false;  // e.g. mDNS ".local" names: v1 handles them
}

std::string ip_text(const std::vector<uint8_t>& a) {
    char buf[INET6_ADDRSTRLEN] = {};
    if (a.size() == 4) inet_ntop(AF_INET, a.data(), buf, sizeof(buf));
    else if (a.size() == 16) inet_ntop(AF_INET6, a.data(), buf, sizeof(buf));
    return buf;
}

bool parse_uint(const std::string& s, uint64_t max, uint64_t& out) {
    if (s.empty() || s.size() > 20) return false;
    uint64_t v = 0;
    for (char ch : s) {
        if (ch < '0' || ch > '9') return false;
        v = v * 10 + static_cast<uint64_t>(ch - '0');
        if (v > max) return false;
    }
    out = v;
    return true;
}

bool parse_candidate(const std::string& value, Cand& c) {
    // foundation component transport priority address port typ type [raddr X rport Y]
    std::istringstream in(value);
    std::string component, transport, priority, address, port, typ, type;
    if (!(in >> c.foundation >> component >> transport >> priority >> address >> port >> typ >> type)) return false;
    uint64_t comp = 0, prio = 0, prt = 0;
    if (typ != "typ" || (transport != "UDP" && transport != "udp") || !parse_uint(component, 255, comp) || comp == 0 ||
        !parse_uint(priority, 0xFFFFFFFFull, prio) || !parse_uint(port, 0xFFFF, prt) || c.foundation.size() > 255 ||
        !parse_ip(address, c.addr))
        return false;
    c.component = static_cast<uint8_t>(comp);
    c.priority = static_cast<uint32_t>(prio);
    c.port = static_cast<uint16_t>(prt);
    bool known = false;
    for (uint8_t i = 0; i < 4; ++i) {
        if (type == kCandTypes[i]) {
            c.type = i;
            known = true;
        }
    }
    if (!known) return false;
    std::string key;
    while (in >> key) {
        std::string val;
        if (!(in >> val)) return false;
        if (key == "raddr") {
            if (!parse_ip(val, c.raddr)) return false;
            c.has_raddr = true;
        } else if (key == "rport") {
            uint64_t rp = 0;
            if (!parse_uint(val, 0xFFFF, rp)) return false;
            c.rport = static_cast<uint16_t>(rp);
        } else {
            return false;  // extension we don't carry (tcptype, generation...): use v1
        }
    }
    return true;
}

struct Writer {
    std::vector<std::byte> b;
    void u8(uint32_t v) { b.push_back(static_cast<std::byte>(v & 0xFF)); }
    void u16(uint32_t v) {
        u8(v >> 8);
        u8(v);
    }
    void u32(uint32_t v) {
        u16(v >> 16);
        u16(v);
    }
    void bytes(const std::vector<uint8_t>& v) {
        for (auto x : v) u8(x);
    }
    void str(const std::string& s) {
        u8(static_cast<uint32_t>(s.size()));
        for (char ch : s) u8(static_cast<uint8_t>(ch));
    }
};

struct Reader {
    const std::vector<std::byte>& b;
    size_t i = 0;
    bool ok = true;
    uint32_t u8() {
        if (i >= b.size()) {
            ok = false;
            return 0;
        }
        return std::to_integer<uint32_t>(b[i++]);
    }
    uint32_t u16() {
        const uint32_t h = u8();
        return (h << 8) | u8();
    }
    uint32_t u32() {
        const uint32_t h = u16();
        return (h << 16) | u16();
    }
    std::vector<uint8_t> bytes(size_t n) {
        std::vector<uint8_t> v;
        for (size_t k = 0; k < n && ok; ++k) v.push_back(static_cast<uint8_t>(u8()));
        return v;
    }
    std::string str() {
        const uint32_t n = u8();
        std::string s;
        for (uint32_t k = 0; k < n && ok; ++k) s.push_back(static_cast<char>(u8()));
        return s;
    }
};

bool starts(const std::string& line, const char* prefix, std::string& value) {
    const size_t n = std::char_traits<char>::length(prefix);
    if (line.compare(0, n, prefix) != 0) return false;
    value = line.substr(n);
    return true;
}

std::optional<std::vector<std::byte>> compact_sdp(const Packet& packet) {
    std::string ufrag, pwd, setup, mid = "0";
    std::vector<uint8_t> fingerprint;
    uint64_t sctp_port = 5000, max_msg = 65536;
    std::vector<Cand> cands;
    bool end_of_candidates = false, has_app = false;
    std::istringstream in(packet.sdp);
    std::string line, v;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (starts(line, "a=ice-ufrag:", v)) ufrag = v;
        else if (starts(line, "a=ice-pwd:", v)) pwd = v;
        else if (starts(line, "a=setup:", v)) setup = v;
        else if (starts(line, "a=mid:", v)) mid = v;
        else if (starts(line, "a=sctp-port:", v)) {
            if (!parse_uint(v, 0xFFFF, sctp_port)) return std::nullopt;
        } else if (starts(line, "a=max-message-size:", v)) {
            if (!parse_uint(v, 0xFFFFFFFFull, max_msg)) return std::nullopt;
        } else if (starts(line, "a=fingerprint:sha-256 ", v)) {
            for (size_t k = 0; k + 1 < v.size(); k += 3) {
                const auto hexval = [](char ch) -> int {
                    if (ch >= '0' && ch <= '9') return ch - '0';
                    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                    return -1;
                };
                const int hi = hexval(v[k]), lo = hexval(v[k + 1]);
                if (hi < 0 || lo < 0) return std::nullopt;
                fingerprint.push_back(static_cast<uint8_t>(hi * 16 + lo));
            }
        } else if (starts(line, "a=candidate:", v)) {
            Cand c;
            if (!parse_candidate(v, c)) return std::nullopt;
            cands.push_back(std::move(c));
        } else if (line == "a=end-of-candidates") {
            end_of_candidates = true;
        } else if (line.rfind("m=application ", 0) == 0) {
            if (has_app) return std::nullopt;  // more than one section: not ours
            has_app = true;
        } else if (line.rfind("m=", 0) == 0 || line.rfind("a=fingerprint:", 0) == 0) {
            return std::nullopt;  // audio/video or another hash algorithm
        }
    }
    uint8_t setup_id = 255;
    for (uint8_t k = 0; k < 3; ++k)
        if (setup == kSetups[k]) setup_id = k;
    if (!has_app || ufrag.empty() || pwd.empty() || fingerprint.size() != 32 || setup_id == 255 || cands.size() > 255 ||
        ufrag.size() > 255 || pwd.size() > 255 || mid.size() > 255)
        return std::nullopt;
    Writer w;
    w.u8(2);
    w.str(packet.name.substr(0, 255));
    w.str(ufrag);
    w.str(pwd);
    w.bytes(fingerprint);
    w.u8(setup_id | (end_of_candidates ? 0x80u : 0u));
    w.str(mid);
    w.u16(static_cast<uint32_t>(sctp_port));
    w.u32(static_cast<uint32_t>(max_msg));
    w.u8(static_cast<uint32_t>(cands.size()));
    for (const auto& c : cands) {
        w.str(c.foundation);
        w.u8(c.component);
        w.u32(c.priority);
        w.u8(c.type | (c.addr.size() == 16 ? 0x10u : 0u) | (c.has_raddr ? 0x20u : 0u) | (c.raddr.size() == 16 ? 0x40u : 0u));
        w.bytes(c.addr);
        w.u16(c.port);
        if (c.has_raddr) {
            w.bytes(c.raddr);
            w.u16(c.rport);
        }
    }
    return w.b;
}

std::optional<Packet> expand_sdp(const std::vector<std::byte>& data, const std::string& type) {
    Reader r{data};
    if (r.u8() != 2) return std::nullopt;
    Packet p;
    p.type = type;
    p.name = r.str();
    const std::string ufrag = r.str();
    const std::string pwd = r.str();
    const auto fp = r.bytes(32);
    const uint32_t setup_flags = r.u8();
    const std::string mid = r.str();
    const uint32_t sctp_port = r.u16();
    const uint32_t max_msg = r.u32();
    const uint32_t n = r.u8();
    if (!r.ok || (setup_flags & 0x7F) > 2) return std::nullopt;
    std::ostringstream o;
    o << "v=0\r\no=rtc 0 0 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE " << mid << "\r\n";
    o << "a=ice-options:ice2,trickle\r\n";
    o << "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\n";
    o << "a=mid:" << mid << "\r\na=sendrecv\r\n";
    o << "a=ice-ufrag:" << ufrag << "\r\na=ice-pwd:" << pwd << "\r\n";
    o << "a=fingerprint:sha-256 ";
    static const char* hex = "0123456789ABCDEF";
    for (size_t k = 0; k < fp.size(); ++k) o << (k ? ":" : "") << hex[fp[k] >> 4] << hex[fp[k] & 15];
    o << "\r\na=setup:" << kSetups[setup_flags & 0x7F] << "\r\n";
    o << "a=sctp-port:" << sctp_port << "\r\na=max-message-size:" << max_msg << "\r\n";
    for (uint32_t k = 0; k < n && r.ok; ++k) {
        const std::string foundation = r.str();
        const uint32_t component = r.u8();
        const uint32_t priority = r.u32();
        const uint32_t flags = r.u8();
        const auto addr = r.bytes((flags & 0x10) ? 16 : 4);
        const uint32_t port = r.u16();
        if ((flags & 0x0F) > 3) return std::nullopt;
        o << "a=candidate:" << foundation << ' ' << component << " UDP " << priority << ' ' << ip_text(addr) << ' ' << port
          << " typ " << kCandTypes[flags & 0x0F];
        if (flags & 0x20) {
            const auto raddr = r.bytes((flags & 0x40) ? 16 : 4);
            const uint32_t rport = r.u16();
            o << " raddr " << ip_text(raddr) << " rport " << rport;
        }
        o << "\r\n";
    }
    if (!r.ok || r.i != data.size()) return std::nullopt;
    if (setup_flags & 0x80) o << "a=end-of-candidates\r\n";
    p.sdp = o.str();
    return p;
}

}  // namespace

std::string encode(const Packet& packet) {
    if (auto compact = compact_sdp(packet)) {
        const char* prefix2 = packet.type == "answer" ? kAnswerPrefix2 : kOfferPrefix2;
        return std::string(prefix2) + b64url_encode(*compact);
    }
    const json j{{"t", packet.type}, {"s", packet.sdp}, {"n", packet.name}};
    const std::string text = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    const auto comp = sync::zstd_compress(std::as_bytes(std::span(text.data(), text.size())), 9);
    if (comp.empty()) return {};
    const char* prefix = packet.type == "answer" ? kAnswerPrefix : kOfferPrefix;
    return std::string(prefix) + b64url_encode(comp);
}

std::optional<Packet> decode(const std::string& raw, std::string& error) {
    const std::string clean = strip_whitespace(raw);
    for (const auto& [prefix2, type2] : {std::pair{kOfferPrefix2, "offer"}, std::pair{kAnswerPrefix2, "answer"}}) {
        if (!clean.starts_with(prefix2)) continue;
        auto data = b64url_decode(clean.substr(std::char_traits<char>::length(prefix2)));
        std::optional<Packet> packet = data ? expand_sdp(*data, type2) : std::nullopt;
        if (!packet) error = "Código P2P incompleto ou corrompido (verifique se copiou inteiro).";
        return packet;
    }
    std::string expected_type;
    std::string body;
    if (clean.starts_with(kOfferPrefix)) {
        expected_type = "offer";
        body = clean.substr(std::char_traits<char>::length(kOfferPrefix));
    } else if (clean.starts_with(kAnswerPrefix)) {
        expected_type = "answer";
        body = clean.substr(std::char_traits<char>::length(kAnswerPrefix));
    } else {
        error = "Código inválido: deve começar com CTS4P-O (convite) ou CTS4P-A (resposta).";
        return std::nullopt;
    }
    auto comp = b64url_decode(body);
    if (!comp || comp->empty()) {
        error = "Código P2P incompleto ou corrompido (verifique se copiou inteiro).";
        return std::nullopt;
    }
    auto raw_bytes = sync::zstd_decompress(*comp, kMaxRawSdpJson);
    if (!raw_bytes || raw_bytes->empty()) {
        error = "Não foi possível ler o código P2P (copiado pela metade?).";
        return std::nullopt;
    }
    const json j = json::parse(reinterpret_cast<const char*>(raw_bytes->data()),
                               reinterpret_cast<const char*>(raw_bytes->data()) + raw_bytes->size(), nullptr, false);
    if (!j.is_object() || !j.contains("s") || !j["s"].is_string()) {
        error = "Conteúdo do código P2P inválido.";
        return std::nullopt;
    }
    Packet out;
    out.type = j.value("t", expected_type);
    out.sdp = j.value("s", "");
    out.name = j.value("n", "");
    if (out.sdp.empty() || (out.type != "offer" && out.type != "answer")) {
        error = "SDP ausente no código P2P.";
        return std::nullopt;
    }
    return out;
}

}  // namespace cts4p::net::p2p_code
