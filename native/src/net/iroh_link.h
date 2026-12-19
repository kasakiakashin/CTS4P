#pragma once
// C ABI of the Rust static library in native/iroh_link (cts4p_iroh.lib).
// iroh tunnels the regular CTS4P Direct TCP protocol over QUIC: hole punching,
// relay fallback and dial-by-public-key, with no server of ours.
#include <cstddef>
#include <cstdint>

extern "C" {
typedef void (*cts4p_iroh_log_fn)(int32_t level, const char* msg);

void cts4p_iroh_set_logger(cts4p_iroh_log_fn f);
// Host: blocks up to ~20s while the endpoint comes online. Tunnels guests to 127.0.0.1:local_port.
int32_t cts4p_iroh_host(uint16_t local_port, char* ticket, size_t ticket_cap, char* err, size_t err_cap);
// Guest: returns a loopback port to connect the Direct TCP PeerLink to; dials the host in background.
int32_t cts4p_iroh_join(const char* ticket, uint16_t* local_port, char* err, size_t err_cap);
int32_t cts4p_iroh_ticket_valid(const char* ticket);
void cts4p_iroh_stop(void);
// JSON: {"state","role","ticket","error","peers","path","rtt_ms"}
int32_t cts4p_iroh_status(char* buf, size_t cap);
}
