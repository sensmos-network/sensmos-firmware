#pragma once
#include <IPAddress.h>

bool     nw_ip_to_ipv4(const IPAddress& ip, uint8_t out[4]) noexcept;
bool     nw_resolve_ipv4(const char* host, IPAddress& out_ip) noexcept;
bool     nw_resolve_ipv4_bounded(const char* host, IPAddress& out_ip,
                                 uint32_t timeout_ms, bool (*abort_fn)() = nullptr) noexcept;
void     nw_ensure_sysclock() noexcept;
int      nw_parse_http_status_line(const char* line) noexcept;

// Shared, deadline-aware transport for HTTPS requests and probes.
struct NwTlsCtx;
struct NwConn {
    int       sock;
    NwTlsCtx* tls;
    bool      aborted;
    bool      timed_out;
    bool      cert_error;
    bool      eof;
};

int      nw_tcp_connect_bounded(const IPAddress& ip, uint16_t port,
                                unsigned long t0, uint32_t budget_ms,
                                bool (*abort_fn)() = nullptr,
                                uint8_t* out_reason = nullptr) noexcept;
void     nw_conn_init(NwConn& c) noexcept;
bool     nw_conn_open(NwConn& c, const IPAddress& ip, uint16_t port,
                      const char* sni_host, bool use_tls, bool verify_ca,
                      unsigned long t0, uint32_t budget_ms,
                      bool (*abort_fn)() = nullptr) noexcept;
bool     nw_conn_write_all(NwConn& c, const uint8_t* data, size_t len,
                           unsigned long t0, uint32_t budget_ms,
                           bool (*abort_fn)() = nullptr) noexcept;
int      nw_conn_read_some(NwConn& c, uint8_t* buf, size_t cap,
                           unsigned long t0, uint32_t budget_ms,
                           bool (*abort_fn)() = nullptr) noexcept;
void     nw_conn_close(NwConn& c) noexcept;
