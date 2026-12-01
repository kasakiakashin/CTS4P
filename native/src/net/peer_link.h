#pragma once
// One connection to a remote player, over either:
//   * WebRTC DataChannels ("reliable" + "fast") - signaling rooms & serverless P2P
//   * Direct TCP socket (TCP_NODELAY, 4-byte length-prefixed frames) - Radmin/Tailscale/Hamachi/LAN
//
// Lifecycle: New -> Connecting -> Open (transport up) -> Ready (Hello exchanged)
//            -> Closed | Failed | Incompatible
//
// Both transports carry the exact same CTS4P wire protocol (protocol.h), so
// Session, SaveTransfer, BuildObserver and the Python bridge work identically.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "net/protocol.h"

namespace rtc {
class PeerConnection;
class DataChannel;
struct Configuration;
}  // namespace rtc

namespace cts4p::net {

// Initializes Winsock2 once per process (thread-safe).
bool ensure_winsock();

enum class LinkState { New, Connecting, Open, Ready, Incompatible, Failed, Closed };
const char* state_name(LinkState s);

enum class TransportKind { WebRTC, DirectTcp };

struct LocalIdentity {
    std::string name;
    std::string role;  // "host" | "guest"
    std::string game_version;
};

struct PeerInfo {
    std::string id;
    std::string name;
    std::string role;
    std::string mod_version;
    std::string game_version;
    std::string error;
    TransportKind transport = TransportKind::WebRTC;
    LinkState state = LinkState::New;
    bool game_version_matches = true;
    double rtt_ms = -1.0;  // smoothed; -1 until the first pong
    double rtt_min_ms = -1.0;
    double rtt_max_ms = -1.0;
    uint64_t pings_sent = 0;
    uint64_t pongs_received = 0;
    std::chrono::steady_clock::time_point created_at{};
};

struct LinkCallbacks {
    std::function<void(const nlohmann::json& signal)> send_signal;
    // Fired once ICE gathering finishes (used by serverless copy-paste P2P mode).
    std::function<void(const std::string& id, const std::string& type, const std::string& sdp)> on_gathering_done;
    std::function<void(const std::string& id, LinkState state)> on_state;
    // Application messages (Chat, Roster, gameplay...) after the link is Ready.
    std::function<void(const std::string& id, const Message& msg)> on_message;
};

class PeerLink : public std::enable_shared_from_this<PeerLink> {
public:
    // WebRTC peer: `offerer` creates the DataChannels (and SDP offer); host is always offerer.
    static std::shared_ptr<PeerLink> create(std::string remote_id, bool offerer, const rtc::Configuration& config,
                                            LocalIdentity me, LinkCallbacks callbacks);

    // Direct TCP peer from an already-accepted SOCKET (host side).
    static std::shared_ptr<PeerLink> create_direct_accepted(std::string remote_id, uintptr_t accepted_socket,
                                                            LocalIdentity me, LinkCallbacks callbacks);

    // Direct TCP peer connecting asynchronously to host:port (guest side).
    static std::shared_ptr<PeerLink> create_direct_connect(std::string remote_id, std::string host, uint16_t port,
                                                           LocalIdentity me, LinkCallbacks callbacks);

    ~PeerLink();
    PeerLink(const PeerLink&) = delete;
    PeerLink& operator=(const PeerLink&) = delete;

    void handle_signal(const nlohmann::json& signal);
    // Returns current local SDP (type, sdp) if already generated.
    std::pair<std::string, std::string> local_description() const;

    bool send(MsgType type, const std::string& payload, bool reliable = true);
    void ping();
    void close(const std::string& reason);

    PeerInfo info() const;
    LinkState state() const { return state_.load(); }
    // Bytes queued for transmission (SCTP buffer for WebRTC, send queue for Direct TCP).
    size_t buffered_amount() const;
    const std::string& id() const { return id_; }

private:
    struct Private {};

public:
    PeerLink(Private, std::string remote_id, TransportKind transport, LocalIdentity me, LinkCallbacks callbacks);

private:
    void setup_webrtc(bool offerer, const rtc::Configuration& config);
    void attach(const std::shared_ptr<rtc::DataChannel>& dc);
    void on_channel_open();
    void on_raw(const std::shared_ptr<rtc::DataChannel>& from, std::span<const std::byte> data);
    void on_hello(const Message& m);
    void on_pong(const Message& m);
    void set_state(LinkState s, std::string error = {});
    void maybe_ready();
    bool send_on(const std::shared_ptr<rtc::DataChannel>& dc, MsgType type, std::span<const std::byte> payload);

    // Direct TCP helpers
    void setup_direct_accepted(uintptr_t sock);
    void setup_direct_connect(std::string host, uint16_t port);
    void start_tcp_io();
    bool enqueue_tcp(MsgType type, std::span<const std::byte> payload);
    void tcp_send_loop();
    void tcp_recv_loop();
    void close_socket();

    const std::string id_;
    const TransportKind transport_;
    const LocalIdentity me_;
    const LinkCallbacks cb_;

    // WebRTC state
    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::DataChannel> reliable_;
    std::shared_ptr<rtc::DataChannel> fast_;
    bool remote_desc_set_ = false;
    std::vector<std::pair<std::string, std::string>> pending_candidates_;
    std::atomic<bool> gathering_notified_{false};

    // Direct TCP state
    mutable std::mutex sock_mutex_;
    uintptr_t sock_ = ~uintptr_t{0};  // INVALID_SOCKET
    std::atomic<bool> closing_{false};
    std::mutex send_mutex_;
    std::condition_variable send_cv_;
    std::deque<std::vector<std::byte>> send_queue_;
    std::atomic<size_t> tcp_buffered_{0};

    std::atomic<LinkState> state_{LinkState::New};
    std::atomic<uint32_t> seq_{0};
    std::atomic<bool> hello_sent_{false};
    std::atomic<bool> hello_received_{false};
    std::atomic<bool> ack_received_{false};

    mutable std::mutex mutex_;  // guards info_, channel pointers, pending_candidates_
    PeerInfo info_;

    // Declared last so threads are joined before members they access are destroyed.
    std::thread tcp_send_thread_;
    std::thread tcp_recv_thread_;
};

}  // namespace cts4p::net
