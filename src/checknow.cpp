/**
 * SENSMOS Firmware — Check-now (UpFromWhere / Probe API)
 * BE pcha komendę {type:"check", id, url|host, ...} szyfrowanym kanałem WS (ramka BIN, tag GCM
 * ją uwierzytelnia — nie ma osobnego podpisu per-komenda). Trzeci klient net_workera (obok
 * checknet/monitors): bez schedulera i persystencji, jeden slot w locie.
 *
 * Walidacja celu = defense-in-depth (BE waliduje pierwszy): tylko http/https, porty z krótkiej
 * listy, ścisły parser IPv4 z pełnym zestawem zakresów specjalnych (jak BE probe_logic.js) oraz
 * jednokrotne rozwiązanie i przypięcie zweryfikowanego publicznego IP w net_workerze.
 *
 * 1.17 — sondy na żądanie (Probe API, sensmos.com/v1/probes): opcjonalne pole kind.
 * Brak kind = http jak dotąd (starsze BE i landing bez zmian). Nowe rodzaje, wszystkie przez
 * te same executory net_workera co checknet/monitory:
 *   {kind:"tcp",   host, port}   czysty handshake; porty z krótkiej listy (niżej)
 *   {kind:"icmp",  host, count}  ping 1..10 pakietów: rtt, jitter, strata
 *   {kind:"dns",   host}         rozwiązanie nazwy resolverem łącza (bez ujawniania prywatnych IP)
 *   {kind:"trace", host}         ICMP z rosnącym TTL (traceroute v2), hopy w wyniku
 * Wynik: {type:"checknow_result", id, ...}; przy zajętym slocie / pełnej kolejce / odroczeniu /
 * blokadzie zwracamy jawną flagę busy / deferred / blocked z id zamiast milczenia.
 */
#include "checknow.h"
#include "config.h"
#include "data_sender.h"   // g_tx_scratch (współdzielony bufor TX loop)
#include "log.h"
#include "net_worker.h"
#include "ws_client.h"
#include <WiFi.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char   g_id[24] = "";   // id joba BE w locie ("" = wolny slot)
static NetJob g_job;           // kopia joba — retry przy deferred (TLS pominięty przez heap)
static bool   g_retried = false;

static bool id_ok(const char* id) {
    if (!id || !*id) return false;
    size_t n = 0;
    for (const char* p = id; *p; p++, n++) {
        if (n >= sizeof(g_id) - 1) return false;
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
    }
    return true;
}

// Porty dozwolone dla kind=tcp: web, alternatywne web i DNS-over-TLS. Celowo bez SSH/SMTP/baz —
// nod z domowego łącza nie ma być skanerem portów (BE trzyma tę samą listę).
static bool tcp_port_ok(int p) {
    return p == 80 || p == 443 || p == 8080 || p == 8443 || p == 853;
}

static bool path_ok(const char* s) {
    if (!s || *s != '/') return false;
    size_t l = strlen(s);
    if (l >= sizeof(g_job.job.path)) return false;
    for (size_t i = 0; i < l; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c >= 0x7F) return false;
    }
    return true;
}

static size_t appendf(char* buf, size_t cap, size_t n, const char* fmt, ...) {
    if (n >= cap) return cap;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(buf + n, cap - n, fmt, ap);
    va_end(ap);
    if (w < 0) return cap;
    return n + (size_t)w >= cap ? cap : n + (size_t)w;
}

// Jawna odpowiedź odmowy/odroczenia (flag = "busy" | "deferred" | "blocked") z id
// zamiast milczenia lub mylącego ok:false.
static void send_status(const char* id, const char* kind, const char* flag) {
    char buf[192];
    const bool is_http = !kind || !*kind || !strcmp(kind, "http");
    size_t n = 0;
    n = appendf(buf, sizeof(buf), n,
        "{\"type\":\"checknow_result\",\"id\":\"%s\",\"ok\":false,\"rtt_ms\":0,\"status\":0", id);
    if (!is_http)      n = appendf(buf, sizeof(buf), n, ",\"kind\":\"%s\"", kind);
    if (flag && *flag) n = appendf(buf, sizeof(buf), n, ",\"%s\":true", flag);
    n = appendf(buf, sizeof(buf), n, "}");
    if (n < sizeof(buf)) ws_client_send_raw(buf);
}

static bool enqueue_or_busy(NetJob& nj, const char* id, const char* kind) {
    if (!net_worker_enqueue(nj, true)) {
        LOGW("cnow", "worker full — busy %s", id);
        send_status(id, kind, "busy");
        return false;
    }
    strlcpy(g_id, id, sizeof(g_id));
    g_job = nj; g_retried = false;
    return true;
}

void checknow_on_cmd(JsonDocument& doc) {
    const char* id   = doc["id"]   | "";
    const char* kind = doc["kind"] | "http";
    if (!id_ok(id)) return;

    const bool known_kind = !strcmp(kind, "http") || !strcmp(kind, "tcp") ||
                            !strcmp(kind, "icmp") || !strcmp(kind, "dns") || !strcmp(kind, "trace");
    if (!known_kind) {
        LOGW("cnow", "unknown kind %s", kind);
        send_status(id, nullptr, "blocked");
        return;
    }
    if (g_id[0]) {
        LOGW("cnow", "busy (job %s in flight) — reply busy %s", g_id, id);
        send_status(id, kind, "busy");
        return;
    }

    if (strcmp(kind, "http") != 0) {
        const char* host = doc["host"] | "";
        const bool allow_ip = strcmp(kind, "dns") != 0;   // dns: tylko nazwa domeny
        if (!nw_host_public_syntax(host, allow_ip)) {
            LOGW("cnow", "bad/private host for %s: %s", kind, host);
            send_status(id, kind, "blocked");
            return;
        }
        NetJob nj; memset(&nj, 0, sizeof(nj));
        nj.src = NW_CHECKNOW;
        strlcpy(nj.job.host, host, sizeof(nj.job.host));
        if (!strcmp(kind, "tcp")) {
            int port = doc["port"] | 443;
            if (!tcp_port_ok(port)) {
                LOGW("cnow", "tcp port %d blocked", port);
                send_status(id, kind, "blocked");
                return;
            }
            strlcpy(nj.job.kind, "tcp", sizeof(nj.job.kind));
            nj.job.port = port;
            nj.job.timeout_ms = 5000;
        } else if (!strcmp(kind, "icmp")) {
            int cnt = doc["count"] | 4;
            if (cnt < 1) cnt = 1;
            if (cnt > 10) cnt = 10;
            strlcpy(nj.job.kind, "icmp", sizeof(nj.job.kind));
            nj.job.count = cnt;
        } else if (!strcmp(kind, "dns")) {
            strlcpy(nj.job.kind, "dns", sizeof(nj.job.kind));
        } else {
            strlcpy(nj.job.kind, "trace", sizeof(nj.job.kind));
        }
        if (enqueue_or_busy(nj, id, kind))
            LOGI("cnow", "probe %s %s %s", id, nj.job.kind, host);
        return;
    }

    const char* url = doc["url"] | "";
    if (!*url) { send_status(id, "http", "blocked"); return; }
    bool https;
    const char* p = url;
    if      (!strncasecmp(p, "https://", 8)) { https = true;  p += 8; }
    else if (!strncasecmp(p, "http://",  7)) { https = false; p += 7; }
    else { LOGW("cnow", "bad scheme: %s", url); send_status(id, "http", "blocked"); return; }

    char host[64] = "", path[64] = "/";
    const char* slash = strchr(p, '/');
    size_t hl = slash ? (size_t)(slash - p) : strlen(p);
    if (hl == 0 || hl >= sizeof(host)) {
        LOGW("cnow", "bad host len");
        send_status(id, "http", "blocked");
        return;
    }
    memcpy(host, p, hl); host[hl] = 0;
    if (slash) {
        if (!path_ok(slash)) {
            LOGW("cnow", "bad path");
            send_status(id, "http", "blocked");
            return;
        }
        strlcpy(path, slash, sizeof(path));
    }

    int port = 0;                        // 0 → default wg https (cn_probe_http)
    char* colon = strchr(host, ':');
    if (colon) {                         // port w URL: ściśle tylko 80 lub 443
        *colon = 0;
        const char* ps = colon + 1;
        if      (!strcmp(ps, "80"))  port = 80;
        else if (!strcmp(ps, "443")) port = 443;
        else { LOGW("cnow", "port %s blocked", ps); send_status(id, "http", "blocked"); return; }
    }
    if (!nw_host_public_syntax(host, true)) {
        LOGW("cnow", "private/bad host blocked: %s", host);
        send_status(id, "http", "blocked");
        return;
    }

    NetJob nj; memset(&nj, 0, sizeof(nj));
    nj.src = NW_CHECKNOW;
    strlcpy(nj.job.kind, "http", sizeof(nj.job.kind));
    strlcpy(nj.job.host, host,   sizeof(nj.job.host));
    strlcpy(nj.job.path, path,   sizeof(nj.job.path));
    nj.job.port       = port;
    nj.job.https      = https ? 1 : 0;
    // GET domyślnie: HEAD bywa odrzucany (405) → fałszywy DOWN. Probe API może poprosić o HEAD.
    nj.job.http_get   = strcmp(doc["method"] | "GET", "HEAD") == 0 ? 0 : 1;
    nj.job.phases     = 1;      // mierz DNS i TCP osobno — tylko TCP jest uczciwą linijką odległości
    nj.job.timeout_ms = 6000;   // < okno pomiaru BE (11 s) — raport zdąży wrócić
    if (enqueue_or_busy(nj, id, "http"))
        LOGI("cnow", "check %s %s://%s%s", id, https ? "https" : "http", host, path);
}

void checknow_on_net_result(const NetResult& nr) {
    if (!g_id[0]) return;
    const char* kind = g_job.job.kind;
    const bool is_http = !strcmp(kind, "http");

    // deferred = sonda NIE wykonana (za mały ciągły blok na TLS / bramka heapu) —
    // jedna ponowka; przy drugiej odmowie lub pełnej kolejce zwracamy jawnie deferred:true.
    if (nr.deferred) {
        if (!g_retried && net_worker_enqueue(g_job, true)) { g_retried = true; return; }
        LOGW("cnow", "%s %s deferred (blk=%u)", g_id, kind, (unsigned)nr.heap_largest);
        send_status(g_id, kind, "deferred");
        g_id[0] = 0;
        return;
    }
    if (nr.blocked) {
        LOGW("cnow", "%s %s blocked", g_id, kind);
        send_status(g_id, kind, "blocked");
        g_id[0] = 0;
        return;
    }

    // IP celu widziane przez TEN nod (GeoDNS/CDN → inny edge per kraj). Bierzemy je z pojedynczego
    // rozwiązania DNS w workerze, więc mamy je TEŻ przy porażce TCP/HTTP.
    const char* ipStr = nr.res.resolved_ip;
    // Współdzielony bufor TX (loop-only, zero dodatkowego .bss): mieści 30 hopów + kopertę GCM.
    char* const buf = g_tx_scratch;
    const size_t cap = 1536;
    size_t n = 0;
    n = appendf(buf, cap, n,
        "{\"type\":\"checknow_result\",\"id\":\"%s\",\"ok\":%s,\"rtt_ms\":%.0f,\"status\":%d",
        g_id, nr.res.ok ? "true" : "false", nr.res.rtt_ms, nr.res.status_code);
    if (!is_http)           n = appendf(buf, cap, n, ",\"kind\":\"%s\"", kind);
    if (ipStr[0])           n = appendf(buf, cap, n, ",\"ip\":\"%s\"", ipStr);
    if (nr.res.dns_ms >= 0 && is_http) n = appendf(buf, cap, n, ",\"dns_ms\":%.0f", nr.res.dns_ms);
    if (nr.res.tcp_ms >= 0 && is_http) n = appendf(buf, cap, n, ",\"tcp_ms\":%.0f", nr.res.tcp_ms);
    if (is_http && nr.res.ttfb_ms >= 0.0f) n = appendf(buf, cap, n, ",\"ttfb_ms\":%.0f", nr.res.ttfb_ms);
    if (is_http && nr.res.tls_state != CN_TLS_NONE) {
        n = appendf(buf, cap, n, ",\"tls_verified\":%s", nr.res.tls_state == CN_TLS_VERIFIED ? "true" : "false");
        if (nr.res.tls_state == CN_TLS_CERT_ERR) {
            n = appendf(buf, cap, n, ",\"tls_error\":\"cert_verify_failed\"");
        }
    }
    if (is_http && nr.location[0]) {
        if (nr.location[0] == '\\') n = appendf(buf, cap, n, ",\"location\":\"\\\\untrusted\"");
        else                        n = appendf(buf, cap, n, ",\"location\":\"%s\"", nr.location);
    }
    if (!strcmp(kind, "icmp"))
        n = appendf(buf, cap, n, ",\"loss\":%.1f,\"jit\":%.1f,\"n\":%d",
                    nr.res.loss_pct, nr.res.jitter_ms, nr.res.samples);
    if (nr.is_trace) {
        n = appendf(buf, cap, n, ",\"reached\":%s,\"hops\":[", nr.reached ? "true" : "false");
        bool first = true;
        for (int h = 0; h < nr.hop_n && h < TR_MAX_HOPS && n < cap - 64; h++) {
            uint32_t a = nr.hops[h].ip;                  // network order; 0 = cisza na tym TTL
            if (a) n = appendf(buf, cap, n, "%s[%d,\"%u.%u.%u.%u\",%.0f]",
                    first ? "" : ",", nr.hops[h].ttl,
                    (unsigned)(a & 0xFF), (unsigned)((a >> 8) & 0xFF),
                    (unsigned)((a >> 16) & 0xFF), (unsigned)((a >> 24) & 0xFF), nr.hops[h].ms);
            else   n = appendf(buf, cap, n, "%s[%d,null,null]", first ? "" : ",", nr.hops[h].ttl);
            first = false;
        }
        n = appendf(buf, cap, n, "]");
    }
    n = appendf(buf, cap, n, "}");
    if (n >= cap) {
        LOGW("cnow", "result too long — drop %s", g_id);
        g_id[0] = 0;
        return;
    }
    ws_client_send_raw(buf);
    LOGI("cnow", "%s %s ok=%d total=%.0fms dns=%.0f tcp=%.0f status=%d ip=%s",
         g_id, kind, (int)nr.res.ok, nr.res.rtt_ms, nr.res.dns_ms, nr.res.tcp_ms, nr.res.status_code, ipStr[0] ? ipStr : "-");
    g_id[0] = 0;
}
