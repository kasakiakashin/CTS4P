#pragma once
// Room session supporting three connection modes:
//   1) Direct TCP (Radmin VPN / Tailscale / ZeroTier / Hamachi / LAN / IP:Port)
//   2) Serverless P2P WebRTC (copy-paste Offer/Answer codes - no server, no VPN)
//   3) Signaling Room ("CTS-XXXX" via Cloudflare Worker or Python signaling server)
//
// Topology is always a star: every guest has one PeerLink to the host; the host
// relays chat, build ops, and game state. Public methods are thread-safe and
// non-blocking; the overlay calls them from the render thread and reads state
// through snapshot().

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "net/local_ips.h"
#include "net/peer_link.h"
#include "net/signaling.h"
#include "sync/manifest.h"

namespace rtc {
struct Configuration;
}

namespace cts4p::net {

enum class SessionMode { Idle, Hosting, Joining };
enum class ConnectionKind { Direct, P2PManual, Signaling, Iroh };

struct ChatLine {
    std::string from;
    std::string text;
    bool system = false;  // join/leave notices
    std::chrono::system_clock::time_point at;
};

struct RosterEntry {
    std::string name;
    std::string role;
    double rtt_ms = -1;
};

struct PeerCompat {
    std::string peer_id;
    sync::CompatReport report;
};

struct SessionSnapshot {
    SessionMode mode = SessionMode::Idle;
    ConnectionKind kind = ConnectionKind::Direct;
    std::string room;
    std::string status;  // human readable, pt-BR
    std::string error;
    bool signaling_open = false;
    uint16_t direct_port = 7777;
    std::vector<LocalAddress> local_addresses;
    std::string p2p_local_code;  // generated CTS4P-O1-... or CTS4P-A1-...
    bool p2p_gathering = false;
    bool p2p_waiting_answer = false;
    // Quick invite (iroh): p2p_local_code holds the CTS4P-I1-... ticket while hosting.
    bool iroh_busy = false;      // bringing the endpoint online / dialing
    std::string iroh_path;       // "direct" | "relay" | ""
    double iroh_rtt_ms = -1;
    std::string local_name;
    std::vector<PeerInfo> peers;      // direct links (host: all guests, guest: the host)
    std::vector<RosterEntry> roster;  // full room as last reported by the host
    std::vector<ChatLine> chat;
    std::vector<PeerCompat> compat;  // one report per direct link, once its manifest arrived
};

class Session {
public:
    static Session& instance();

    // Must be called once before anything else (bootstrap does it).
    void init(std::string local_name, std::string game_version);

    // Mode 1: Direct TCP (Radmin VPN / Tailscale / ZeroTier / Hamachi / LAN / IP:Port)
    bool host_direct(uint16_t port);
    bool join_direct(const std::string& address);
    void refresh_local_addresses();

    // Mode 2: Serverless P2P WebRTC (copy-paste Offer/Answer codes)
    void host_p2p_manual();
    void p2p_new_invite();
    bool p2p_accept_answer(const std::string& answer_code);
    bool join_p2p_manual(const std::string& offer_code);

    // Mode 4: Quick invite over iroh (no server of ours, no VPN; QUIC hole punching + relay fallback).
    // Tunnels the Direct TCP protocol. Empty ticket on join = read from the Windows clipboard.
    void host_iroh();
    bool join_iroh(const std::string& ticket);

    // Mode 3: Signaling server ("CTS-XXXX" rooms)
    void host();
    void join(const std::string& room_code);

    void leave(const std::string& reason = "saiu da sala");
    void send_chat(const std::string& text);

    SessionSnapshot snapshot() const;
    // Short notices for overlay toasts (consumed once).
    std::vector<std::string> take_notices();

    void set_local_name(std::string name);
    void shutdown();

    // Toast shown in the overlay (thread-safe).
    void notice(std::string text);

    // Gameplay payload from Python. target "" = everyone reachable (host: all guests, guest: host).
    bool send_game(const std::string& target, uint8_t msg_type, const std::string& payload, bool reliable);
    std::vector<std::shared_ptr<PeerLink>> ready_links() const;
    // Build op frame to every ready link except `except_peer` (reliable, ordered).
    bool send_build_op(const std::vector<uint8_t>& frame, const std::string& except_peer);
    SessionMode mode() const;

private:
    Session() = default;
    void connect_signaling(const std::string& room, const std::string& role);
    void on_signal_message(uint64_t generation, const nlohmann::json& msg);
    void on_signal_closed(uint64_t generation, const std::string& reason);
    void on_link_state(const std::string& id, LinkState s);
    void on_link_message(const std::string& id, const Message& m);
    void on_p2p_gathered(uint64_t generation, const std::string& id, const std::string& type, const std::string& sdp);
    std::shared_ptr<PeerLink> make_link(const std::string& remote_id, bool offerer);
    void accept_loop(uint64_t generation, uintptr_t listen_sock);
    bool open_listener(bool loopback_only, uint16_t port, uintptr_t& out_sock, uint16_t& bound_port, std::string& err);
    void close_listener_locked(uintptr_t& out_sock, std::thread& out_thread);
    void tick_loop(std::stop_token stop);
    void add_chat(ChatLine line);
    void reset_locked(SessionMode mode, ConnectionKind kind, std::string room);
    void send_manifest(const std::shared_ptr<PeerLink>& link);
    void on_manifest(const std::shared_ptr<PeerLink>& link, const Message& m);
    void post_session_event();

    mutable std::mutex mutex_;
    SessionMode mode_ = SessionMode::Idle;
    ConnectionKind kind_ = ConnectionKind::Direct;
    std::string room_;
    std::string status_ = "Desconectado";
    std::string error_;
    std::string my_signal_id_;
    std::string host_signal_id_;
    std::string local_name_;
    std::string game_version_;
    uint16_t direct_port_ = 7777;
    std::vector<LocalAddress> local_addresses_;
    uintptr_t listen_sock_ = ~uintptr_t{0};
    std::thread accept_thread_;
    uint64_t next_peer_num_ = 1;

    // Serverless P2P copy-paste state
    std::string pending_p2p_id_;
    std::string p2p_local_code_;
    bool p2p_gathering_ = false;
    bool p2p_waiting_answer_ = false;
    std::chrono::steady_clock::time_point p2p_gather_started_{};

    bool iroh_busy_ = false;

    int host_retries_ = 0;
    uint64_t generation_ = 0;  // invalidates callbacks from a previous connection
    std::unordered_map<std::string, std::shared_ptr<PeerLink>> links_;
    std::vector<RosterEntry> roster_;
    std::deque<ChatLine> chat_;
    std::deque<std::string> notices_;
    std::unordered_map<std::string, sync::CompatReport> compat_;

    std::shared_ptr<SignalingClient> signaling_;
    std::jthread ticker_;
    bool initialized_ = false;
};

// Builds the libdatachannel configuration from config.json (ICE servers).
rtc::Configuration make_rtc_config();

// Initializes libdatachannel logging once.
void init_rtc_logging();

}  // namespace cts4p::net
