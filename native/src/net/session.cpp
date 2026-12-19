#include "net/session.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cctype>
#include <format>

#include <rtc/rtc.hpp>

#include "bridge/bridge.h"
#include "build/build_observer.h"
#include "core/config.h"
#include "core/log.h"
#include "diag/diagnostics.h"
#include "net/iroh_link.h"
#include "net/p2p_code.h"
#include "net/room_code.h"
#include "sync/save_transfer.h"

namespace cts4p::net {
namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr auto kTick = std::chrono::milliseconds(250);
constexpr auto kPingEvery = std::chrono::milliseconds(1000);
constexpr auto kRosterEvery = std::chrono::milliseconds(2000);
constexpr auto kHandshakeTimeout = std::chrono::seconds(25);
// iroh dials by public key (DNS lookup + hole punching, relay fallback) before TCP bytes flow.
constexpr auto kIrohHandshakeTimeout = std::chrono::seconds(55);
constexpr auto kManualP2PGatherFallback = std::chrono::seconds(5);
constexpr auto kManualP2PIdleTimeout = std::chrono::minutes(5);
constexpr size_t kChatHistory = 200;
constexpr size_t kMaxChatChars = 300;
constexpr int kMaxHostRetries = 3;

bool terminal(LinkState s) { return s == LinkState::Closed || s == LinkState::Failed || s == LinkState::Incompatible; }

std::string trim(std::string s) {
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

bool parse_host_port(const std::string& raw, uint16_t default_port, std::string& host_out, uint16_t& port_out, std::string& err) {
    std::string s = trim(raw);
    if (s.empty()) {
        err = "Digite o IP do host (ex.: 26.x.x.x:7777).";
        return false;
    }
    // Strip accidental protocol prefix if pasted (e.g. tcp:// or http://)
    if (auto pos = s.find("://"); pos != std::string::npos) s.erase(0, pos + 3);
    if (auto slash = s.find('/'); slash != std::string::npos) s.resize(slash);

    std::string host;
    std::string port_str;
    if (s.front() == '[') {
        auto close = s.find(']');
        if (close == std::string::npos) {
            err = "Endereço IPv6 inválido.";
            return false;
        }
        host = s.substr(1, close - 1);
        if (close + 1 < s.size() && s[close + 1] == ':') port_str = s.substr(close + 2);
    } else {
        auto colon = s.rfind(':');
        if (colon != std::string::npos && s.find(':') == colon) {
            host = s.substr(0, colon);
            port_str = s.substr(colon + 1);
        } else {
            host = s;
        }
    }
    host = trim(host);
    if (host.empty()) {
        err = "Endereço IP vazio.";
        return false;
    }
    uint16_t port = default_port;
    if (!port_str.empty()) {
        try {
            const unsigned long v = std::stoul(port_str);
            if (v == 0 || v > 65535) {
                err = "Porta inválida (use entre 1 e 65535).";
                return false;
            }
            port = static_cast<uint16_t>(v);
        } catch (...) {
            err = "Porta inválida: " + port_str;
            return false;
        }
    }
    host_out = std::move(host);
    port_out = port;
    return true;
}

std::string read_clipboard_text() {
    std::string out;
    if (!OpenClipboard(nullptr)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* w = static_cast<const wchar_t*>(GlobalLock(h))) {
            const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                out.resize(static_cast<size_t>(n - 1));
                WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return out;
}

bool write_clipboard_text(const std::string& text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (n <= 0 || !OpenClipboard(nullptr)) return false;
    bool ok = false;
    EmptyClipboard();
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(n) * sizeof(wchar_t))) {
        if (auto* w = static_cast<wchar_t*>(GlobalLock(mem))) {
            MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, w, n);
            GlobalUnlock(mem);
            ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        }
        if (!ok) GlobalFree(mem);
    }
    CloseClipboard();
    return ok;
}

void iroh_log(int32_t level, const char* msg) {
    if (msg == nullptr) return;
    if (level >= 2) log::warn("{}", msg);
    else log::info("{}", msg);
}

json iroh_status() {
    char buf[4096]{};
    if (!cts4p_iroh_status(buf, sizeof(buf))) return json::object();
    return json::parse(buf, nullptr, false);
}

}  // namespace

void init_rtc_logging() {
    static std::once_flag once;
    std::call_once(once, [] {
        rtc::InitLogger(rtc::LogLevel::Warning, [](rtc::LogLevel level, std::string message) {
            if (level <= rtc::LogLevel::Error) log::error("rtc: {}", message);
            else log::warn("rtc: {}", message);
        });
    });
}

rtc::Configuration make_rtc_config() {
    rtc::Configuration cfg;
    for (const auto& url : config().ice_servers) {
        try {
            cfg.iceServers.emplace_back(url);
        } catch (const std::exception& e) {
            log::warn("ignoring invalid ICE server '{}': {}", url, e.what());
        }
    }
    return cfg;
}

Session& Session::instance() {
    static Session s;
    return s;
}

void Session::init(std::string local_name, std::string game_version) {
    std::scoped_lock lock(mutex_);
    if (initialized_) return;
    initialized_ = true;
    local_name_ = std::move(local_name);
    game_version_ = std::move(game_version);
    direct_port_ = config().direct_port;
    local_addresses_ = list_local_ipv4();
    init_rtc_logging();
    build::set_sender([](const std::vector<uint8_t>& frame, const std::string& except) {
        return Session::instance().send_build_op(frame, except);
    });
    ticker_ = std::jthread([this](std::stop_token st) { tick_loop(st); });
}

void Session::set_local_name(std::string name) {
    std::scoped_lock lock(mutex_);
    if (!name.empty()) local_name_ = std::move(name);
}

void Session::refresh_local_addresses() {
    auto addrs = list_local_ipv4();
    std::scoped_lock lock(mutex_);
    local_addresses_ = std::move(addrs);
}

void Session::reset_locked(SessionMode mode, ConnectionKind kind, std::string room) {
    mode_ = mode;
    kind_ = kind;
    room_ = std::move(room);
    error_.clear();
    my_signal_id_.clear();
    host_signal_id_.clear();
    roster_.clear();
    pending_p2p_id_.clear();
    p2p_local_code_.clear();
    p2p_gathering_ = false;
    p2p_waiting_answer_ = false;
    iroh_busy_ = false;
    ++generation_;
}

void Session::close_listener_locked(uintptr_t& out_sock, std::thread& out_thread) {
    out_sock = listen_sock_;
    listen_sock_ = ~uintptr_t{0};
    out_thread = std::move(accept_thread_);
}

// ------------------------------------------------------------------ Mode 1: Direct TCP (Radmin/VPN/LAN)
bool Session::host_direct(uint16_t port) {
    if (port == 0) port = 7777;
    leave("nova sala");
    if (!ensure_winsock()) {
        std::scoped_lock lock(mutex_);
        error_ = "Falha ao inicializar rede do Windows (Winsock).";
        status_ = "Erro";
        return false;
    }

    uintptr_t sock = ~uintptr_t{0};
    uint16_t bound = 0;
    std::string open_err;
    if (!open_listener(false, port, sock, bound, open_err)) {
        std::scoped_lock lock(mutex_);
        error_ = open_err;
        status_ = "Erro";
        return false;
    }
    const SOCKET s = static_cast<SOCKET>(sock);

    auto addrs = list_local_ipv4();
    const std::string room_label = addrs.empty() ? std::format("Direto :{}", port) : std::format("{}:{}", addrs.front().ip, port);

    uint64_t gen = 0;
    {
        std::scoped_lock lock(mutex_);
        reset_locked(SessionMode::Hosting, ConnectionKind::Direct, room_label);
        direct_port_ = port;
        local_addresses_ = std::move(addrs);
        listen_sock_ = static_cast<uintptr_t>(s);
        status_ = std::format("Servidor aberto na porta {}. Passe seu IP (Radmin/VPN/LAN) aos amigos.", port);
        gen = generation_;
        accept_thread_ = std::thread([this, gen, sock = static_cast<uintptr_t>(s)] { accept_loop(gen, sock); });
    }
    log::info("direct: listening on 0.0.0.0:{}", port);
    post_session_event();
    return true;
}

bool Session::open_listener(bool loopback_only, uint16_t port, uintptr_t& out_sock, uint16_t& bound_port, std::string& err) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        err = std::format("Não foi possível criar socket TCP (erro {}).", WSAGetLastError());
        return false;
    }
    if (!loopback_only) {
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(loopback_only ? INADDR_LOOPBACK : INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        const int e = WSAGetLastError();
        closesocket(s);
        err = e == WSAEADDRINUSE ? std::format("A porta {} já está em uso. Escolha outra porta (ex.: {}).", port, port + 1)
                                 : std::format("Não foi possível abrir a porta {} (erro {}).", port, e);
        return false;
    }
    if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
        const int e = WSAGetLastError();
        closesocket(s);
        err = std::format("Falha ao escutar na porta {} (erro {}).", port, e);
        return false;
    }
    sockaddr_in actual{};
    int len = sizeof(actual);
    getsockname(s, reinterpret_cast<sockaddr*>(&actual), &len);
    bound_port = ntohs(actual.sin_port);
    out_sock = static_cast<uintptr_t>(s);
    return true;
}

void Session::accept_loop(uint64_t gen, uintptr_t listen_sock) {
    const SOCKET ls = static_cast<SOCKET>(listen_sock);
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{0, 200000};
        const int sel = select(0, &rfds, nullptr, nullptr, &tv);
        {
            std::scoped_lock lock(mutex_);
            if (gen != generation_ || listen_sock_ != listen_sock) break;
        }
        if (sel == SOCKET_ERROR) break;
        if (sel == 0) continue;

        sockaddr_in peer_addr{};
        int peer_len = sizeof(peer_addr);
        SOCKET client = accept(ls, reinterpret_cast<sockaddr*>(&peer_addr), &peer_len);
        if (client == INVALID_SOCKET) {
            std::scoped_lock lock(mutex_);
            if (gen != generation_ || listen_sock_ != listen_sock) break;
            continue;
        }

        char ip_buf[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &peer_addr.sin_addr, ip_buf, sizeof(ip_buf));
        std::string peer_id;
        LocalIdentity me;
        bool full = false;
        {
            std::scoped_lock lock(mutex_);
            if (gen != generation_ || mode_ != SessionMode::Hosting) {
                closesocket(client);
                break;
            }
            if (static_cast<int>(links_.size()) >= config().max_peers) {
                full = true;
            } else {
                peer_id = std::format("tcp-{}", next_peer_num_++);
                me.name = local_name_;
                me.role = "host";
                me.game_version = game_version_;
            }
        }
        if (full) {
            log::warn("direct: room full, refusing connection from {}", ip_buf);
            closesocket(client);
            continue;
        }
        log::info("direct: incoming connection from {} as {}", ip_buf, peer_id);

        LinkCallbacks cb;
        cb.on_state = [this](const std::string& id, LinkState st) { on_link_state(id, st); };
        cb.on_message = [this](const std::string& id, const Message& m) { on_link_message(id, m); };
        auto link = PeerLink::create_direct_accepted(peer_id, static_cast<uintptr_t>(client), std::move(me), std::move(cb));
        {
            std::scoped_lock lock(mutex_);
            if (gen == generation_ && mode_ == SessionMode::Hosting) {
                links_[peer_id] = link;
            } else {
                link->close("sala fechada");
            }
        }
    }
}

bool Session::join_direct(const std::string& address) {
    std::string host;
    uint16_t port = config().direct_port;
    std::string err;
    if (!parse_host_port(address, port, host, port, err)) {
        std::scoped_lock lock(mutex_);
        error_ = err;
        return false;
    }

    leave("trocando de sala");
    const std::string formatted = std::format("{}:{}", host, port);
    LocalIdentity me;
    {
        std::scoped_lock lock(mutex_);
        reset_locked(SessionMode::Joining, ConnectionKind::Direct, formatted);
        direct_port_ = port;
        host_signal_id_ = "host";
        status_ = "Conectando a " + formatted + "...";
        me.name = local_name_;
        me.role = "guest";
        me.game_version = game_version_;
    }

    LinkCallbacks cb;
    cb.on_state = [this](const std::string& id, LinkState st) { on_link_state(id, st); };
    cb.on_message = [this](const std::string& id, const Message& m) { on_link_message(id, m); };
    auto link = PeerLink::create_direct_connect("host", host, port, std::move(me), std::move(cb));
    {
        std::scoped_lock lock(mutex_);
        links_["host"] = link;
    }
    log::info("direct: connecting to {}", formatted);
    post_session_event();
    return true;
}

// ------------------------------------------------------------------ Mode 4: Quick invite (iroh)
void Session::host_iroh() {
    leave("nova sala");
    if (!ensure_winsock()) {
        std::scoped_lock lock(mutex_);
        error_ = "Falha ao inicializar rede do Windows (Winsock).";
        status_ = "Erro";
        return;
    }
    // Guests arrive through the iroh tunnel, which connects to this loopback-only listener.
    uintptr_t sock = ~uintptr_t{0};
    uint16_t port = 0;
    std::string err;
    if (!open_listener(true, 0, sock, port, err)) {
        std::scoped_lock lock(mutex_);
        error_ = err;
        status_ = "Erro";
        return;
    }
    uint64_t gen = 0;
    {
        std::scoped_lock lock(mutex_);
        reset_locked(SessionMode::Hosting, ConnectionKind::Iroh, "Convite rápido");
        listen_sock_ = sock;
        iroh_busy_ = true;
        status_ = "Gerando convite (conectando à rede iroh)...";
        gen = generation_;
        accept_thread_ = std::thread([this, gen, sock] { accept_loop(gen, sock); });
    }
    post_session_event();
    log::info("iroh: host loopback listener on 127.0.0.1:{}", port);

    std::thread([this, gen, port] {
        cts4p_iroh_set_logger(&iroh_log);
        char ticket[256]{};
        char err_buf[512]{};
        const bool ok = cts4p_iroh_host(port, ticket, sizeof(ticket), err_buf, sizeof(err_buf)) != 0;
        bool stale = false;
        bool stop_stale = false;
        {
            std::scoped_lock lock(mutex_);
            stale = gen != generation_;
            // A newer quick-invite start closes this endpoint itself (starts are serialized in Rust).
            stop_stale = stale && ok && (kind_ != ConnectionKind::Iroh || mode_ == SessionMode::Idle);
            if (!stale) {
                iroh_busy_ = false;
                if (ok) {
                    p2p_local_code_ = ticket;
                    status_ = "Convite pronto! Já foi copiado: mande para seu amigo colar em 'Entrar'.";
                } else {
                    error_ = err_buf;
                    status_ = "Erro";
                }
            }
        }
        if (stale) {
            if (stop_stale) cts4p_iroh_stop();
            return;
        }
        if (ok) {
            const bool copied = write_clipboard_text(ticket);
            notice(copied ? "Convite copiado! Cole no Discord/WhatsApp." : "Convite pronto! Clique em Copiar.");
            bridge::post_event(json{{"ev", "iroh_ticket"}, {"ticket", ticket}, {"copied", copied}});
        } else {
            leave("falha no iroh");
            std::scoped_lock lock(mutex_);
            error_ = err_buf;
            status_ = "Erro";
        }
        post_session_event();
    }).detach();
}

bool Session::join_iroh(const std::string& raw_ticket) {
    std::string ticket = trim(raw_ticket);
    if (ticket.empty()) ticket = trim(read_clipboard_text());
    if (ticket.empty() || !cts4p_iroh_ticket_valid(ticket.c_str())) {
        std::scoped_lock lock(mutex_);
        error_ = ticket.empty() ? "Cole o convite (CTS4P-I1-...) que o host enviou."
                                : "Convite inválido. Peça para o host copiar de novo (começa com CTS4P-I1-).";
        return false;
    }
    leave("trocando de sala");
    if (!ensure_winsock()) {
        std::scoped_lock lock(mutex_);
        error_ = "Falha ao inicializar rede do Windows (Winsock).";
        return false;
    }
    uint64_t gen = 0;
    {
        std::scoped_lock lock(mutex_);
        reset_locked(SessionMode::Joining, ConnectionKind::Iroh, "Convite rápido");
        host_signal_id_ = "host";
        iroh_busy_ = true;
        status_ = "Procurando o host pela internet...";
        gen = generation_;
    }
    post_session_event();

    // Binding the endpoint touches the network stack: keep it off the render/UI thread.
    std::thread([this, gen, ticket] {
        cts4p_iroh_set_logger(&iroh_log);
        uint16_t port = 0;
        char err_buf[512]{};
        if (!cts4p_iroh_join(ticket.c_str(), &port, err_buf, sizeof(err_buf))) {
            {
                std::scoped_lock lock(mutex_);
                if (gen != generation_) return;
                mode_ = SessionMode::Idle;
                iroh_busy_ = false;
                error_ = err_buf;
                status_ = "Erro";
            }
            post_session_event();
            return;
        }
        LocalIdentity me;
        {
            std::scoped_lock lock(mutex_);
            if (gen != generation_) {
                // Left (or switched rooms) while binding: drop this tunnel unless a new iroh session owns it.
                if (kind_ != ConnectionKind::Iroh || mode_ == SessionMode::Idle) cts4p_iroh_stop();
                return;
            }
            me.name = local_name_;
            me.role = "guest";
            me.game_version = game_version_;
        }
        LinkCallbacks cb;
        cb.on_state = [this](const std::string& id, LinkState st) { on_link_state(id, st); };
        cb.on_message = [this](const std::string& id, const Message& m) { on_link_message(id, m); };
        auto link = PeerLink::create_direct_connect("host", "127.0.0.1", port, std::move(me), std::move(cb));
        {
            std::scoped_lock lock(mutex_);
            if (gen == generation_) links_["host"] = link;
            else link->close("cancelado");
        }
        log::info("iroh: guest tunnel on 127.0.0.1:{}", port);
        post_session_event();
    }).detach();
    return true;
}

// ------------------------------------------------------------------ Mode 2: Serverless P2P (Copy/Paste WebRTC)
void Session::host_p2p_manual() {
    leave("nova sala");
    {
        std::scoped_lock lock(mutex_);
        reset_locked(SessionMode::Hosting, ConnectionKind::P2PManual, "P2P");
        status_ = "Gerando convite P2P...";
    }
    p2p_new_invite();
    post_session_event();
}

void Session::p2p_new_invite() {
    std::shared_ptr<PeerLink> old_pending;
    uint64_t gen = 0;
    std::string peer_id;
    LocalIdentity me;
    {
        std::scoped_lock lock(mutex_);
        if (mode_ != SessionMode::Hosting || kind_ != ConnectionKind::P2PManual) return;
        if (!pending_p2p_id_.empty()) {
            if (auto it = links_.find(pending_p2p_id_); it != links_.end() && it->second->state() != LinkState::Ready) {
                old_pending = it->second;
                links_.erase(it);
            }
        }
        if (static_cast<int>(links_.size()) >= config().max_peers) {
            error_ = "Sala cheia (limite de jogadores atingido).";
            return;
        }
        peer_id = std::format("p2p-{}", next_peer_num_++);
        pending_p2p_id_ = peer_id;
        p2p_local_code_.clear();
        p2p_gathering_ = true;
        p2p_waiting_answer_ = false;
        p2p_gather_started_ = Clock::now();
        error_.clear();
        status_ = "Coletando endereço P2P (STUN)...";
        gen = generation_;
        me.name = local_name_;
        me.role = "host";
        me.game_version = game_version_;
    }
    if (old_pending) old_pending->close("convite substituído");

    LinkCallbacks cb;
    cb.on_gathering_done = [this, gen](const std::string& id, const std::string& type, const std::string& sdp) {
        on_p2p_gathered(gen, id, type, sdp);
    };
    cb.on_state = [this](const std::string& id, LinkState st) { on_link_state(id, st); };
    cb.on_message = [this](const std::string& id, const Message& m) { on_link_message(id, m); };

    try {
        auto link = PeerLink::create(peer_id, /*offerer=*/true, make_rtc_config(), std::move(me), std::move(cb));
        std::scoped_lock lock(mutex_);
        if (gen == generation_) links_[peer_id] = link;
    } catch (const std::exception& e) {
        std::scoped_lock lock(mutex_);
        error_ = std::string("Falha ao criar convite P2P: ") + e.what();
        p2p_gathering_ = false;
    }
}

bool Session::p2p_accept_answer(const std::string& answer_code) {
    std::string err;
    auto packet = p2p_code::decode(answer_code, err);
    if (!packet) {
        std::scoped_lock lock(mutex_);
        error_ = err;
        return false;
    }
    if (packet->type != "answer") {
        std::scoped_lock lock(mutex_);
        error_ = "Esse código é um CONVITE (CTS4P-O1-). Cole aqui a RESPOSTA (CTS4P-A1-) que seu amigo enviou.";
        return false;
    }
    std::shared_ptr<PeerLink> link;
    {
        std::scoped_lock lock(mutex_);
        if (mode_ != SessionMode::Hosting || kind_ != ConnectionKind::P2PManual || pending_p2p_id_.empty()) {
            error_ = "Nenhum convite P2P aguardando resposta.";
            return false;
        }
        auto it = links_.find(pending_p2p_id_);
        if (it == links_.end()) {
            error_ = "Convite expirou. Crie um novo convite P2P.";
            return false;
        }
        link = it->second;
        error_.clear();
        p2p_waiting_answer_ = false;
        status_ = "Conectando P2P com " + (packet->name.empty() ? "amigo" : packet->name) + "...";
    }
    link->handle_signal(json{{"kind", "description"}, {"type", "answer"}, {"sdp", packet->sdp}});
    log::info("p2p-manual: accepted answer for {}", link->id());
    return true;
}

bool Session::join_p2p_manual(const std::string& offer_code) {
    std::string err;
    auto packet = p2p_code::decode(offer_code, err);
    if (!packet) {
        std::scoped_lock lock(mutex_);
        error_ = err;
        return false;
    }
    if (packet->type != "offer") {
        std::scoped_lock lock(mutex_);
        error_ = "Esse código é uma RESPOSTA (CTS4P-A1-). Cole aqui o CONVITE (CTS4P-O1-) que o host enviou.";
        return false;
    }
    leave("trocando de sala");
    uint64_t gen = 0;
    LocalIdentity me;
    {
        std::scoped_lock lock(mutex_);
        reset_locked(SessionMode::Joining, ConnectionKind::P2PManual, "P2P");
        host_signal_id_ = "host";
        pending_p2p_id_ = "host";
        p2p_gathering_ = true;
        p2p_gather_started_ = Clock::now();
        status_ = "Gerando resposta P2P...";
        gen = generation_;
        me.name = local_name_;
        me.role = "guest";
        me.game_version = game_version_;
    }

    LinkCallbacks cb;
    cb.on_gathering_done = [this, gen](const std::string& id, const std::string& type, const std::string& sdp) {
        on_p2p_gathered(gen, id, type, sdp);
    };
    cb.on_state = [this](const std::string& id, LinkState st) { on_link_state(id, st); };
    cb.on_message = [this](const std::string& id, const Message& m) { on_link_message(id, m); };

    try {
        auto link = PeerLink::create("host", /*offerer=*/false, make_rtc_config(), std::move(me), std::move(cb));
        {
            std::scoped_lock lock(mutex_);
            if (gen == generation_) links_["host"] = link;
        }
        link->handle_signal(json{{"kind", "description"}, {"type", "offer"}, {"sdp", packet->sdp}});
    } catch (const std::exception& e) {
        std::scoped_lock lock(mutex_);
        error_ = std::string("Falha ao processar convite P2P: ") + e.what();
        status_ = "Erro";
        mode_ = SessionMode::Idle;
        p2p_gathering_ = false;
        return false;
    }
    post_session_event();
    return true;
}

void Session::on_p2p_gathered(uint64_t gen, const std::string& id, const std::string& type, const std::string& sdp) {
    std::string my_name;
    SessionMode mode = SessionMode::Idle;
    {
        std::scoped_lock lock(mutex_);
        if (gen != generation_ || id != pending_p2p_id_ || !p2p_gathering_) return;
        my_name = local_name_;
        mode = mode_;
    }
    const std::string code = p2p_code::encode({type, sdp, my_name});
    std::scoped_lock lock(mutex_);
    if (gen != generation_ || id != pending_p2p_id_) return;
    p2p_gathering_ = false;
    if (code.empty()) {
        error_ = "Não foi possível gerar o código P2P.";
        return;
    }
    p2p_local_code_ = code;
    if (mode == SessionMode::Hosting) {
        p2p_waiting_answer_ = true;
        status_ = "Convite pronto! Copie e envie para o seu amigo.";
    } else {
        status_ = "Resposta pronta! Copie e envie de volta para o host.";
    }
    log::info("p2p-manual: {} code ready ({} chars)", type, code.size());
}

// ------------------------------------------------------------------ Mode 3: Signaling Room (CTS-XXXX)
void Session::host() {
    leave("nova sala");
    {
        std::scoped_lock lock(mutex_);
        reset_locked(SessionMode::Hosting, ConnectionKind::Signaling, generate_room_code());
        host_retries_ = 0;
        status_ = "Criando sala...";
    }
    std::string room;
    {
        std::scoped_lock lock(mutex_);
        room = room_;
    }
    connect_signaling(room, "host");
    post_session_event();
}

void Session::join(const std::string& room_code) {
    auto code = normalize_room_code(room_code);
    if (!code) {
        std::scoped_lock lock(mutex_);
        error_ = "Código inválido. Use o formato CTS-XXXX.";
        return;
    }
    leave("trocando de sala");
    {
        std::scoped_lock lock(mutex_);
        reset_locked(SessionMode::Joining, ConnectionKind::Signaling, *code);
        status_ = "Procurando sala " + *code + "...";
    }
    connect_signaling(*code, "guest");
    post_session_event();
}

void Session::connect_signaling(const std::string& room, const std::string& role) {
    auto client = std::make_shared<SignalingClient>();
    uint64_t gen = 0;
    std::string name;
    {
        std::scoped_lock lock(mutex_);
        gen = generation_;
        name = local_name_;
        signaling_ = client;
    }
    SignalingClient::Callbacks cb;
    cb.on_message = [this, gen](const json& msg) { on_signal_message(gen, msg); };
    cb.on_closed = [this, gen](const std::string& reason) { on_signal_closed(gen, reason); };
    if (!client->connect(config().signaling_url, room, role, name, std::move(cb))) {
        std::scoped_lock lock(mutex_);
        error_ = "URL de sinalização inválida: " + config().signaling_url;
        status_ = "Erro";
        mode_ = SessionMode::Idle;
    }
}

void Session::on_signal_message(uint64_t gen, const json& msg) {
    const std::string t = msg.value("t", "");
    std::shared_ptr<PeerLink> link;
    bool create_offer = false;
    bool retry_host = false;
    bool notify_idle = false;
    std::string remote;
    {
        std::scoped_lock lock(mutex_);
        if (gen != generation_) return;
        if (t == "welcome") {
            my_signal_id_ = msg.value("id", "");
            if (msg.contains("host") && msg["host"].is_string()) host_signal_id_ = msg["host"].get<std::string>();
            status_ = mode_ == SessionMode::Hosting ? "Sala " + room_ + " aberta. Passe o código para o outro jogador."
                                                    : "Sala encontrada. Conectando ao host...";
            log::info("signaling: {} room {}", mode_ == SessionMode::Hosting ? "hosting" : "joined", room_);
            return;
        }
        if (t == "error") {
            const std::string code = msg.value("code", "");
            if (code == "room_taken" && mode_ == SessionMode::Hosting && host_retries_ < kMaxHostRetries) {
                ++host_retries_;
                room_ = generate_room_code();
                ++generation_;
                retry_host = true;
            } else {
                error_ = code == "no_host"     ? "Sala não encontrada (código errado ou host offline)."
                         : code == "room_full" ? "Sala cheia."
                                               : "Servidor de sinalização: " + msg.value("message", code);
                status_ = "Erro";
                mode_ = SessionMode::Idle;
                ++generation_;
                notify_idle = true;
            }
        } else if (t == "peer_joined" && mode_ == SessionMode::Hosting) {
            remote = msg.value("id", "");
            if (remote.empty() || links_.contains(remote)) return;
            if (static_cast<int>(links_.size()) >= config().max_peers) {
                log::warn("room full, ignoring peer {}", remote);
                return;
            }
            create_offer = true;
        } else if (t == "signal") {
            remote = msg.value("from", "");
            if (auto it = links_.find(remote); it != links_.end()) link = it->second;
            else if (mode_ == SessionMode::Joining && remote == host_signal_id_) create_offer = false;  // answerer below
            else return;
        } else if (t == "peer_left") {
            remote = msg.value("id", "");
            if (auto it = links_.find(remote); it != links_.end()) link = it->second;
        } else if (t == "room_closed") {
            error_ = "O host fechou a sala.";
            status_ = "Desconectado";
        }
    }

    if (notify_idle) {
        post_session_event();
        return;
    }
    if (retry_host) {
        std::string room;
        {
            std::scoped_lock lock(mutex_);
            room = room_;
        }
        log::info("room code taken, retrying with {}", room);
        connect_signaling(room, "host");
        return;
    }
    if (t == "peer_joined" && create_offer) {
        make_link(remote, /*offerer=*/true);
        notice(msg.value("name", "Alguém") + " está entrando...");
    } else if (t == "signal") {
        if (!link) link = make_link(remote, /*offerer=*/false);
        if (link && msg.contains("data")) link->handle_signal(msg["data"]);
    } else if (t == "peer_left" && link) {
        link->close("saiu");
    } else if (t == "room_closed") {
        leave("sala fechada");
    }
}

void Session::on_signal_closed(uint64_t gen, const std::string& reason) {
    bool notify_idle = false;
    {
        std::scoped_lock lock(mutex_);
        if (gen != generation_ || mode_ == SessionMode::Idle) return;
        // Once P2P links are up the signaling server is no longer needed.
        bool any_ready = false;
        for (const auto& [id, link] : links_) any_ready |= link->state() == LinkState::Ready;
        if (!any_ready) {
            error_ = "Sem conexão com o servidor de sinalização (" + reason +
                     "). Dica: use o modo 'Direto / VPN' (Radmin/Tailscale/LAN) ou 'P2P Direto' sem servidor.";
            status_ = "Erro";
            mode_ = SessionMode::Idle;
            ++generation_;
            notify_idle = true;
        }
    }
    if (notify_idle) post_session_event();
}

std::shared_ptr<PeerLink> Session::make_link(const std::string& remote_id, bool offerer) {
    std::shared_ptr<SignalingClient> sig;
    LocalIdentity me;
    {
        std::scoped_lock lock(mutex_);
        sig = signaling_;
        me.name = local_name_;
        me.role = mode_ == SessionMode::Hosting ? "host" : "guest";
        me.game_version = game_version_;
    }
    LinkCallbacks cb;
    std::weak_ptr<SignalingClient> weak_sig = sig;
    cb.send_signal = [weak_sig, remote_id](const json& data) {
        if (auto s = weak_sig.lock()) s->send(json{{"t", "signal"}, {"to", remote_id}, {"data", data}});
    };
    cb.on_state = [this](const std::string& id, LinkState s) { on_link_state(id, s); };
    cb.on_message = [this](const std::string& id, const Message& m) { on_link_message(id, m); };

    std::shared_ptr<PeerLink> link;
    try {
        link = PeerLink::create(remote_id, offerer, make_rtc_config(), std::move(me), std::move(cb));
    } catch (const std::exception& e) {
        log::error("could not create peer connection: {}", e.what());
        return nullptr;
    }
    std::scoped_lock lock(mutex_);
    links_[remote_id] = link;
    return link;
}

void Session::on_link_state(const std::string& id, LinkState s) {
    std::string name;
    bool notify_idle = false;
    bool stop_iroh = false;
    {
        std::scoped_lock lock(mutex_);
        auto it = links_.find(id);
        if (it == links_.end()) return;
        name = it->second->info().name;
        if (s == LinkState::Ready) {
            if (id == pending_p2p_id_) {
                pending_p2p_id_.clear();
                p2p_local_code_.clear();
                p2p_gathering_ = false;
                p2p_waiting_answer_ = false;
            }
            if (kind_ == ConnectionKind::Iroh) iroh_busy_ = false;
            status_ = mode_ == SessionMode::Hosting ? "Sala " + room_ + " - jogador conectado!" : "Conectado ao host!";
        } else if (terminal(s) && mode_ == SessionMode::Joining && id == host_signal_id_) {
            status_ = "Conexão com o host encerrada";
            if (s != LinkState::Closed) error_ = it->second->info().error;
            if (kind_ == ConnectionKind::Iroh) {
                // The tunnel knows why (host unreachable, relay down...); TCP only sees a reset.
                const json st = iroh_status();
                const std::string why = st.is_object() ? st.value("error", "") : "";
                if (!why.empty() && st.value("state", "") == "failed") error_ = why;
                iroh_busy_ = false;
                stop_iroh = true;
            }
            if (kind_ == ConnectionKind::Direct || kind_ == ConnectionKind::P2PManual || kind_ == ConnectionKind::Iroh) {
                mode_ = SessionMode::Idle;
                p2p_local_code_.clear();
                p2p_gathering_ = false;
                p2p_waiting_answer_ = false;
                notify_idle = true;
            }
        } else if (terminal(s) && id == pending_p2p_id_) {
            pending_p2p_id_.clear();
            p2p_gathering_ = false;
            p2p_waiting_answer_ = false;
            if (s != LinkState::Closed && !it->second->info().error.empty()) error_ = it->second->info().error;
        }
    }
    if (stop_iroh) cts4p_iroh_stop();
    if (name.empty()) name = "Jogador";
    std::shared_ptr<PeerLink> link;
    std::string role;
    {
        std::scoped_lock lock(mutex_);
        if (auto it = links_.find(id); it != links_.end()) link = it->second;
        if (terminal(s)) compat_.erase(id);
    }
    if (terminal(s)) sync::SaveTransfer::instance().on_peer_gone(id);
    if (link) role = link->info().role;
    if (s == LinkState::Ready) {
        add_chat({"", name + " entrou na sala", true, std::chrono::system_clock::now()});
        notice(name + " conectado");
        if (link) send_manifest(link);
        bridge::post_event(json{{"ev", "peer_ready"}, {"id", id}, {"name", name}, {"role", role}});
    } else if (terminal(s)) {
        add_chat({"", name + " saiu (" + std::string(state_name(s)) + ")", true, std::chrono::system_clock::now()});
        bridge::post_event(json{{"ev", "peer_left"}, {"id", id}, {"name", name}, {"reason", state_name(s)}});
    }
    if (notify_idle) post_session_event();
}

void Session::send_manifest(const std::shared_ptr<PeerLink>& link) {
    const auto env = diag::cached();
    const auto bytes = sync::encode(sync::from_environment(*env));
    const std::string payload(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (payload.size() > kMaxMessageSize - kHeaderSize) {
        log::warn("manifest too large to send ({} bytes, {} mods)", payload.size(), env->mods.size());
        return;
    }
    link->send(MsgType::Manifest, payload);
    log::info("manifest sent to {} ({} packs, {} mods, {} bytes)", link->id(), env->packs.size(), env->mods.size(), payload.size());
}

void Session::on_manifest(const std::shared_ptr<PeerLink>& link, const Message& m) {
    auto remote = sync::decode(m.payload.data(), m.payload.size());
    if (!remote) {
        log::warn("invalid manifest from {}", link->id());
        return;
    }
    const std::string name = link->info().name;
    sync::CompatReport report = sync::compare(sync::from_environment(*diag::cached()), *remote, name);
    log::info("compat with {}: {}", name, report.summary());
    if (!report.fully_compatible()) notice("Atenção (" + name + "): " + report.summary());
    auto first = [](const std::vector<std::string>& v) {
        return std::vector<std::string>(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(v.size(), 50)));
    };
    bridge::post_event(json{{"ev", "compat"},
                            {"id", link->id()},
                            {"name", name},
                            {"compatible", report.fully_compatible()},
                            {"game_version_matches", report.game_version_matches()},
                            {"summary", report.summary()},
                            {"packs_missing_here", report.packs_missing_here},
                            {"packs_missing_there", report.packs_missing_there},
                            {"mods_missing_here", first(report.mods_missing_here)},
                            {"mods_missing_there", first(report.mods_missing_there)},
                            {"mods_different", first(report.mods_different)}});
    std::scoped_lock lock(mutex_);
    compat_[link->id()] = std::move(report);
}

bool Session::send_game(const std::string& target, uint8_t msg_type, const std::string& payload, bool reliable) {
    if (!is_gameplay(static_cast<MsgType>(msg_type))) return false;
    std::vector<std::shared_ptr<PeerLink>> targets;
    {
        std::scoped_lock lock(mutex_);
        for (const auto& [id, link] : links_)
            if ((target.empty() || id == target) && link->state() == LinkState::Ready) targets.push_back(link);
    }
    bool ok = !targets.empty();
    for (auto& link : targets) ok = link->send(static_cast<MsgType>(msg_type), payload, reliable) && ok;
    return ok;
}

bool Session::send_build_op(const std::vector<uint8_t>& frame, const std::string& except_peer) {
    const std::string payload(reinterpret_cast<const char*>(frame.data()), frame.size());
    bool any = false;
    for (auto& link : ready_links()) {
        if (link->id() == except_peer) continue;
        any = link->send(MsgType::BuildOp, payload) || any;
    }
    return any;
}

std::vector<std::shared_ptr<PeerLink>> Session::ready_links() const {
    std::scoped_lock lock(mutex_);
    std::vector<std::shared_ptr<PeerLink>> out;
    for (const auto& [id, link] : links_)
        if (link->state() == LinkState::Ready) out.push_back(link);
    return out;
}

SessionMode Session::mode() const {
    std::scoped_lock lock(mutex_);
    return mode_;
}

void Session::post_session_event() {
    std::string mode, room, name;
    {
        std::scoped_lock lock(mutex_);
        mode = mode_ == SessionMode::Hosting ? "host" : mode_ == SessionMode::Joining ? "guest" : "idle";
        room = room_;
        name = local_name_;
    }
    bridge::post_event(json{{"ev", "session"}, {"mode", mode}, {"room", room}, {"local_name", name}});
}

void Session::on_link_message(const std::string& id, const Message& m) {
    if (m.type == MsgType::BuildOp) {
        build::on_remote_op(id, reinterpret_cast<const uint8_t*>(m.payload.data()), m.payload.size(), mode() == SessionMode::Hosting);
        return;
    }
    if (is_gameplay(m.type)) {
        bridge::post_net_recv(id, static_cast<uint8_t>(m.type), m.payload);
        return;
    }
    if (m.type == MsgType::Manifest || (m.type >= MsgType::SaveBegin && m.type <= MsgType::SaveResult)) {
        std::shared_ptr<PeerLink> link;
        {
            std::scoped_lock lock(mutex_);
            if (auto it = links_.find(id); it != links_.end()) link = it->second;
        }
        if (!link) return;
        if (m.type == MsgType::Manifest) on_manifest(link, m);
        else sync::SaveTransfer::instance().on_message(link, m);
        return;
    }
    if (m.type == MsgType::Chat) {
        const json j = json::parse(m.payload_string(), nullptr, false);
        if (!j.is_object()) return;
        std::string from = j.value("from", "?");
        std::string text = j.value("text", "");
        if (text.empty()) return;
        if (text.size() > kMaxChatChars) text.resize(kMaxChatChars);

        std::vector<std::shared_ptr<PeerLink>> relay;
        {
            std::scoped_lock lock(mutex_);
            if (mode_ == SessionMode::Hosting) {
                auto it = links_.find(id);
                if (it != links_.end()) from = it->second->info().name;  // host vouches for the sender name
                for (const auto& [other_id, link] : links_)
                    if (other_id != id) relay.push_back(link);
            }
        }
        const std::string out = json{{"from", from}, {"text", text}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        for (auto& link : relay) link->send(MsgType::Chat, out);
        add_chat({from, text, false, std::chrono::system_clock::now()});
        notice(from + ": " + text);
    } else if (m.type == MsgType::Roster) {
        const json j = json::parse(m.payload_string(), nullptr, false);
        if (!j.is_array()) return;
        std::vector<RosterEntry> roster;
        for (const auto& e : j) {
            if (e.is_object()) roster.push_back({e.value("name", "?"), e.value("role", "?"), e.value("rtt_ms", -1.0)});
        }
        std::scoped_lock lock(mutex_);
        roster_ = std::move(roster);
    }
}

void Session::send_chat(const std::string& raw) {
    std::string text = raw;
    if (text.empty()) return;
    if (text.size() > kMaxChatChars) text.resize(kMaxChatChars);
    std::vector<std::shared_ptr<PeerLink>> targets;
    std::string me;
    {
        std::scoped_lock lock(mutex_);
        me = local_name_;
        for (const auto& [id, link] : links_)
            if (link->state() == LinkState::Ready) targets.push_back(link);
    }
    const std::string out = json{{"from", me}, {"text", text}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    for (auto& link : targets) link->send(MsgType::Chat, out);
    add_chat({me, text, false, std::chrono::system_clock::now()});
}

void Session::leave(const std::string& reason) {
    std::vector<std::shared_ptr<PeerLink>> links;
    std::shared_ptr<SignalingClient> sig;
    uintptr_t listen_sock = ~uintptr_t{0};
    std::thread accept_t;
    bool was_active = false;
    bool stop_iroh = false;
    {
        std::scoped_lock lock(mutex_);
        for (auto& [id, link] : links_) links.push_back(link);
        links_.clear();
        compat_.clear();
        sig.swap(signaling_);
        close_listener_locked(listen_sock, accept_t);
        was_active = mode_ != SessionMode::Idle;
        stop_iroh = kind_ == ConnectionKind::Iroh && was_active;
        iroh_busy_ = false;
        if (was_active) status_ = "Desconectado";
        mode_ = SessionMode::Idle;
        roster_.clear();
        pending_p2p_id_.clear();
        p2p_local_code_.clear();
        p2p_gathering_ = false;
        p2p_waiting_answer_ = false;
        ++generation_;
    }
    if (listen_sock != ~uintptr_t{0}) closesocket(static_cast<SOCKET>(listen_sock));
    if (accept_t.joinable()) {
        if (accept_t.get_id() == std::this_thread::get_id()) accept_t.detach();
        else accept_t.join();
    }
    for (auto& link : links) link->close(reason);
    if (stop_iroh) cts4p_iroh_stop();
    if (sig) sig->close();
    if (was_active) post_session_event();
}

void Session::tick_loop(std::stop_token stop) {
    auto next_ping = Clock::now();
    auto next_roster = Clock::now();
    while (!stop.stop_requested()) {
        std::this_thread::sleep_for(kTick);
        const auto now = Clock::now();

        std::vector<std::shared_ptr<PeerLink>> links;
        SessionMode mode;
        ConnectionKind kind;
        std::string me;
        std::string pending_p2p;
        std::shared_ptr<PeerLink> gather_fallback_link;
        uint64_t gather_gen = 0;
        {
            std::scoped_lock lock(mutex_);
            mode = mode_;
            kind = kind_;
            me = local_name_;
            pending_p2p = pending_p2p_id_;
            // Fallback for serverless P2P: if a STUN server is slow, finalize code after 5s with candidates gathered so far.
            if (p2p_gathering_ && !pending_p2p_id_.empty() && now - p2p_gather_started_ >= kManualP2PGatherFallback) {
                if (auto it = links_.find(pending_p2p_id_); it != links_.end()) {
                    gather_fallback_link = it->second;
                    gather_gen = generation_;
                }
            }
            // Drop links that ended (kept briefly so the UI can show why).
            std::erase_if(links_, [&](const auto& kv) {
                const PeerInfo info = kv.second->info();
                return terminal(info.state) && now - info.created_at > std::chrono::seconds(3);
            });
            for (auto& [id, link] : links_) links.push_back(link);
        }

        if (gather_fallback_link) {
            auto [type, sdp] = gather_fallback_link->local_description();
            if (!sdp.empty()) on_p2p_gathered(gather_gen, gather_fallback_link->id(), type, sdp);
        }

        for (auto& link : links) {
            const PeerInfo info = link->info();
            if (!terminal(info.state) && info.state != LinkState::Ready) {
                const bool is_manual_pending = (kind == ConnectionKind::P2PManual && link->id() == pending_p2p);
                const auto limit = is_manual_pending ? std::chrono::duration_cast<std::chrono::seconds>(kManualP2PIdleTimeout)
                                   : kind == ConnectionKind::Iroh ? kIrohHandshakeTimeout
                                                                  : kHandshakeTimeout;
                if (now - info.created_at > limit) {
                    link->close(kind == ConnectionKind::Direct ? "tempo esgotado na conexão direta (verifique IP/porta/firewall)"
                                : kind == ConnectionKind::Iroh
                                    ? "tempo esgotado procurando o host (ele ainda está com a sala aberta?)"
                                    : "tempo esgotado no handshake (NAT restritivo? use modo Direto/VPN ou configure TURN)");
                }
            }
        }
        if (now >= next_ping) {
            next_ping = now + kPingEvery;
            for (auto& link : links) link->ping();
        }
        if (mode == SessionMode::Hosting && now >= next_roster) {
            next_roster = now + kRosterEvery;
            json roster = json::array({json{{"name", me}, {"role", "host"}, {"rtt_ms", 0.0}}});
            for (auto& link : links) {
                const PeerInfo info = link->info();
                if (info.state == LinkState::Ready)
                    roster.push_back(json{{"name", info.name}, {"role", "guest"}, {"rtt_ms", info.rtt_ms}});
            }
            const std::string payload = roster.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            for (auto& link : links)
                if (link->state() == LinkState::Ready) link->send(MsgType::Roster, payload);
        }
    }
}

void Session::add_chat(ChatLine line) {
    std::scoped_lock lock(mutex_);
    chat_.push_back(std::move(line));
    while (chat_.size() > kChatHistory) chat_.pop_front();
}

void Session::notice(std::string text) {
    std::scoped_lock lock(mutex_);
    notices_.push_back(std::move(text));
    while (notices_.size() > 8) notices_.pop_front();
}

std::vector<std::string> Session::take_notices() {
    std::scoped_lock lock(mutex_);
    std::vector<std::string> out(notices_.begin(), notices_.end());
    notices_.clear();
    return out;
}

SessionSnapshot Session::snapshot() const {
    std::vector<std::shared_ptr<PeerLink>> links;
    SessionSnapshot s;
    std::shared_ptr<SignalingClient> sig;
    {
        std::scoped_lock lock(mutex_);
        s.mode = mode_;
        s.kind = kind_;
        s.room = room_;
        s.status = status_;
        s.error = error_;
        s.direct_port = direct_port_;
        s.local_addresses = local_addresses_;
        s.p2p_local_code = p2p_local_code_;
        s.p2p_gathering = p2p_gathering_;
        s.p2p_waiting_answer = p2p_waiting_answer_;
        s.iroh_busy = iroh_busy_;
        s.local_name = local_name_;
        s.roster = roster_;
        s.chat.assign(chat_.begin(), chat_.end());
        sig = signaling_;
        for (const auto& [id, link] : links_) links.push_back(link);
    }
    s.signaling_open = sig && sig->is_open();
    if (s.kind == ConnectionKind::Iroh && s.mode != SessionMode::Idle) {
        const json st = iroh_status();
        if (st.is_object()) {
            s.iroh_path = st.value("path", "");
            s.iroh_rtt_ms = s.iroh_path.empty() ? -1.0 : st.value("rtt_ms", -1.0);
        }
    }
    for (auto& link : links) s.peers.push_back(link->info());
    std::scoped_lock lock(mutex_);
    for (const auto& [id, report] : compat_) s.compat.push_back({id, report});
    return s;
}

void Session::shutdown() {
    leave("jogo fechado");
    ticker_.request_stop();
    if (ticker_.joinable()) ticker_.join();
}

}  // namespace cts4p::net
