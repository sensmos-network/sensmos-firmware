/**
 * SENSMOS Firmware — checknet
 * Pomiary jakości internetu przydzielane dynamicznie przez BE (WS).
 * v0.39: cała praca sieciowa (icmp/tcp/dns/http/trace) idzie na net_worker ("wór") —
 *   checknet tylko kolejkuje joby (lo-prio) i zbiera wyniki (dispatch w loop). Zero
 *   blokowania loop(); worker serializuje sondy (max 1 TLS naraz). Autonomiczny trace
 *   (peer 100% loss) dokolejkowany po wyniku icmp — max 1/cykl, z cooldownem.
 */
#include "checknet.h"
#include "net_worker.h"
#include "config.h"
#include "data_sender.h"   // g_tx_scratch (współdzielony bufor TX)
#include "log.h"
#include "ws_client.h"
#include "wifi_manager.h"
#include "entity_store.h"
#include <WiFi.h>
#include <math.h>
#include <stdarg.h>
#include <strings.h>
#include <Preferences.h>
#include <esp_random.h>
#include "lwip/sockets.h"
#include "traceroute.h"
#include "tunnel.h"   // 0.68: tunnel_active() — checknet (nieopłacany) usypia na czas sesji terminalowej

// CnJob/CnResult — definicje w checknet.h (współdzielone z net_worker.cpp/monitors.cpp)

// Metadane joba zachowywane na czas cyklu (pełny CnJob trafia od razu do kolejki net_workera;
// pola path/expected/port/timeout nie są już potrzebne w checknet po zakolejkowaniu).
struct CnJobMeta {
    char kind[6];
    char host[64];
    char target_kind[8];
    char to_region[8];
    char to_lat[16];
    char to_lon[16];
};
static CnJobMeta g_jobs[CHECKNET_MAX_JOBS + 1];  // +1: lokalny gateway-ping (self-diag WiFi)
static CnResult  g_res[CHECKNET_MAX_JOBS + 1];
// 54: propagacja stanów odmowy/odroczenia z net_worker (blocked/deferred) oraz zakończenia joba
enum CnResFlags : uint8_t {
    CN_RF_DEFERRED = 0x01,
    CN_RF_BLOCKED  = 0x02,
    CN_RF_DONE     = 0x80,
};
static uint8_t   g_res_flags[CHECKNET_MAX_JOBS + 1];
static int       g_jobCount = 0;
// Przekierowania HTTP 3xx w bieżącym cyklu: jedna współdzielona pula znaków zamiast 128 B
// w każdym g_res[] i kolejce s_resQ. BE przydziela maks. 2 stałe cele na cykl, więc 256 B
// mieści dwa pełne nagłówki (2×127 B) lub więcej krótszych naraz.
#define CN_LOC_POOL_LEN 256
#define CN_LOC_OFF_NONE     (-1)
#define CN_LOC_OFF_INVALID  (-2)   // 36: odrzucony/niewiarygodny nagłówek Location (fail-closed)
#define CN_LOC_UNTRUSTED_SENTINEL "\\untrusted"
static char      g_loc_pool[CN_LOC_POOL_LEN];
static uint16_t  g_loc_used = 0;
static int16_t   g_loc_off[CHECKNET_MAX_JOBS + 1];   // -1 = brak, -2 = niewiarygodny, >=0 = offset w puli
// trace: wynik w statycznych buforach (BE dostaje hopy), doklejany do joba źródłowego
static TrHop    g_tr_hops[TR_MAX_HOPS];
static int      g_tr_n = 0;
static bool     g_tr_reached = false;
static int      g_tr_job = -1;
static bool     g_tr_launched = false;   // max 1 autonomiczny trace / cykl
static char     g_tr_lh_host[80] = "";   // rDNS last-hopa (z workera) — do geo_ok + raportu
// Cooldown trace (rolling): swiezo trace'owany cel nie jest re-trace'owany przez
// TRACE_COOLDOWN_MS — martwy peer wracajacy w jobach co cykl nie mloci traceroutem.
static struct { char host[46]; unsigned long until; } g_tr_cd[TRACE_COOLDOWN_SLOTS];
static int g_tr_cd_idx = 0;
static bool tr_cd_ok(const char* host) {
    for (int i = 0; i < TRACE_COOLDOWN_SLOTS; i++)
        if (g_tr_cd[i].host[0] && !strcmp(g_tr_cd[i].host, host) && (long)(g_tr_cd[i].until - millis()) > 0)
            return false;
    return true;
}
static void tr_cd_add(const char* host) {
    strlcpy(g_tr_cd[g_tr_cd_idx].host, host, sizeof(g_tr_cd[0].host));
    g_tr_cd[g_tr_cd_idx].until = millis() + TRACE_COOLDOWN_MS;
    g_tr_cd_idx = (g_tr_cd_idx + 1) % TRACE_COOLDOWN_SLOTS;
}

enum CnState { CN_IDLE, CN_WAIT, CN_COLLECT };
static CnState  g_state = CN_IDLE;
static unsigned long g_waitStart = 0;
static unsigned long g_collectStart = 0;
static int      g_outstanding = 0;       // ile wyników cyklu jeszcze czekamy

// rolling EMA (alpha 0.3) — node sam liczy swoje encje mon.net_* (TYLKO z icmp)
// net_ping = do wszystkiego (anycast+peery); node_ping = tylko do innych nodów (P2P)
static float g_ema_ping = NAN, g_ema_jit = NAN, g_ema_loss = NAN, g_ema_node = NAN;
// gateway-ping (v0.59): czysty hop WiFi/LAN (node→router) — osobno od net_* (internetu).
// Rozdziela "złe WiFi noda" od "zła trasa/ISP": gateway czysty + net jitteruje = internet;
// gateway jitteruje/traci = WiFi. Encje mon.link_*.
static float g_ema_gw = NAN, g_ema_gwj = NAN, g_ema_gwl = NAN;

// ── Config samonapędu (rdzeń, nie skrypt) — nadpisywana przez BE (cn_config), persist NVS ──
// trace_cd_ms: globalny cooldown trace per NODE (nie per cel) — kilka głuchych peerów
// w cyklu nie młóci traceroutami; BE steruje (trace_cd_s), default 5 min.
struct CnConfig { bool enabled; uint32_t interval_ms; uint8_t max_jobs; uint8_t ping_count; uint32_t trace_cd_ms; };
static CnConfig g_cfg = {
    CHECKNET_ENABLED_DEFAULT, CHECKNET_INTERVAL_MS_DEFAULT, CHECKNET_MAX_JOBS, CHECKNET_PING_COUNT, 300000UL
};
static unsigned long g_nextRun = 0;
static unsigned long g_tr_next = 0;      // najbliższy dozwolony autonomiczny trace (globalny CD)

static void cn_load_config() {
    Preferences p; p.begin("sensmos_cn", true);
    g_cfg.enabled     = p.getBool ("en", CHECKNET_ENABLED_DEFAULT);
    g_cfg.interval_ms = p.getULong("iv", CHECKNET_INTERVAL_MS_DEFAULT);
    g_cfg.max_jobs    = p.getUChar("mj", CHECKNET_MAX_JOBS);
    g_cfg.ping_count  = p.getUChar("pc", CHECKNET_PING_COUNT);
    g_cfg.trace_cd_ms = p.getULong("tcd", 300000UL);
    p.end();
    if (g_cfg.trace_cd_ms < 60000UL) g_cfg.trace_cd_ms = 60000UL;   // sanity: min 1 min
    if (g_cfg.max_jobs > CHECKNET_MAX_JOBS) g_cfg.max_jobs = CHECKNET_MAX_JOBS;
    if (g_cfg.max_jobs < 1)                 g_cfg.max_jobs = 1;
    if (g_cfg.ping_count < 1)               g_cfg.ping_count = 1;
    if (g_cfg.interval_ms < 10000UL)        g_cfg.interval_ms = 10000UL;   // sanity: min 10s
}

static void cn_schedule_next() {
    long jitter = (long)(esp_random() % (2UL * CHECKNET_JITTER_MS)) - (long)CHECKNET_JITTER_MS;
    g_nextRun = millis() + g_cfg.interval_ms + jitter;
}

// ── Egzekutory blokujące (tcp/dns/http) — wołane z net_worker (i skryptów) ────
// Korzystają ze współdzielonego, nieblokującego NwConn (lwIP O_NONBLOCK + mbedTLS + ESP-IDF
// CA bundle): zero ponownego DNS, twardy łączny termin i przerwanie pod OTA co <= 10/20 ms.

// 36: ścisła walidacja Location bez usuwania znaków i bez cichego obcinania (fail-closed).
// Pomija wyłącznie wiodące/końcowe OWS (RFC 9110 §5.5); każdy znak spoza widzialnego
// ASCII 0x21..0x7E, '"', '\' lub przekroczenie pojemności bufora zwraca false (→ \untrusted).
static bool cn_validate_location(const char* src, char* dst, size_t cap) {
    if (!dst || cap == 0) return false;
    dst[0] = '\0';
    if (!src || cap < 2) return false;

    const char* start = src;
    while (*start == ' ' || *start == '\t') start++;
    size_t len = strlen(start);
    while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) len--;
    if (len == 0 || len >= cap) return false;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)start[i];
        if (c < 0x21 || c > 0x7E || c == '"' || c == '\\') {
            return false;
        }
    }

    memcpy(dst, start, len);
    dst[len] = '\0';
    return true;
}

static void cn_loc_reset() {
    g_loc_used = 0;
    for (int i = 0; i < CHECKNET_MAX_JOBS + 1; i++) g_loc_off[i] = CN_LOC_OFF_NONE;
}

static void cn_loc_store(int idx, const char* loc) {
    if (idx < 0 || idx >= CHECKNET_MAX_JOBS + 1 || !loc || !loc[0]) return;
    if (loc[0] == '\\') {
        g_loc_off[idx] = CN_LOC_OFF_INVALID;
        return;
    }
    size_t len = strlen(loc);
    size_t rem = (g_loc_used < CN_LOC_POOL_LEN) ? (CN_LOC_POOL_LEN - g_loc_used) : 0;
    // 36: brak obcinania prefiksu w puli — jeśli cały Location się nie mieści, oznacz fail-closed.
    if (len >= rem) {
        g_loc_off[idx] = CN_LOC_OFF_INVALID;
        return;
    }
    memcpy(g_loc_pool + g_loc_used, loc, len + 1);
    g_loc_off[idx] = (int16_t)g_loc_used;
    g_loc_used += (uint16_t)(len + 1);
}

static const char* cn_loc_get(int idx) {
    if (idx < 0 || idx >= CHECKNET_MAX_JOBS + 1) return nullptr;
    int16_t off = g_loc_off[idx];
    if (off == CN_LOC_OFF_INVALID) return CN_LOC_UNTRUSTED_SENTINEL;
    if (off < 0 || off >= (int16_t)g_loc_used) return nullptr;
    return g_loc_pool + off;
}

static void cn_save_meta(CnJobMeta& dst, const CnJob& src) {
    memcpy(dst.kind,        src.kind,        sizeof(dst.kind));
    memcpy(dst.host,        src.host,        sizeof(dst.host));
    memcpy(dst.target_kind, src.target_kind, sizeof(dst.target_kind));
    memcpy(dst.to_region,   src.to_region,   sizeof(dst.to_region));
    memcpy(dst.to_lat,      src.to_lat,      sizeof(dst.to_lat));
    memcpy(dst.to_lon,      src.to_lon,      sizeof(dst.to_lon));
}

// Stałe limity ograniczonego parsera nagłówków HTTP (zero alokacji String na stercie).
#define CN_HTTP_HDR_LINE_CAP   256
#define CN_HTTP_MAX_HDR_BYTES  8192
#define CN_HTTP_MAX_HDR_LINES  64
#define CN_HTTP_MAX_INTERIM    4

static bool cn_http_token_no_crlf(const char* s) {
    if (!s || !*s) return false;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (*p <= 0x20 || *p >= 0x7F) return false;
    }
    return true;
}

static int cn_parse_http_status_line(const char* line) {
    if (!line || strncmp(line, "HTTP/1.", 7) != 0) return 0;
    if (line[7] != '0' && line[7] != '1') return 0;
    if (line[8] != ' ') return 0;
    const char* p = line + 9;
    while (*p == ' ') p++;
    if (p[0] < '1' || p[0] > '5' || p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9') return 0;
    if (p[3] != '\0' && p[3] != ' ') return 0;
    return (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0');
}

// Zwraca true, jeśli linia była nagłówkiem Location (także zniekształconym — do detekcji obs-fold).
static bool cn_handle_http_header_line(const char* line, bool line_overflow,
                                       bool line_bad_ctl,
                                       char* out_loc, size_t out_loc_cap,
                                       bool& loc_seen, bool& loc_rejected) {
    if (!line || !out_loc || out_loc_cap < 2) return false;
    const char* colon = strchr(line, ':');
    if (!colon) {
        // 36: przepełnienie linii z odstępami przed ':' (dwukropek za 255 B) → fail-closed.
        if (line_overflow && strncasecmp(line, "Location", 8) == 0 &&
            (line[8] == ' ' || line[8] == '\t' || line[8] == '\0')) {
            loc_rejected = true;
            out_loc[0] = '\0';
            return true;
        }
        return false;
    }
    size_t raw_nlen = (size_t)(colon - line);
    size_t nlen = raw_nlen;
    while (nlen > 0 && (line[nlen - 1] == ' ' || line[nlen - 1] == '\t')) nlen--;
    if (nlen != 8 || strncasecmp(line, "Location", 8) != 0) return false;

    // 36: odstęp przed ':' (RFC 9112 §5.1), przepełnienie, NUL/wewnętrzny CR lub duplikat → fail-closed.
    if (raw_nlen != 8 || line_overflow || line_bad_ctl || loc_seen) {
        loc_rejected = true;
        out_loc[0] = '\0';
        return true;
    }
    loc_seen = true;
    if (loc_rejected) return true;

    if (!cn_validate_location(colon + 1, out_loc, out_loc_cap)) {
        loc_rejected = true;
        out_loc[0] = '\0';
    }
    return true;
}

// Bezpośredni, nieblokujący klient HTTP/1.1 nad NwConn (bez WiFiClientSecure i bez HTTPClient):
// czyta wyłącznie linię statusu i nagłówki do stałego bufora na stosie, obsługuje odpowiedzi
// pośrednie 1xx (N5), mierzy TTFB w chwili pierwszego bajtu (N7; -1 gdy brak bajtów),
// weryfikuje certyfikaty HTTPS przez ESP-IDF CA bundle z jawnym rozróżnieniem błędu certyfikatu
// (-6 + CN_TLS_CERT_ERR, N4), odrzuca zniekształcone/ucięte Location fail-closed (36) oraz
// przestrzega jednego łącznego terminu z przerwaniem na OTA co <= 10/20 ms (N6).
static bool cn_run_http_client(const IPAddress& target_ip, const CnJob& j, int port,
                               const char* path, int to, bool no_redir,
                               bool (*abort_fn)(),
                               int& out_code, float& out_ms, float& out_ttfb_ms,
                               uint8_t& out_tls_state,
                               char* out_loc, size_t out_loc_cap) {
    (void)no_redir;
    out_ttfb_ms = -1.0f;
    out_tls_state = CN_TLS_NONE;
    if (out_loc && out_loc_cap > 0) out_loc[0] = '\0';
    if (to <= 0 || (abort_fn && abort_fn())) {
        out_code = (abort_fn && abort_fn()) ? -12 : -11;
        out_ms = 0.0f;
        return true;
    }
    if (!cn_http_token_no_crlf(j.host) || !cn_http_token_no_crlf(path) || path[0] != '/') {
        return false;
    }

    char host_hdr[80];
    bool def_port = j.https ? (port == 443) : (port == 80);
    int hn = def_port
        ? snprintf(host_hdr, sizeof(host_hdr), "%s", j.host)
        : snprintf(host_hdr, sizeof(host_hdr), "%s:%d", j.host, port);
    if (hn <= 0 || (size_t)hn >= sizeof(host_hdr)) return false;

    char req[384];
    int rn = snprintf(req, sizeof(req),
        "%s %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "User-Agent: %s\r\n"
        "Accept-Encoding: identity\r\n"
        "Connection: close\r\n\r\n",
        j.http_get ? "GET" : "HEAD", path, host_hdr, HTTP_PROBE_UA);
    if (rn <= 0 || (size_t)rn >= sizeof(req)) return false;

    const unsigned long t0 = millis();
    const uint32_t budget_ms = (uint32_t)to;
    char line[CN_HTTP_HDR_LINE_CAP];
    size_t line_len = 0, total_bytes = 0;
    uint16_t hdr_lines = 0;
    uint8_t interim_cnt = 0;
    bool line_overflow = false, line_bad_ctl = false, pending_cr = false, prev_was_loc = false;
    bool first_line = true, hdr_done = false, loc_seen = false, loc_rejected = false, got_first_byte = false;
    int status_code = 0;
    const bool capture_loc = (out_loc != nullptr && out_loc_cap > 1);
    uint8_t chunk[128];

    NwConn conn;
    nw_conn_init(conn);
    if (j.https) nw_ensure_sysclock();
    if (!nw_conn_open(conn, target_ip, (uint16_t)port, j.host, j.https != 0, j.https != 0,
                      t0, budget_ms, abort_fn)) {
        if (conn.aborted)         status_code = -12;
        else if (conn.cert_error) { status_code = -6; out_tls_state = CN_TLS_CERT_ERR; }
        else if (conn.timed_out)  status_code = -11;
        else                      status_code = -1;
        goto done_hdr;
    }
    if (j.https) out_tls_state = CN_TLS_VERIFIED;

    if (!nw_conn_write_all(conn, (const uint8_t*)req, (size_t)rn, t0, budget_ms, abort_fn)) {
        status_code = conn.aborted ? -12 : (conn.timed_out ? -11 : -2);
        goto done_hdr;
    }

    while (!hdr_done) {
        if (abort_fn && abort_fn()) { status_code = -12; break; }
        if ((unsigned long)(millis() - t0) >= budget_ms) { status_code = -11; break; }
        int got = nw_conn_read_some(conn, chunk, sizeof(chunk), t0, budget_ms, abort_fn);
        if (got < 0) {
            if (conn.aborted || (abort_fn && abort_fn())) status_code = -12;
            else if (conn.timed_out)                      status_code = -11;
            else if (status_code <= 0)                    status_code = -4;
            break;
        }
        if (got == 0) {
            if (status_code <= 0) status_code = -4;
            break;
        }
        // N7: TTFB rejestrowany wyłącznie w chwili nadejścia pierwszego bajtu odpowiedzi.
        if (!got_first_byte) {
            got_first_byte = true;
            out_ttfb_ms = (float)(millis() - t0);
        }
        for (int i = 0; i < got; i++) {
            if (++total_bytes > CN_HTTP_MAX_HDR_BYTES) {
                status_code = -11;
                hdr_done = false;
                goto done_hdr;
            }
            unsigned char uc = chunk[i];
            if (pending_cr && uc != '\n') { line_bad_ctl = true; pending_cr = false; }
            if (uc == '\r') { pending_cr = true; continue; }
            if (uc == '\n') {
                pending_cr = false;
                line[line_len] = '\0';
                if (first_line) {
                    first_line = false;
                    status_code = (line_overflow || line_bad_ctl) ? 0 : cn_parse_http_status_line(line);
                    if (status_code <= 0) { status_code = -5; goto done_hdr; }
                    prev_was_loc = false;
                } else if (line_len == 0 && !line_overflow && !line_bad_ctl) {
                    // N5: odpowiedzi pośrednie 1xx (100/103; bez 101) resetują bieżący blok nagłówków.
                    if (status_code >= 100 && status_code < 200 && status_code != 101) {
                        if (++interim_cnt > CN_HTTP_MAX_INTERIM) { status_code = -11; goto done_hdr; }
                        first_line = true; status_code = 0;
                        loc_seen = loc_rejected = prev_was_loc = false;
                        if (capture_loc) out_loc[0] = '\0';
                    } else {
                        hdr_done = true;
                        goto done_hdr;
                    }
                } else {
                    if (++hdr_lines > CN_HTTP_MAX_HDR_LINES) { status_code = -11; goto done_hdr; }
                    if (line_len > 0 && (line[0] == ' ' || line[0] == '\t')) {
                        if (prev_was_loc) { loc_rejected = true; if (capture_loc) out_loc[0] = '\0'; }
                    } else {
                        prev_was_loc = (capture_loc && status_code >= 300 && status_code < 400)
                            ? cn_handle_http_header_line(line, line_overflow, line_bad_ctl,
                                                         out_loc, out_loc_cap, loc_seen, loc_rejected)
                            : false;
                    }
                }
                line_len = 0; line_overflow = false; line_bad_ctl = false;
            } else if (uc == 0x00) {
                line_bad_ctl = true;
            } else if (line_len + 1 < sizeof(line)) {
                line[line_len++] = (char)uc;
            } else {
                line_overflow = true;
            }
        }
    }

done_hdr:
    out_ms = (float)(millis() - t0);
    // N7: bez odebranego bajtu TTFB pozostaje -1.0f (brak fałszywego pomiaru first_byte)
    if (!got_first_byte) out_ttfb_ms = -1.0f;
    else if (out_ttfb_ms > out_ms) out_ttfb_ms = out_ms;
    nw_conn_close(conn);
    if (!hdr_done || status_code <= 0) {
        if (capture_loc) out_loc[0] = '\0';
        out_code = status_code < 0 ? status_code : -4;
    } else {
        if (capture_loc) {
            if (status_code < 300 || status_code >= 400) {
                out_loc[0] = '\0';
            } else if (loc_rejected) {
                // 36: jawny znacznik niewiarygodnego Location — BE (probe_logic.js) odrzuci 3xx
                // jako untrusted_location zamiast spadać do canonical_fallback.
                strlcpy(out_loc, CN_LOC_UNTRUSTED_SENTINEL, out_loc_cap);
            }
        }
        out_code = status_code;
    }
    return true;
}

void cn_probe_tcp(CnJob& j, CnResult& r, const IPAddress* pinned_ip,
                  uint32_t pre_elapsed_ms, bool (*abort_fn)()) {
    if (j.port <= 0) { r.ok = false; r.loss_pct = 100; return; }
    if (pinned_ip && pinned_ip->type() != IPv4) { r.ok = false; r.loss_pct = 100; return; }
    int to = j.timeout_ms > 0 ? j.timeout_ms : 3000;
    if (to > CN_TCP_MAX_TIMEOUT_MS) to = CN_TCP_MAX_TIMEOUT_MS;
    if ((abort_fn && abort_fn()) || pre_elapsed_ms >= (uint32_t)to) {
        r.ok = false; r.loss_pct = 100; return;
    }
    const unsigned long t0 = millis();
    const uint32_t rem = (uint32_t)(to - (int)pre_elapsed_ms);
    IPAddress target_ip;
    if (pinned_ip) {
        target_ip = *pinned_ip;
    } else if (!nw_resolve_ipv4_bounded(j.host, target_ip, rem, abort_fn)) {
        r.ok = false; r.rtt_ms = 0; r.loss_pct = 100; return;
    }
    int sock = nw_tcp_connect_bounded(target_ip, (uint16_t)j.port, t0, rem, abort_fn);
    float ms = (float)(millis() - t0);
    bool ok = (sock >= 0);
    if (sock >= 0) lwip_close(sock);
    r.ok = ok; r.rtt_ms = ok ? ms : 0; r.loss_pct = ok ? 0 : 100;
}

void cn_probe_dns(CnJob& j, CnResult& r, uint32_t budget_ms, bool (*abort_fn)()) {
    IPAddress ip;
    uint8_t oct[4];
    unsigned long t0 = millis();
    bool ok = nw_resolve_ipv4_bounded(j.host, ip, budget_ms, abort_fn) && nw_ip_to_ipv4(ip, oct);
    float ms = (float)(millis() - t0);
    r.ok = ok; r.rtt_ms = ok ? ms : 0; r.loss_pct = ok ? 0 : 100;
    if (ok) {
        snprintf(r.resolved_ip, sizeof(r.resolved_ip), "%u.%u.%u.%u", oct[0], oct[1], oct[2], oct[3]);
        // MVP: match = prefix (CIDR pełne = przyszłość). Puste expected → match=true.
        r.match = (strlen(j.expected) == 0) ||
                  (strncmp(r.resolved_ip, j.expected, strlen(j.expected)) == 0);
    } else { r.resolved_ip[0] = 0; r.match = false; }
}

static int cn_rem_budget_ms(int total_to, uint32_t pre_elapsed_ms, unsigned long probe_t0) {
    uint32_t used = pre_elapsed_ms + (uint32_t)(millis() - probe_t0);
    return used < (uint32_t)total_to ? (int)((uint32_t)total_to - used) : 0;
}

void cn_probe_http(CnJob& j, CnResult& r, const IPAddress* pinned_ip, float pre_dns_ms,
                   char* out_location, size_t out_location_cap,
                   uint32_t pre_elapsed_ms, bool (*abort_fn)()) {
    if (out_location && out_location_cap > 0) out_location[0] = '\0';
    int port = j.port > 0 ? j.port : (j.https ? 443 : 80);
    int total_to = j.timeout_ms > 0 ? j.timeout_ms : 5000;
    if (total_to > CN_HTTP_MAX_TIMEOUT_MS) total_to = CN_HTTP_MAX_TIMEOUT_MS;
    const char* path = j.path[0] ? j.path : "/";
    const unsigned long probe_t0 = millis();
    r.dns_ms = -1; r.tcp_ms = -1; r.ttfb_ms = -1.0f;
    r.tls_state = CN_TLS_NONE;
    IPAddress target_ip;
    uint8_t oct[4];
    bool have_ip = false;
    if (pinned_ip) {
        if (!nw_ip_to_ipv4(*pinned_ip, oct)) {
            r.resolved_ip[0] = 0; r.ok = false; r.loss_pct = 100;
            return;
        }
        target_ip = IPAddress(oct[0], oct[1], oct[2], oct[3]);
        have_ip = true;
        if (j.phases) r.dns_ms = pre_dns_ms >= 0.0f ? pre_dns_ms : 0.0f;
    } else {
        int dns_rem = cn_rem_budget_ms(total_to, pre_elapsed_ms, probe_t0);
        if (dns_rem > 3000) dns_rem = 3000;
        unsigned long d0 = millis();
        have_ip = (dns_rem > 0) && nw_resolve_ipv4_bounded(j.host, target_ip, (uint32_t)dns_rem, abort_fn) &&
                  nw_ip_to_ipv4(target_ip, oct);
        if (j.phases) r.dns_ms = (float)(millis() - d0);
    }
    if (have_ip) {
        snprintf(r.resolved_ip, sizeof(r.resolved_ip), "%u.%u.%u.%u",
                 oct[0], oct[1], oct[2], oct[3]);
    } else {
        r.resolved_ip[0] = 0; r.ok = false; r.loss_pct = 100;
        if (abort_fn && abort_fn()) r.status_code = -12;
        return;
    }
    // N6: wspólny budżet czasu obejmuje również opcjonalną fazę TCP (nieblokujący connect + abort)
    if (j.phases && !(abort_fn && abort_fn())) {
        int rem_for_tcp = cn_rem_budget_ms(total_to, pre_elapsed_ms, probe_t0);
        if (rem_for_tcp >= 400) {
            int tcp_to = rem_for_tcp / 2;
            if (tcp_to > 3000) tcp_to = 3000;
            unsigned long pt0 = millis();
            int psock = nw_tcp_connect_bounded(target_ip, (uint16_t)port, pt0, (uint32_t)tcp_to, abort_fn);
            if (psock >= 0) {
                r.tcp_ms = (float)(millis() - pt0);
                lwip_close(psock);
            }
        }
    }

    int rem = cn_rem_budget_ms(total_to, pre_elapsed_ms, probe_t0);
    if ((abort_fn && abort_fn()) || rem < 200) {
        r.ok = false;
        r.status_code = (abort_fn && abort_fn()) ? -12 : -11;
        r.loss_pct = 100;
        return;
    }

    int code = 0;
    float ms = 0, ttfb_ms = -1.0f;
    uint8_t tls_state = CN_TLS_NONE;
    bool began = cn_run_http_client(target_ip, j, port, path, rem, true, abort_fn,
                                    code, ms, ttfb_ms, tls_state, out_location, out_location_cap);
    if (!began) { r.ok = false; r.loss_pct = 100; return; }
    bool ok = j.expected_status > 0 ? (code == (int)j.expected_status)
                                    : (code >= 200 && code < 400);
    r.ok = ok; r.rtt_ms = ms; r.ttfb_ms = ttfb_ms; r.status_code = code; r.tls_state = tls_state;
    r.loss_pct = ok ? 0 : 100;
}

// geo_ok z rDNS last-hopa: ostatnia etykieta hostnamu to ccTLD (2 znaki) → porównaj
// z krajem peera (ISO2, wyjątek uk→GB). gTLD (com/net) albo brak PTR → -1 (nie wiadomo).
static int cn_geo_ok(const char* host, const char* cc) {
    if (!host || !*host || !cc || strlen(cc) != 2) return -1;
    const char* dot = strrchr(host, '.');
    if (!dot || strlen(dot + 1) != 2) return -1;
    char t0 = tolower(dot[1]), t1 = tolower(dot[2]);
    if (t0 == 'u' && t1 == 'k') { t0 = 'g'; t1 = 'b'; }
    return (t0 == tolower(cc[0]) && t1 == tolower(cc[1])) ? 1 : 0;
}

// Dopisanie z granicą: po obcięciu n >= cap i każde następne wywołanie nic nie pisze
// (n += snprintf zawijało sizeof(buf) - n w size_t i pisało poza g_tx_scratch).
static void cn_appendf(char* buf, size_t cap, size_t& n, const char* fmt, ...) noexcept {
    if (n >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf + n, cap - n, fmt, ap);
    va_end(ap);
    n = r < 0 ? cap : n + (size_t)r;
}

static size_t g_cn_tx_n = 0;
static void cn_txf(const char* fmt, ...) noexcept {
    if (g_cn_tx_n >= TX_SCRATCH_LEN) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(g_tx_scratch + g_cn_tx_n, TX_SCRATCH_LEN - g_cn_tx_n, fmt, ap);
    va_end(ap);
    g_cn_tx_n = r < 0 ? TX_SCRATCH_LEN : g_cn_tx_n + (size_t)r;
}

static void cn_ema_upd(float& ema, float val) noexcept {
    ema = isnan(ema) ? val : ema * 0.7f + val * 0.3f;
}

static void cn_push_f(const char* name, float val, const char* fmt, const char* unit) noexcept {
    if (isnan(val)) return;
    char v[24];
    snprintf(v, sizeof(v), fmt, val);
    entity_push(name, v, unit);
}

// ── Wyślij wyniki ─────────────────────────────────────────────
static void cn_send_results() {
    char (&buf)[TX_SCRATCH_LEN] = g_tx_scratch;
    size_t& n = g_cn_tx_n;
    n = 0;
    cn_txf("{\"type\":\"measure\",\"v\":1,\"m\":[");
    for (int i = 0; i < g_jobCount && n < sizeof(buf); i++) {
        CnJobMeta& j = g_jobs[i];
        CnResult&  r = g_res[i];
        const uint8_t rf = g_res_flags[i];
        const bool is_def = ((rf & CN_RF_DEFERRED) != 0) || ((rf & CN_RF_DONE) == 0);
        const bool is_blk = ((rf & CN_RF_BLOCKED) != 0);
        const bool gw = strcmp(j.target_kind, "gateway") == 0;
        const bool is_http = strcmp(j.kind, "http") == 0;
        const bool http_3xx = is_http && r.status_code >= 300 && r.status_code < 400;
        cn_txf("%s{\"kind\":\"net.%s\",\"target\":\"%s\",\"tk\":\"%s\",\"ok\":%s",
            i ? "," : "", gw ? "lan" : j.kind, j.host, j.target_kind,
            (!is_def && !is_blk && r.ok) ? "true" : "false");
        // 54: jawna propagacja odmowy/odroczenia (BE checknet.js pomija busy/deferred/blocked)
        if (is_def) cn_appendf(buf, sizeof(buf), n, ",\"deferred\":true");
        if (is_blk) cn_appendf(buf, sizeof(buf), n, ",\"blocked\":true");
        if (!is_def && !is_blk) {
            if (!strcmp(j.kind, "icmp")) {
                cn_txf(r.ok ? ",\"loss\":%.1f,\"n\":%d,\"rtt\":%.1f,\"jit\":%.1f" : ",\"loss\":%.1f,\"n\":%d",
                       r.loss_pct, r.samples, r.rtt_ms, r.jitter_ms);
            } else if ((r.ok || http_3xx) && strcmp(j.kind, "trace") != 0) {
                cn_txf(",\"rtt\":%.1f", r.rtt_ms);
            }
        }
        cn_txf(",\"x\":{\"to_region\":\"%s\",\"to_lat\":\"%s\",\"to_lon\":\"%s\"",
            j.to_region, j.to_lat, j.to_lon);
        if (!strcmp(j.kind, "dns") && r.ok) {
            cn_txf(",\"resolved_ip\":\"%s\",\"match\":%s",
                r.resolved_ip, r.match ? "true" : "false");
        } else if (is_http) {
            cn_txf(",\"status_code\":%d", r.status_code);
            if (r.tls_state != CN_TLS_NONE) {
                cn_txf(",\"tls_verified\":%s", r.tls_state == CN_TLS_VERIFIED ? "true" : "false");
                if (r.tls_state == CN_TLS_CERT_ERR) cn_txf(",\"tls_error\":\"cert_verify_failed\"");
            }
            if ((r.ok || http_3xx) && r.ttfb_ms >= 0.0f) cn_txf(",\"ttfb_ms\":%.1f", r.ttfb_ms);
            const char* loc = http_3xx ? cn_loc_get(i) : nullptr;
            if (loc && loc[0]) cn_txf(",\"location\":\"%s\"", loc[0] == '\\' ? "\\\\untrusted" : loc);
        }
        if (g_tr_job == i) {
            if (g_tr_lh_host[0]) {
                int gok = cn_geo_ok(g_tr_lh_host, j.to_region);
                cn_txf(",\"lh_host\":\"%s\"", g_tr_lh_host);
                if (gok >= 0) cn_txf(",\"geo_ok\":%s", gok ? "true" : "false");
            }
            cn_txf(",\"reached\":%s,\"hops\":[", g_tr_reached ? "true" : "false");
            bool first = true;
            for (int h = 0; h < g_tr_n && n < sizeof(buf) - 48; h++) {
                if (g_tr_hops[h].ip == 0) continue;
                uint32_t a = g_tr_hops[h].ip;
                cn_txf("%s{\"ttl\":%d,\"ip\":\"%u.%u.%u.%u\",\"ms\":%.0f}",
                    first ? "" : ",", g_tr_hops[h].ttl,
                    (unsigned)(a & 0xFF), (unsigned)((a >> 8) & 0xFF),
                    (unsigned)((a >> 16) & 0xFF), (unsigned)((a >> 24) & 0xFF),
                    g_tr_hops[h].ms);
                first = false;
            }
            cn_txf("]");
        }
        cn_txf("}}");
    }
    cn_txf("]}");
    if (n >= sizeof(buf)) { LOGW("cn", "result buffer overflow — skipped"); return; }
    ws_client_send_raw(buf);
    LOGD("cn", "cycle sent: %d jobs (%uB)", g_jobCount, (unsigned)n);

    // Agregacja per-cykl → encje mon.net_* — TYLKO icmp (gateway → mon.link_*).
    float sumRtt = 0, sumJit = 0, sumLoss = 0, sumRttPeer = 0; int okN = 0, peers = 0, icmpN = 0, lossN = 0;
    float gwPing = NAN, gwJit = NAN, gwLoss = NAN;
    for (int i = 0; i < g_jobCount; i++) {
        if ((g_res_flags[i] & (CN_RF_DEFERRED | CN_RF_BLOCKED)) != 0 ||
            (g_res_flags[i] & CN_RF_DONE) == 0) continue;
        if (strcmp(g_jobs[i].kind, "icmp") != 0) continue;
        CnResult& r = g_res[i];
        if (!strcmp(g_jobs[i].target_kind, "gateway")) {
            gwLoss = r.loss_pct;
            if (r.ok) { gwPing = r.rtt_ms; gwJit = r.jitter_ms; }
            continue;
        }
        icmpN++;
        bool is_peer = !strcmp(g_jobs[i].target_kind, "peer");
        if (!(r.loss_pct >= 100.0f && is_peer)) { sumLoss += r.loss_pct; lossN++; }
        if (r.ok) {
            sumRtt += r.rtt_ms; sumJit += r.jitter_ms; okN++;
            if (is_peer) { peers++; sumRttPeer += r.rtt_ms; }
        }
    }

    // mon.link_* (hop WiFi/LAN) — diagnoza "czy to WiFi noda, czy internet".
    if (!isnan(gwLoss)) {
        cn_ema_upd(g_ema_gwl, gwLoss);
        if (!isnan(gwPing)) { cn_ema_upd(g_ema_gw, gwPing); cn_ema_upd(g_ema_gwj, gwJit); }
        cn_push_f("mon.link_ping",   g_ema_gw,  "%.1f", "ms");
        cn_push_f("mon.link_jitter", g_ema_gwj, "%.1f", "ms");
        cn_push_f("mon.link_loss",   g_ema_gwl, "%.0f", "%");
    }

    if (icmpN == 0) return;   // cykl bez icmp → nie ruszaj net_*
    if (okN) { cn_ema_upd(g_ema_ping, sumRtt / okN); cn_ema_upd(g_ema_jit, sumJit / okN); }
    if (peers) cn_ema_upd(g_ema_node, sumRttPeer / peers);
    if (lossN) cn_ema_upd(g_ema_loss, sumLoss / lossN);

    cn_push_f("mon.net_ping",   g_ema_ping, "%.1f", "ms");
    cn_push_f("mon.node_ping",  g_ema_node, "%.1f", "ms");
    cn_push_f("mon.net_jitter", isnan(g_ema_jit) ? 0.0f : g_ema_jit, "%.1f", "ms");
    cn_push_f("mon.net_loss",   g_ema_loss, "%.0f", "%");
    char v[16];
    snprintf(v, sizeof(v), "%d", peers);
    entity_push("mon.node_peers", v, "");
}

static void cn_finish_cycle() {
    cn_send_results();
    g_state = CN_IDLE;
}

// ── API ───────────────────────────────────────────────────────
void checknet_init() {
    g_state = CN_IDLE; g_jobCount = 0; g_outstanding = 0;
    cn_loc_reset();
    cn_load_config();
    traceroute_init();   // statyczny raw_pcb (raz na zawsze — patrz traceroute.h)
    // Pierwszy cykl po starcie: delay (WS/NTP/batch) + losowy rozrzut (anty-stampede po restarcie BE)
    g_nextRun = millis() + CHECKNET_START_DELAY_MS + (esp_random() % CHECKNET_JITTER_MS);
    LOGI("cn", "init (enabled=%d interval=%lums)", g_cfg.enabled, (unsigned long)g_cfg.interval_ms);
}

// Config z BE (cn_config) — nadpisz + persist NVS + przeplanuj. interval_ms=0 → tylko toggle/limity.
void checknet_set_config(bool enabled, uint32_t interval_ms, int max_jobs, int ping_count, uint32_t trace_cd_s) {
    g_cfg.enabled = enabled;
    if (interval_ms >= 10000UL)                     g_cfg.interval_ms = interval_ms;
    if (max_jobs   >= 1 && max_jobs <= CHECKNET_MAX_JOBS) g_cfg.max_jobs   = (uint8_t)max_jobs;
    if (ping_count >= 1 && ping_count <= 20)        g_cfg.ping_count  = (uint8_t)ping_count;
    if (trace_cd_s >= 60 && trace_cd_s <= 86400)    g_cfg.trace_cd_ms = trace_cd_s * 1000UL;
    Preferences p; p.begin("sensmos_cn", false);
    p.putBool ("en", g_cfg.enabled);      p.putULong("iv", g_cfg.interval_ms);
    p.putUChar("mj", g_cfg.max_jobs);     p.putUChar("pc", g_cfg.ping_count);
    p.putULong("tcd", g_cfg.trace_cd_ms);
    p.end();
    cn_schedule_next();
    LOGD("cn", "config from BE (enabled=%d interval=%lums jobs=%d)",
         g_cfg.enabled, (unsigned long)g_cfg.interval_ms, g_cfg.max_jobs);
}

void checknet_run() {
    if (g_state != CN_IDLE) return;          // cykl już trwa
    if (!g_wifi_connected || !ws_client_connected()) return;
    ws_client_send_raw("{\"type\":\"check_assign\"}");
    g_state = CN_WAIT; g_waitStart = millis();
    LOGD("cn", "check_assign sent");
}

static void cn_copy_coord(JsonVariantConst v, char* dst, size_t cap) {
    if (v.is<const char*>()) strlcpy(dst, v.as<const char*>(), cap);
    else snprintf(dst, cap, "%.6f", v | 0.0f);
}

static void cn_enqueue_job(NetJob& nj) {
    int idx = g_jobCount++;
    cn_save_meta(g_jobs[idx], nj.job);
    memset(&g_res[idx], 0, sizeof(g_res[idx]));
    g_res[idx].loss_pct = 100;
    g_res_flags[idx] = 0;
    nj.src = NW_CHECKNET;
    nj.ref_idx = (int16_t)idx;
    if (net_worker_enqueue(nj, false)) g_outstanding++;
    else g_res_flags[idx] = CN_RF_DEFERRED | CN_RF_DONE;  // pełna kolejka = deferred, nie fail celu
}

void checknet_on_jobs(JsonArray jobs) {
    if (g_state != CN_WAIT) return;          // nieoczekiwane → ignoruj
    g_jobCount = 0;
    g_outstanding = 0;
    g_tr_job = -1; g_tr_n = 0; g_tr_reached = false; g_tr_launched = false; g_tr_lh_host[0] = 0;
    cn_loc_reset();

    NetJob nj;
    for (JsonObject j : jobs) {
        if (g_jobCount >= g_cfg.max_jobs) break;
        memset(&nj, 0, sizeof(nj));
        CnJob& job = nj.job;
        strlcpy(job.kind,        j["kind"]        | "icmp",   sizeof(job.kind));
        strlcpy(job.host,        j["host"]        | "",       sizeof(job.host));
        strlcpy(job.target_kind, j["target_kind"] | "target", sizeof(job.target_kind));
        strlcpy(job.to_region,   j["to_region"]   | "ANY",    sizeof(job.to_region));
        cn_copy_coord(j["to_lat"], job.to_lat, sizeof(job.to_lat));
        cn_copy_coord(j["to_lon"], job.to_lon, sizeof(job.to_lon));
        int cnt = j["count"] | (int)g_cfg.ping_count;
        if (cnt < 1)  cnt = 1;
        if (cnt > 10) cnt = 10;
        job.count           = (uint8_t)cnt;
        job.port            = j["port"]            | 0;
        job.timeout_ms      = j["timeout_ms"]      | 0;
        if (job.timeout_ms < 0) job.timeout_ms = 0;
        if (job.timeout_ms > CN_HTTP_MAX_TIMEOUT_MS) job.timeout_ms = CN_HTTP_MAX_TIMEOUT_MS;
        job.expected_status = j["expected_status"] | 0;
        job.https           = (j["https"] | true) ? 1 : 0;
        job.http_get        = (strcmp(j["method"] | "HEAD", "GET") == 0) ? 1 : 0;
        strlcpy(job.path,     j["path"]     | "/", sizeof(job.path));
        strlcpy(job.expected, j["expected"] | "",  sizeof(job.expected));
        if (job.host[0] == '\0') continue;
        cn_enqueue_job(nj);
    }

    // Gateway-ping (v0.59): +1 lokalny job na końcu cyklu — ICMP do bramy = czysty hop WiFi/LAN.
    IPAddress gw = WiFi.gatewayIP();
    if (gw.type() == IPv4 && (uint32_t)gw != 0 && g_jobCount <= CHECKNET_MAX_JOBS) {
        memset(&nj, 0, sizeof(nj));
        CnJob& job = nj.job;
        strlcpy(job.kind, "icmp", sizeof(job.kind));
        snprintf(job.host, sizeof(job.host), "%u.%u.%u.%u", gw[0], gw[1], gw[2], gw[3]);
        strlcpy(job.target_kind, "gateway", sizeof(job.target_kind));
        strlcpy(job.to_region, "LAN", sizeof(job.to_region));
        job.to_lat[0] = '0'; job.to_lon[0] = '0';
        job.count = g_cfg.ping_count;
        cn_enqueue_job(nj);
    }

    if (g_jobCount == 0) { g_state = CN_IDLE; return; }
    LOGD("cn", "%d jobs queued (outstanding=%d)", g_jobCount, g_outstanding);
    if (g_outstanding == 0) { cn_finish_cycle(); return; }
    g_state = CN_COLLECT; g_collectStart = millis();
}

void checknet_on_net_result(const NetResult& nr) {
    if (g_state != CN_COLLECT) return;                        // spóźniony wynik → ignoruj
    int i = nr.ref_idx;

    if (i >= 0 && i < g_jobCount) {
        if (nr.is_trace) {
            for (int h = 0; h < nr.hop_n && h < TR_MAX_HOPS; h++) g_tr_hops[h] = nr.hops[h];
            g_tr_n = nr.hop_n; g_tr_reached = nr.reached; g_tr_job = i;
            strlcpy(g_tr_lh_host, nr.lh_host, sizeof(g_tr_lh_host));
            g_res_flags[i] |= CN_RF_DONE;
            if (nr.deferred) g_res_flags[i] |= CN_RF_DEFERRED;
            if (nr.blocked)  g_res_flags[i] |= CN_RF_BLOCKED;
            LOGD("cn", "trace %s hops=%d reached=%d lh=%s", g_jobs[i].host, g_tr_n, g_tr_reached, g_tr_lh_host);
        } else {
            g_res[i] = nr.res;
            uint8_t rf = CN_RF_DONE;
            if (nr.deferred) rf |= CN_RF_DEFERRED;
            if (nr.blocked)  rf |= CN_RF_BLOCKED;
            g_res_flags[i] = rf;
            CnJobMeta& j = g_jobs[i];
            if (rf == CN_RF_DONE && !strcmp(j.kind, "http") && nr.location[0]) cn_loc_store(i, nr.location);
            LOGD("cn", "%s %s %s ok=%d %.0fms loss=%.0f%%%s%s", j.kind, j.target_kind, j.host,
                 g_res[i].ok, g_res[i].rtt_ms, g_res[i].loss_pct,
                 nr.deferred ? " DEFER" : "", nr.blocked ? " BLOCKED" : "");
            // 54: AUTONOMICZNY trace tylko dla realnie wykonanej sondy (nie dla deferred/blocked!).
            if (rf == CN_RF_DONE && !strcmp(j.kind, "icmp") && !strcmp(j.target_kind, "peer") &&
                g_res[i].loss_pct >= 100 && !g_tr_launched && g_tr_job < 0 && tr_cd_ok(j.host) &&
                (long)(millis() - g_tr_next) >= 0) {       // globalny CD: max 1 trace / trace_cd_ms
                NetJob tj; memset(&tj, 0, sizeof(tj));
                tj.src = NW_CHECKNET; tj.ref_idx = (int16_t)i;
                strlcpy(tj.job.kind, "trace", sizeof(tj.job.kind));
                strlcpy(tj.job.host, j.host, sizeof(tj.job.host));
                strlcpy(tj.job.to_region, j.to_region, sizeof(tj.job.to_region));   // kraj peera → geo_ok
                if (net_worker_enqueue(tj, false)) {
                    g_tr_launched = true; tr_cd_add(j.host); g_outstanding++;
                    g_tr_next = millis() + g_cfg.trace_cd_ms;
                }
            }
        }
    }

    if (g_outstanding > 0) g_outstanding--;
    if (g_outstanding == 0) cn_finish_cycle();
}

bool checknet_busy() { return g_state != CN_IDLE; }

void checknet_update() {
    // Samonapęd rdzenia: odpal cykl gdy czas i idle. checknet_run() sam sprawdza wifi/ws.
    if (g_state == CN_IDLE && g_cfg.enabled && !tunnel_active() && (long)(millis() - g_nextRun) >= 0) {
        cn_schedule_next();
        checknet_run();
        return;
    }
    if (g_state == CN_WAIT) {
        if (millis() - g_waitStart > CHECKNET_ASSIGN_TIMEOUT_MS) g_state = CN_IDLE;
        return;
    }
    if (g_state == CN_COLLECT) {
        // Awaryjny limit: zgubiony wynik nie może zawiesić cyklu na wieki.
        if (millis() - g_collectStart > NET_COLLECT_TIMEOUT_MS) {
            LOGW("cn", "collect timeout (outstanding=%d) — sending partial", g_outstanding);
            cn_finish_cycle();
        }
    }
}
