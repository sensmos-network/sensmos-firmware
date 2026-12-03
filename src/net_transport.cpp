#include "net_worker.h"
#include "ws_client.h"
#include "ntp_time.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
#include <time.h>
#include <mbedtls/ssl.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/x509.h>
#include "esp_crt_bundle.h"
#include "lwip/dns.h"
#include "lwip/tcpip.h"
#include <lwip/sockets.h>
#include <string.h>

bool nw_ip_to_ipv4(const IPAddress& ip, uint8_t out[4]) noexcept {
    if (!out || ip.type() != IPv4) return false;
    out[0] = ip[0];
    out[1] = ip[1];
    out[2] = ip[2];
    out[3] = ip[3];
    return true;
}

bool nw_resolve_ipv4(const char* host, IPAddress& out_ip) noexcept {
    return nw_resolve_ipv4_bounded(host, out_ip, 5000u, nullptr);
}

// The caller and tcpip each own one bit until they finish. Only the last release
// makes a slot reusable, including when a DNS reply arrives after cancellation.
struct NwDnsSlot {
    unsigned owners;
    uint32_t started, budget, address;
    bool (*abort_fn)();
    char host[254];
};
static NwDnsSlot s_dns_slots[4];
enum : unsigned { DNS_CALLER = 1, DNS_TCPIP = 2 };

static void nw_dns_found_cb(const char*, const ip_addr_t* ip, void* arg) noexcept {
    auto& slot = *static_cast<NwDnsSlot*>(arg);
    slot.address = ip && IP_IS_V4(ip) ? ip4_addr_get_u32(ip_2_ip4(ip)) : 0;
    __atomic_fetch_and(&slot.owners, ~DNS_TCPIP, __ATOMIC_ACQ_REL);
}

static bool nw_dns_expired(const NwDnsSlot& slot) noexcept {
    return (slot.abort_fn && slot.abort_fn()) || (uint32_t)(millis() - slot.started) >= slot.budget;
}

static void nw_dns_submit(void* arg) noexcept {
    auto& slot = *static_cast<NwDnsSlot*>(arg);
    ip_addr_t address;
    if ((__atomic_load_n(&slot.owners, __ATOMIC_ACQUIRE) & DNS_CALLER) && !nw_dns_expired(slot)) {
        err_t err = dns_gethostbyname_addrtype(slot.host, &address, nw_dns_found_cb, arg, LWIP_DNS_ADDRTYPE_IPV4);
        if (err == ERR_INPROGRESS) return;
        if (err == ERR_OK) { nw_dns_found_cb(nullptr, &address, arg); return; }
    }
    nw_dns_found_cb(nullptr, nullptr, arg);
}

bool nw_resolve_ipv4_bounded(const char* host, IPAddress& out_ip,
                             uint32_t timeout_ms, bool (*abort_fn)()) noexcept {
    uint32_t started = millis();
    out_ip = IPAddress((uint32_t)0);
    if (!host || !*host || !timeout_ms || (abort_fn && abort_fn())) return false;
    uint8_t oct[4];
    if (nw_parse_ipv4_strict(host, oct)) {
        out_ip = IPAddress(oct[0], oct[1], oct[2], oct[3]);
        return true;
    }
    size_t len = strnlen(host, sizeof(s_dns_slots[0].host));
    if (len == sizeof(s_dns_slots[0].host)) return false;
    for (auto& slot : s_dns_slots) {
        unsigned empty = 0;
        if (!__atomic_compare_exchange_n(&slot.owners, &empty, DNS_CALLER | DNS_TCPIP, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        memcpy(slot.host, host, len + 1);
        slot.started = started;
        slot.budget = timeout_ms;
        slot.abort_fn = abort_fn;
        if (tcpip_try_callback(nw_dns_submit, &slot) != ERR_OK) {
            __atomic_store_n(&slot.owners, 0u, __ATOMIC_RELEASE);
            return false;
        }
        uint32_t address = 0;
        while (!nw_dns_expired(slot)) {
            if (__atomic_load_n(&slot.owners, __ATOMIC_ACQUIRE) == DNS_CALLER) {
                address = slot.address;
                break;
            }
            uint32_t elapsed = (uint32_t)(millis() - started);
            if (elapsed >= timeout_ms) break;
            uint32_t left = timeout_ms - elapsed;
            vTaskDelay(pdMS_TO_TICKS(left < 10u ? left : 10u) + (portTICK_PERIOD_MS > 1));
        }
        __atomic_fetch_and(&slot.owners, ~DNS_CALLER, __ATOMIC_ACQ_REL);
        out_ip = IPAddress(address);
        return address != 0;
    }
    return false;
}

void nw_ensure_sysclock() noexcept {
    if (time(nullptr) >= 1700000000) return;
    uint32_t e = ws_epoch_now();
    if (e < 1700000000UL && ntp_synced()) e = ntp_unix_time();
    if (e >= 1700000000UL) {
        struct timeval tv = { (time_t)e, 0 };
        settimeofday(&tv, nullptr);
    }
}

int nw_parse_http_status_line(const char* line) noexcept {
    if (!line || strncmp(line, "HTTP/1.", 7) != 0) return 0;
    if ((line[7] != '0' && line[7] != '1') || line[8] != ' ') return 0;
    const char* p = line + 9;
    while (*p == ' ') p++;
    if (p[0] < '1' || p[0] > '5' || p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9') return 0;
    if (p[3] != '\0' && p[3] != ' ') return 0;
    return (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0');
}

// ── Współdzielony, nieblokujący klient TCP/TLS nad lwIP + mbedTLS (N1/N4/N6) ─
struct NwTlsCtx {
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context  entropy;
};

// ESP-IDF installs the trust-bundle verifier in conf. Run it first since it
// clears NOT_TRUSTED when the selected issuer matches a bundle anchor.
static int nw_verify_cert(void* ctx, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
    auto& conf = *static_cast<mbedtls_ssl_config*>(ctx);
    int ret = conf.MBEDTLS_PRIVATE(f_vrfy)(conf.MBEDTLS_PRIVATE(p_vrfy), crt, depth, flags);
    if (ret) return ret;
    time_t epoch = time(nullptr);
    struct tm utc;
    if (epoch < 1700000000 || !gmtime_r(&epoch, &utc)) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    mbedtls_x509_time now = {utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                             utc.tm_hour, utc.tm_min, utc.tm_sec};
    if (mbedtls_x509_time_cmp(&now, &crt->valid_from) < 0) *flags |= MBEDTLS_X509_BADCERT_FUTURE;
    if (mbedtls_x509_time_cmp(&now, &crt->valid_to) > 0) *flags |= MBEDTLS_X509_BADCERT_EXPIRED;
    return 0;
}

static bool nw_cert_failed(int ret, uint32_t flags) {
    return ret == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED || (flags != 0 && flags != UINT32_MAX);
}

static uint32_t nw_remaining_ms(unsigned long t0, uint32_t budget_ms) noexcept {
    uint32_t el = (uint32_t)(millis() - t0);
    return el < budget_ms ? (budget_ms - el) : 0u;
}

static bool nw_conn_check_budget(NwConn& c, unsigned long t0, uint32_t budget_ms,
                                 bool (*abort_fn)(), uint32_t* out_rem) noexcept {
    if (abort_fn && abort_fn()) { c.aborted = true; return false; }
    uint32_t rem = nw_remaining_ms(t0, budget_ms);
    if (rem == 0) { c.timed_out = true; return false; }
    if (out_rem) *out_rem = rem;
    return true;
}

// Waiting for readiness must not enter lwIP a second time after WANT_READ/WRITE.
static void nw_wait_io(uint32_t left_ms) noexcept {
    uint32_t step = left_ms < 10u ? left_ms : 10u;
    vTaskDelay(pdMS_TO_TICKS(step) + (portTICK_PERIOD_MS > 1));
}

static int nw_tls_bio_send(void* ctx, const unsigned char* buf, size_t len) noexcept {
    int ret = lwip_send(*(const int*)ctx, buf, len, MSG_DONTWAIT);
    if (ret < 0) {
        int e = errno;
        return (e == EAGAIN || e == EWOULDBLOCK || e == EINTR)
            ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return ret;
}

static int nw_tls_bio_recv(void* ctx, unsigned char* buf, size_t len) noexcept {
    int ret = lwip_recv(*(const int*)ctx, buf, len, MSG_DONTWAIT);
    if (ret < 0) {
        int e = errno;
        return (e == EAGAIN || e == EWOULDBLOCK || e == EINTR)
            ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return ret;
}

// out_reason: 0 = inny błąd, 1 = abort_fn, 2 = timeout
int nw_tcp_connect_bounded(const IPAddress& ip, uint16_t port,
                           unsigned long t0, uint32_t budget_ms,
                           bool (*abort_fn)(), uint8_t* out_reason) noexcept {
    if (out_reason) *out_reason = 0;
    if (abort_fn && abort_fn()) { if (out_reason) *out_reason = 1; return -1; }
    if (nw_remaining_ms(t0, budget_ms) == 0) { if (out_reason) *out_reason = 2; return -1; }
    uint8_t oct[4];
    if (!nw_ip_to_ipv4(ip, oct) || port == 0) return -1;

    int sock = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) return -1;

    int fl = lwip_fcntl(sock, F_GETFL, 0);
    if (fl < 0 || lwip_fcntl(sock, F_SETFL, fl | O_NONBLOCK) < 0) {
        lwip_close(sock);
        return -1;
    }
    int one = 1;
    lwip_setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = lwip_htons(port);
    memcpy(&dst.sin_addr.s_addr, oct, 4);

    if (lwip_connect(sock, (struct sockaddr*)&dst, sizeof(dst)) == 0) return sock;
    if (errno != EINPROGRESS && errno != EALREADY) { lwip_close(sock); return -1; }

    for (;;) {
        if (abort_fn && abort_fn()) { if (out_reason) *out_reason = 1; break; }
        uint32_t rem = nw_remaining_ms(t0, budget_ms);
        if (rem == 0) { if (out_reason) *out_reason = 2; break; }
        if (rem > 20u) rem = 20u;
        fd_set wfds, efds;
        FD_ZERO(&wfds); FD_ZERO(&efds);
        FD_SET(sock, &wfds); FD_SET(sock, &efds);
        struct timeval tv = { 0, (long)(rem * 1000u) };
        int s = lwip_select(sock + 1, nullptr, &wfds, &efds, &tv);
        if (s < 0) break;
        if (s == 0) continue;
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (lwip_getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
            return sock;
        }
        break;
    }
    lwip_close(sock);
    return -1;
}

void nw_conn_init(NwConn& c) noexcept {
    memset(&c, 0, sizeof(c));
    c.sock = -1;
}

void nw_conn_close(NwConn& c) noexcept {
    if (c.tls) {
        mbedtls_ssl_free(&c.tls->ssl);
        mbedtls_ssl_config_free(&c.tls->conf);
        mbedtls_ctr_drbg_free(&c.tls->drbg);
        mbedtls_entropy_free(&c.tls->entropy);
        free(c.tls);
        c.tls = nullptr;
    }
    if (c.sock >= 0) {
        lwip_close(c.sock);
        c.sock = -1;
    }
}

bool nw_conn_open(NwConn& c, const IPAddress& ip, uint16_t port,
                  const char* sni_host, bool use_tls, bool verify_ca,
                  unsigned long t0, uint32_t budget_ms,
                  bool (*abort_fn)()) noexcept {
    nw_conn_close(c);
    c.aborted = c.timed_out = c.cert_error = c.eof = false;

    uint8_t reason = 0;
    c.sock = nw_tcp_connect_bounded(ip, port, t0, budget_ms, abort_fn, &reason);
    if (c.sock < 0) {
        if (reason == 1) c.aborted = true;
        else if (reason == 2) c.timed_out = true;
        return false;
    }
    if (!use_tls) return true;

    uint32_t rem = 0;
    if (!nw_conn_check_budget(c, t0, budget_ms, abort_fn, &rem)) { nw_conn_close(c); return false; }

    c.tls = (NwTlsCtx*)calloc(1, sizeof(NwTlsCtx));
    if (!c.tls) { nw_conn_close(c); return false; }
    mbedtls_ssl_init(&c.tls->ssl);
    mbedtls_ssl_config_init(&c.tls->conf);
    mbedtls_ctr_drbg_init(&c.tls->drbg);
    mbedtls_entropy_init(&c.tls->entropy);

    static const char kPers[] = "sensmos-nw";
    if (mbedtls_ctr_drbg_seed(&c.tls->drbg, mbedtls_entropy_func, &c.tls->entropy,
                              (const unsigned char*)kPers, sizeof(kPers) - 1) != 0 ||
        mbedtls_ssl_config_defaults(&c.tls->conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        nw_conn_close(c);
        return false;
    }
    mbedtls_ssl_conf_authmode(&c.tls->conf, verify_ca ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_NONE);
    if (verify_ca && esp_crt_bundle_attach(&c.tls->conf) != ESP_OK) {
        nw_conn_close(c);
        return false;
    }
    mbedtls_ssl_conf_rng(&c.tls->conf, mbedtls_ctr_drbg_random, &c.tls->drbg);

    if (mbedtls_ssl_setup(&c.tls->ssl, &c.tls->conf) != 0 ||
        (verify_ca && (!sni_host || !*sni_host)) ||
        (sni_host && *sni_host && mbedtls_ssl_set_hostname(&c.tls->ssl, sni_host) != 0)) {
        nw_conn_close(c);
        return false;
    }
    if (verify_ca) mbedtls_ssl_set_verify(&c.tls->ssl, nw_verify_cert, &c.tls->conf);
    mbedtls_ssl_set_bio(&c.tls->ssl, &c.sock, nw_tls_bio_send, nw_tls_bio_recv, nullptr);

    while (!mbedtls_ssl_is_handshake_over(&c.tls->ssl)) {
        if (!nw_conn_check_budget(c, t0, budget_ms, abort_fn, &rem)) { nw_conn_close(c); return false; }
        int ret = mbedtls_ssl_handshake_step(&c.tls->ssl);
        if (ret == 0) continue;
        if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            nw_wait_io(rem);
            continue;
        }
        c.cert_error = verify_ca && nw_cert_failed(ret, mbedtls_ssl_get_verify_result(&c.tls->ssl));
        nw_conn_close(c);
        return false;
    }
    if (!nw_conn_check_budget(c, t0, budget_ms, abort_fn, nullptr)) { nw_conn_close(c); return false; }
    if (verify_ca) {
        uint32_t flags = mbedtls_ssl_get_verify_result(&c.tls->ssl);
        if (flags != 0) {
            c.cert_error = nw_cert_failed(0, flags);
            nw_conn_close(c);
            return false;
        }
    }
    return true;
}

bool nw_conn_write_all(NwConn& c, const uint8_t* data, size_t len,
                       unsigned long t0, uint32_t budget_ms,
                       bool (*abort_fn)()) noexcept {
    size_t sent = 0;
    while (sent < len) {
        uint32_t rem = 0;
        if (!nw_conn_check_budget(c, t0, budget_ms, abort_fn, &rem) || c.sock < 0) return false;
        size_t chunk = len - sent;
        if (chunk > 512u) chunk = 512u;
        int ret = c.tls ? mbedtls_ssl_write(&c.tls->ssl, data + sent, chunk)
                        : lwip_send(c.sock, data + sent, chunk, MSG_DONTWAIT);
        if (ret > 0) { sent += (size_t)ret; continue; }
        if (c.tls && (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)) {
            nw_wait_io(rem);
            continue;
        }
        if (!c.tls && ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            nw_wait_io(rem);
            continue;
        }
        return false;
    }
    return nw_conn_check_budget(c, t0, budget_ms, abort_fn, nullptr);
}

int nw_conn_read_some(NwConn& c, uint8_t* buf, size_t cap,
                      unsigned long t0, uint32_t budget_ms,
                      bool (*abort_fn)()) noexcept {
    if (!buf || cap == 0 || c.sock < 0) return -1;
    for (;;) {
        uint32_t rem = 0;
        if (!nw_conn_check_budget(c, t0, budget_ms, abort_fn, &rem)) return -1;
        int ret = c.tls ? mbedtls_ssl_read(&c.tls->ssl, buf, cap)
                        : lwip_recv(c.sock, buf, cap, MSG_DONTWAIT);
        if (!nw_conn_check_budget(c, t0, budget_ms, abort_fn, nullptr)) return -1;
        if (ret > 0) return ret;
        if (c.tls ? ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY : ret == 0) { c.eof = true; return 0; }
        if (c.tls && (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)) {
            nw_wait_io(rem);
            continue;
        }
        if (!c.tls && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            nw_wait_io(rem);
            continue;
        }
        return -1;
    }
}
