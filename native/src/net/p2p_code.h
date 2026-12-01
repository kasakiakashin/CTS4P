#pragma once
// Compact, copy-pasteable codes for serverless WebRTC P2P connections.
//
// Host generates an Offer code:   CTS4P-O1-<base64url(zstd(json))>
// Guest generates an Answer code: CTS4P-A1-<base64url(zstd(json))>
//
// No signaling server, no VPN, and no port forwarding required: players simply
// paste the two codes in Discord/WhatsApp and WebRTC connects directly P2P.

#include <optional>
#include <string>

namespace cts4p::net::p2p_code {

struct Packet {
    std::string type;  // "offer" | "answer"
    std::string sdp;
    std::string name;
};

// Encodes an offer or answer SDP into a single compact ASCII token.
std::string encode(const Packet& packet);

// Decodes a pasted code (ignoring surrounding/embedded whitespace).
// Returns nullopt and fills `error` (pt-BR) when invalid.
std::optional<Packet> decode(const std::string& raw, std::string& error);

}  // namespace cts4p::net::p2p_code
