#include "net/peer_link.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstring>
#include <format>

#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>

#include "core/log.h"
#include "core/version.h"

namespace cts4p::net {
namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr const char* kReliableLabel = "reliable";
constexpr const char* kFastLabel = "fast";
constexpr size_t kMaxTcpQueueBytes = 32u << 20;  // 32 MiB hard safety cap
constexpr int kConnectTimeoutSec = 10;

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

bool is_terminal(LinkState s) {
    return s == LinkState::Closed || s == LinkState::Failed || s == LinkState::Incompatible;
}

void configure_tcp_socket(SOCKET s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&one), sizeof(one));
    int buf = 512 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
}

bool recv_exact(SOCKET s, void* out, size_t n) {
    auto* p = static_cast<char*>(out);
    size_t got = 0;
    while (got < n) {
        const int r = recv(s, p + got, static_cast<int>(std::min<size_t>(n - got, 65536)), 0);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

bool send_all(SOCKET s, const void* data, size_t n) {
    const auto* p = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < n) {
        const int r = ::send(s, p + sent, static_cast<int>(std::min<size_t>(n - sent, 65536)), 0);
        if (r <= 0) return false;
        sent += static_cast<size_t>(r);
    }
    return true;
}

void join_or_detach(std::thread& t) {
    if (!t.joinable()) return;
    if (t.get_id() == std::this_thread::get_id()) t.detach();
    else t.join();
}

}  // namespace

bool ensure_winsock() {
    static const bool ok = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    return ok;
}

const char* state_name(LinkState s) {
    switch (s) {
        case LinkState::New: return "novo";
        case LinkState::Connecting: return "conectando";
        case LinkState::Open: return "canal aberto";
        case LinkState::Ready: return "pronto";
        case LinkState::Incompatible: return "incompatível";
        case LinkState::Failed: return "falhou";
        case LinkState::Closed: return "fechado";
    }
    return "?";
}

std::shared_ptr<PeerLink> PeerLink::create(std::string remote_id, bool offerer, const rtc::Configuration& config,
                                           LocalIdentity me, LinkCallbacks callbacks) {
    auto link = std::make_shared<PeerLink>(Private{}, std::move(remote_id), TransportKind::WebRTC, std::move(me), std::move(callbacks));
    link->setup_webrtc(offerer, config);
    return link;
}

std::shared_ptr<PeerLink> PeerLink::create_direct_accepted(std::string remote_id, uintptr_t accepted_socket,
                                                           LocalIdentity me, LinkCallbacks callbacks) {
    auto link = std::make_shared<PeerLink>(Private{}, std::move(remote_id), TransportKind::DirectTcp, std::move(me), std::move(callbacks));
    link->setup_direct_accepted(accepted_socket);
    return link;
}

std::shared_ptr<PeerLink> PeerLink::create_direct_connect(std::string remote_id, std::string host, uint16_t port,
                                                          LocalIdentity me, LinkCallbacks callbacks) {
    auto link = std::make_shared<PeerLink>(Private{}, std::move(remote_id), TransportKind::DirectTcp, std::move(me), std::move(callbacks));
    link->setup_direct_connect(std::move(host), port);
    return link;
}

PeerLink::PeerLink(Private, std::string remote_id, TransportKind transport, LocalIdentity me, LinkCallbacks callbacks)
    : id_(std::move(remote_id)), transport_(transport), me_(std::move(me)), cb_(std::move(callbacks)) {
    info_.id = id_;
    info_.transport = transport;
    info_.created_at = Clock::now();
}

PeerLink::~PeerLink() {
    closing_ = true;
    close_socket();
    send_cv_.notify_all();
    join_or_detach(tcp_send_thread_);
    join_or_detach(tcp_recv_thread_);
    if (pc_) {
        try {
            pc_->close();
        } catch (...) {
        }
    }
}

void PeerLink::setup_webrtc(bool offerer, const rtc::Configuration& config) {
    pc_ = std::make_shared<rtc::PeerConnection>(config);
    std::weak_ptr<PeerLink> weak = weak_from_this();

    pc_->onLocalDescription([weak](rtc::Description d) {
        if (auto self = weak.lock(); self && self->cb_.send_signal) {
            self->cb_.send_signal(json{{"kind", "description"}, {"type", d.typeString()}, {"sdp", std::string(d)}});
        }
    });
    pc_->onLocalCandidate([weak](rtc::Candidate c) {
        if (auto self = weak.lock(); self && self->cb_.send_signal) {
            self->cb_.send_signal(json{{"kind", "candidate"}, {"candidate", std::string(c)}, {"mid", c.mid()}});
        }
    });
    pc_->onGatheringStateChange([weak](rtc::PeerConnection::GatheringState gs) {
        if (gs != rtc::PeerConnection::GatheringState::Complete) return;
        auto self = weak.lock();
        if (!self || !self->cb_.on_gathering_done) return;
        if (self->gathering_notified_.exchange(true)) return;
        auto [type, sdp] = self->local_description();
        if (!sdp.empty()) self->cb_.on_gathering_done(self->id_, type, sdp);
    });
    pc_->onStateChange([weak](rtc::PeerConnection::State st) {
        auto self = weak.lock();
        if (!self) return;
        using S = rtc::PeerConnection::State;
        if (st == S::Failed) {
            self->set_state(LinkState::Failed, "conexão ICE falhou (NAT/firewall? tente modo Direto/VPN ou configure TURN)");
        } else if (st == S::Disconnected) {
            // ICE Disconnected is transient and often recovers on brief Wi-Fi hiccups;
            // only log here and let ICE transition to Connected or Failed/Closed.
            log::warn("peer {}: ICE temporarily disconnected (waiting for recovery)", self->id_);
        } else if (st == S::Closed) {
            self->set_state(LinkState::Closed);
        }
    });

    set_state(LinkState::Connecting);
    if (offerer) {
        rtc::DataChannelInit fast_init;
        fast_init.reliability.unordered = true;
        fast_init.reliability.maxRetransmits = 0u;
        attach(pc_->createDataChannel(kReliableLabel));
        attach(pc_->createDataChannel(kFastLabel, fast_init));
    } else {
        pc_->onDataChannel([weak](std::shared_ptr<rtc::DataChannel> dc) {
            if (auto self = weak.lock()) self->attach(dc);
        });
    }
}

std::pair<std::string, std::string> PeerLink::local_description() const {
    if (!pc_) return {};
    if (auto desc = pc_->localDescription()) {
        return {desc->typeString(), std::string(*desc)};
    }
    return {};
}

void PeerLink::attach(const std::shared_ptr<rtc::DataChannel>& dc) {
    const std::string label = dc->label();
    {
        std::scoped_lock lock(mutex_);
        if (label == kReliableLabel) reliable_ = dc;
        else if (label == kFastLabel) fast_ = dc;
        else {
            log::warn("peer {}: ignoring unknown DataChannel '{}'", id_, label);
            return;
        }
    }
    std::weak_ptr<PeerLink> weak = weak_from_this();
    std::weak_ptr<rtc::DataChannel> weak_dc = dc;
    dc->onOpen([weak] {
        if (auto self = weak.lock()) self->on_channel_open();
    });
    dc->onClosed([weak, label] {
        if (auto self = weak.lock(); self && label == kReliableLabel) self->set_state(LinkState::Closed);
    });
    dc->onMessage([weak, weak_dc](rtc::message_variant data) {
        auto self = weak.lock();
        auto channel = weak_dc.lock();
        if (!self || !channel) return;
        if (const auto* bin = std::get_if<rtc::binary>(&data)) self->on_raw(channel, *bin);
    });
    // The answerer may receive channels that are already open.
    if (dc->isOpen()) on_channel_open();
}

// ------------------------------------------------------------------ Direct TCP
void PeerLink::setup_direct_accepted(uintptr_t sock) {
    ensure_winsock();
    {
        std::scoped_lock lock(sock_mutex_);
        sock_ = sock;
    }
    configure_tcp_socket(static_cast<SOCKET>(sock));
    set_state(LinkState::Connecting);
    start_tcp_io();
    on_channel_open();
}

void PeerLink::setup_direct_connect(std::string host, uint16_t port) {
    ensure_winsock();
    set_state(LinkState::Connecting);
    std::weak_ptr<PeerLink> weak = weak_from_this();
    tcp_recv_thread_ = std::thread([this, weak, host = std::move(host), port] {
        auto keep_alive = weak.lock();
        if (!keep_alive) return;

        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* res = nullptr;
        const std::string port_str = std::to_string(port);
        const int gai = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
        if (gai != 0 || !res) {
            set_state(LinkState::Failed, std::format("endereço '{}' não encontrado", host));
            return;
        }

        SOCKET connected = INVALID_SOCKET;
        std::string last_err = "sem resposta do host";
        for (addrinfo* ai = res; ai != nullptr && !closing_.load(); ai = ai->ai_next) {
            SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (s == INVALID_SOCKET) continue;

            // Non-blocking connect with timeout so wrong IPs never freeze.
            u_long nonblock = 1;
            ioctlsocket(s, FIONBIO, &nonblock);
            const int rc = ::connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
            bool ok = (rc == 0);
            if (!ok) {
                const int wsa_err = WSAGetLastError();
                if (wsa_err == WSAEWOULDBLOCK || wsa_err == WSAEINPROGRESS) {
                    const auto deadline = Clock::now() + std::chrono::seconds(kConnectTimeoutSec);
                    while (!closing_.load() && Clock::now() < deadline) {
                        fd_set wfds, efds;
                        FD_ZERO(&wfds);
                        FD_ZERO(&efds);
                        FD_SET(s, &wfds);
                        FD_SET(s, &efds);
                        timeval tv{0, 200000};  // 200 ms slices so close() cancels quickly
                        const int sel = select(0, nullptr, &wfds, &efds, &tv);
                        if (sel > 0) {
                            int so_err = 0;
                            int so_len = sizeof(so_err);
                            getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &so_len);
                            if (so_err == 0 && FD_ISSET(s, &wfds)) {
                                ok = true;
                            } else {
                                last_err = so_err == WSAECONNREFUSED ? "conexão recusada (host abriu a sala na mesma porta?)"
                                                                     : std::format("erro de rede ({})", so_err);
                            }
                            break;
                        }
                    }
                    if (!ok && !closing_.load() && Clock::now() >= deadline) {
                        last_err = "tempo esgotado (verifique IP, porta, Radmin/VPN e Firewall)";
                    }
                } else {
                    last_err = wsa_err == WSAECONNREFUSED ? "conexão recusada (host abriu a sala?)"
                                                          : std::format("erro ao conectar ({})", wsa_err);
                }
            }
            if (ok && !closing_.load()) {
                nonblock = 0;
                ioctlsocket(s, FIONBIO, &nonblock);
                configure_tcp_socket(s);
                connected = s;
                break;
            }
            closesocket(s);
        }
        freeaddrinfo(res);

        if (closing_.load()) {
            if (connected != INVALID_SOCKET) closesocket(connected);
            return;
        }
        if (connected == INVALID_SOCKET) {
            set_state(LinkState::Failed, last_err);
            return;
        }
        {
            std::scoped_lock lock(sock_mutex_);
            sock_ = static_cast<uintptr_t>(connected);
        }
        tcp_send_thread_ = std::thread([this, weak] {
            if (auto guard = weak.lock()) tcp_send_loop();
        });
        on_channel_open();
        tcp_recv_loop();
    });
}

void PeerLink::start_tcp_io() {
    std::weak_ptr<PeerLink> weak = weak_from_this();
    tcp_send_thread_ = std::thread([this, weak] {
        if (auto guard = weak.lock()) tcp_send_loop();
    });
    tcp_recv_thread_ = std::thread([this, weak] {
        if (auto guard = weak.lock()) tcp_recv_loop();
    });
}

bool PeerLink::enqueue_tcp(MsgType type, std::span<const std::byte> payload) {
    if (closing_.load()) return false;
    auto wire = encode(type, seq_.fetch_add(1), payload);
    const uint32_t frame_len = static_cast<uint32_t>(wire.size());
    if (frame_len == 0 || frame_len > kMaxMessageSize) return false;

    std::vector<std::byte> framed(4 + frame_len);
    std::memcpy(framed.data(), &frame_len, 4);
    std::memcpy(framed.data() + 4, wire.data(), frame_len);
    const size_t bytes = framed.size();

    {
        std::scoped_lock lock(send_mutex_);
        if (closing_.load()) return false;
        if (tcp_buffered_.load() + bytes > kMaxTcpQueueBytes) {
            log::warn("peer {}: TCP send queue full ({} bytes), dropping {}", id_, tcp_buffered_.load(), type_name(type));
            return false;
        }
        send_queue_.push_back(std::move(framed));
        tcp_buffered_.fetch_add(bytes);
    }
    send_cv_.notify_one();
    return true;
}

void PeerLink::tcp_send_loop() {
    for (;;) {
        std::vector<std::byte> frame;
        {
            std::unique_lock lock(send_mutex_);
            send_cv_.wait(lock, [this] { return closing_.load() || !send_queue_.empty(); });
            if (send_queue_.empty()) {
                if (closing_.load()) break;
                continue;
            }
            frame = std::move(send_queue_.front());
            send_queue_.pop_front();
        }
        SOCKET s = INVALID_SOCKET;
        {
            std::scoped_lock lock(sock_mutex_);
            s = static_cast<SOCKET>(sock_);
        }
        if (s == INVALID_SOCKET || !send_all(s, frame.data(), frame.size())) {
            tcp_buffered_.fetch_sub(frame.size());
            if (!closing_.load()) set_state(LinkState::Failed, "conexão direta interrompida");
            close_socket();
            break;
        }
        tcp_buffered_.fetch_sub(frame.size());
    }
}

void PeerLink::tcp_recv_loop() {
    std::vector<std::byte> buf;
    for (;;) {
        SOCKET s = INVALID_SOCKET;
        {
            std::scoped_lock lock(sock_mutex_);
            s = static_cast<SOCKET>(sock_);
        }
        if (s == INVALID_SOCKET || closing_.load()) break;

        uint32_t frame_len = 0;
        if (!recv_exact(s, &frame_len, 4)) {
            if (!closing_.load() && !is_terminal(state_.load())) set_state(LinkState::Closed, "conexão encerrada");
            break;
        }
        if (frame_len < kHeaderSize || frame_len > kMaxMessageSize) {
            set_state(LinkState::Failed, "quadro inválido na conexão direta");
            break;
        }
        buf.resize(frame_len);
        if (!recv_exact(s, buf.data(), frame_len)) {
            if (!closing_.load() && !is_terminal(state_.load())) set_state(LinkState::Closed, "conexão encerrada");
            break;
        }
        on_raw(nullptr, std::span<const std::byte>(buf.data(), buf.size()));
    }
    closing_ = true;
    close_socket();
    send_cv_.notify_all();
}

void PeerLink::close_socket() {
    SOCKET s = INVALID_SOCKET;
    {
        std::scoped_lock lock(sock_mutex_);
        if (sock_ != ~uintptr_t{0}) {
            s = static_cast<SOCKET>(sock_);
            sock_ = ~uintptr_t{0};
        }
    }
    if (s != INVALID_SOCKET) {
        ::shutdown(s, SD_BOTH);
        closesocket(s);
    }
}

// ------------------------------------------------------------------ Common Protocol
void PeerLink::on_channel_open() {
    if (transport_ == TransportKind::WebRTC) {
        std::shared_ptr<rtc::DataChannel> reliable;
        {
            std::scoped_lock lock(mutex_);
            reliable = reliable_;
        }
        if (!reliable || !reliable->isOpen()) return;
    }
    if (state_ == LinkState::Connecting) set_state(LinkState::Open);
    if (!hello_sent_.exchange(true)) {
        const json hello{{"proto", kProtocolVersion},
                         {"mod", kModVersion},
                         {"game", me_.game_version},
                         {"name", me_.name},
                         {"role", me_.role}};
        send(MsgType::Hello, hello.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    }
    maybe_ready();  // the remote Hello/Ack may have arrived before our channel reported open
}

void PeerLink::on_raw(const std::shared_ptr<rtc::DataChannel>& from, std::span<const std::byte> data) {
    auto msg = decode(data);
    if (!msg) {
        log::warn("peer {}: dropped malformed message ({} bytes)", id_, data.size());
        return;
    }
    switch (msg->type) {
        case MsgType::Hello: on_hello(*msg); return;
        case MsgType::HelloAck: {
            const json j = json::parse(msg->payload_string(), nullptr, false);
            if (j.is_object() && j.value("ok", false)) {
                ack_received_ = true;
                maybe_ready();
            } else {
                set_state(LinkState::Incompatible, j.is_object() ? j.value("reason", "recusado") : "recusado");
            }
            return;
        }
        case MsgType::Ping:
            if (transport_ == TransportKind::DirectTcp) enqueue_tcp(MsgType::Pong, msg->payload);
            else send_on(from, MsgType::Pong, msg->payload);
            return;
        case MsgType::Pong: on_pong(*msg); return;
        case MsgType::Bye: {
            const json j = json::parse(msg->payload_string(), nullptr, false);
            set_state(LinkState::Closed, j.is_object() ? j.value("reason", "") : "");
            if (transport_ == TransportKind::DirectTcp) {
                closing_ = true;
                close_socket();
                send_cv_.notify_all();
            }
            return;
        }
        default:
            if (state_ == LinkState::Ready && cb_.on_message) cb_.on_message(id_, *msg);
            return;
    }
}

void PeerLink::on_hello(const Message& m) {
    const json j = json::parse(m.payload_string(), nullptr, false);
    if (!j.is_object()) {
        set_state(LinkState::Incompatible, "Hello inválido");
        return;
    }
    const unsigned proto = j.value("proto", 0u);
    bool matches = false;
    {
        std::scoped_lock lock(mutex_);
        info_.name = j.value("name", "?");
        info_.role = j.value("role", "?");
        info_.mod_version = j.value("mod", "?");
        info_.game_version = j.value("game", "?");
        info_.game_version_matches = info_.game_version == me_.game_version;
        matches = info_.game_version_matches;
    }
    if (proto != kProtocolVersion) {
        const std::string reason = std::format("protocolo {} != {} (atualize o cts4p)", proto, kProtocolVersion);
        send(MsgType::HelloAck, json{{"ok", false}, {"reason", reason}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        set_state(LinkState::Incompatible, reason);
        return;
    }
    if (!matches) log::warn("peer {}: game version differs ({} vs {})", id_, info().game_version, me_.game_version);
    hello_received_ = true;
    send(MsgType::HelloAck, json{{"ok", true}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    maybe_ready();
}

void PeerLink::on_pong(const Message& m) {
    if (m.payload.size() != sizeof(int64_t)) return;
    int64_t sent = 0;
    std::memcpy(&sent, m.payload.data(), sizeof(sent));
    const double rtt = static_cast<double>(now_us() - sent) / 1000.0;
    if (rtt < 0) return;
    std::scoped_lock lock(mutex_);
    info_.pongs_received++;
    info_.rtt_ms = info_.rtt_ms < 0 ? rtt : info_.rtt_ms * 0.8 + rtt * 0.2;  // EWMA
    info_.rtt_min_ms = info_.rtt_min_ms < 0 ? rtt : std::min(info_.rtt_min_ms, rtt);
    info_.rtt_max_ms = std::max(info_.rtt_max_ms, rtt);
}

void PeerLink::maybe_ready() {
    if (hello_received_ && ack_received_ && state_ == LinkState::Open) {
        set_state(LinkState::Ready);
        log::info("peer {} ({}) ready ({})", id_, info().name, transport_ == TransportKind::DirectTcp ? "direct-tcp" : "webrtc");
    }
}

void PeerLink::set_state(LinkState s, std::string error) {
    LinkState prev = state_.load();
    do {
        if (is_terminal(prev) || prev == s) return;  // terminal states are sticky
    } while (!state_.compare_exchange_weak(prev, s));
    {
        std::scoped_lock lock(mutex_);
        info_.state = s;
        if (!error.empty()) info_.error = error;
    }
    if (!error.empty()) log::warn("peer {}: {} ({})", id_, state_name(s), error);
    if (cb_.on_state) cb_.on_state(id_, s);
}

bool PeerLink::send_on(const std::shared_ptr<rtc::DataChannel>& dc, MsgType type, std::span<const std::byte> payload) {
    if (!dc || !dc->isOpen()) return false;
    try {
        auto bytes = encode(type, seq_.fetch_add(1), payload);
        // libdatachannel returns false when the message was queued instead of sent immediately;
        // that is not an error (failures throw). Flow control uses buffered_amount().
        dc->send(std::move(bytes));
        return true;
    } catch (const std::exception& e) {
        log::warn("peer {}: send {} failed: {}", id_, type_name(type), e.what());
        return false;
    }
}

bool PeerLink::send(MsgType type, const std::string& payload, bool reliable) {
    const auto span = std::as_bytes(std::span(payload.data(), payload.size()));
    if (transport_ == TransportKind::DirectTcp) return enqueue_tcp(type, span);
    std::shared_ptr<rtc::DataChannel> dc;
    {
        std::scoped_lock lock(mutex_);
        dc = (reliable || !fast_ || !fast_->isOpen()) ? reliable_ : fast_;
    }
    return send_on(dc, type, span);
}

void PeerLink::ping() {
    if (state_ != LinkState::Ready) return;
    const int64_t t = now_us();
    {
        std::scoped_lock lock(mutex_);
        info_.pings_sent++;
    }
    const auto span = std::as_bytes(std::span(&t, 1));
    if (transport_ == TransportKind::DirectTcp) {
        enqueue_tcp(MsgType::Ping, span);
        return;
    }
    std::shared_ptr<rtc::DataChannel> dc;
    {
        std::scoped_lock lock(mutex_);
        dc = (fast_ && fast_->isOpen()) ? fast_ : reliable_;
    }
    send_on(dc, MsgType::Ping, span);
}

void PeerLink::handle_signal(const nlohmann::json& signal) {
    if (transport_ != TransportKind::WebRTC || !pc_) return;
    try {
        const std::string kind = signal.value("kind", "");
        if (kind == "description") {
            pc_->setRemoteDescription(rtc::Description(signal.at("sdp").get<std::string>(), signal.at("type").get<std::string>()));
            std::vector<std::pair<std::string, std::string>> queued;
            {
                std::scoped_lock lock(mutex_);
                remote_desc_set_ = true;
                queued.swap(pending_candidates_);
            }
            for (const auto& [cand, mid] : queued) {
                try {
                    pc_->addRemoteCandidate(rtc::Candidate(cand, mid));
                } catch (const std::exception& e) {
                    log::warn("peer {}: buffered candidate rejected: {}", id_, e.what());
                }
            }
        } else if (kind == "candidate") {
            const std::string cand = signal.at("candidate").get<std::string>();
            const std::string mid = signal.value("mid", "");
            bool ready = false;
            {
                std::scoped_lock lock(mutex_);
                ready = remote_desc_set_;
                if (!ready && pending_candidates_.size() < 64) pending_candidates_.emplace_back(cand, mid);
            }
            if (ready) pc_->addRemoteCandidate(rtc::Candidate(cand, mid));
        }
    } catch (const std::exception& e) {
        log::warn("peer {}: bad signal: {}", id_, e.what());
    }
}

void PeerLink::close(const std::string& reason) {
    const LinkState cur = state_.load();
    if (cur == LinkState::Ready || cur == LinkState::Open) {
        const std::string bye = json{{"reason", reason}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        if (transport_ == TransportKind::DirectTcp) {
            // Send Bye directly on the socket if possible before shutting down.
            SOCKET s = INVALID_SOCKET;
            {
                std::scoped_lock lock(sock_mutex_);
                s = static_cast<SOCKET>(sock_);
            }
            if (s != INVALID_SOCKET) {
                auto wire = encode(MsgType::Bye, seq_.fetch_add(1), std::as_bytes(std::span(bye.data(), bye.size())));
                const uint32_t len = static_cast<uint32_t>(wire.size());
                std::vector<std::byte> framed(4 + len);
                std::memcpy(framed.data(), &len, 4);
                std::memcpy(framed.data() + 4, wire.data(), len);
                send_all(s, framed.data(), framed.size());
            }
        } else {
            send(MsgType::Bye, bye);
        }
    }
    set_state(LinkState::Closed, reason);
    closing_ = true;
    close_socket();
    send_cv_.notify_all();
    try {
        if (pc_) pc_->close();
    } catch (...) {
    }
}

size_t PeerLink::buffered_amount() const {
    if (transport_ == TransportKind::DirectTcp) return tcp_buffered_.load();
    std::shared_ptr<rtc::DataChannel> dc;
    {
        std::scoped_lock lock(mutex_);
        dc = reliable_;
    }
    return dc ? dc->bufferedAmount() : 0;
}

PeerInfo PeerLink::info() const {
    std::scoped_lock lock(mutex_);
    return info_;
}

}  // namespace cts4p::net
