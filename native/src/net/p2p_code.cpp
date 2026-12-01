#include "net/p2p_code.h"

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <nlohmann/json.hpp>

#include "sync/compress.h"

namespace cts4p::net::p2p_code {
namespace {

using json = nlohmann::json;

constexpr const char* kOfferPrefix = "CTS4P-O1-";
constexpr const char* kAnswerPrefix = "CTS4P-A1-";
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

}  // namespace

std::string encode(const Packet& packet) {
    const json j{{"t", packet.type}, {"s", packet.sdp}, {"n", packet.name}};
    const std::string text = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    const auto comp = sync::zstd_compress(std::as_bytes(std::span(text.data(), text.size())), 9);
    if (comp.empty()) return {};
    const char* prefix = packet.type == "answer" ? kAnswerPrefix : kOfferPrefix;
    return std::string(prefix) + b64url_encode(comp);
}

std::optional<Packet> decode(const std::string& raw, std::string& error) {
    const std::string clean = strip_whitespace(raw);
    std::string expected_type;
    std::string body;
    if (clean.starts_with(kOfferPrefix)) {
        expected_type = "offer";
        body = clean.substr(std::char_traits<char>::length(kOfferPrefix));
    } else if (clean.starts_with(kAnswerPrefix)) {
        expected_type = "answer";
        body = clean.substr(std::char_traits<char>::length(kAnswerPrefix));
    } else {
        error = "Código inválido: deve começar com CTS4P-O1- (convite) ou CTS4P-A1- (resposta).";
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
