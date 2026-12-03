/**
 * SENSMOS Firmware — Async net worker ("wór")
 * Jeden task (core 1) serializuje calą pracę sieciową: max 1 TLS naraz → heap-safe,
 * a loop() nie blokuje się na sondach. Priorytet: hi (monitory) przed lo (checknet).
 * Executory tcp/dns/http współdzielone z checknet (cn_probe_*); icmp blokujący własny;
 * trace przez traceroute_run. Zero WS/entity/store tutaj — worker tylko mierzy i odsyła.
 */
#include "net_worker.h"
#include "config.h"
#include "log.h"
#include "wifi_manager.h"
#include "http_internal.h"      // http_begin_url (fetch/webhook)
#include "http_client_util.h"   // http_post_json (webhook)
#include "rdns.h"               // PTR last-hopa (walidacja geo trace)
#include "punch.h"              // UDP hole punch (stun/punch executory + gate)
#include "node_integration.h"   // NW_INTEGRATION: ciało batcha telemetrycznego
#include "wifi_env.h"           // kind "wenv": fingerprint WiFi (hashe BSSID/SSID)
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <ctype.h>
#include <math.h>
#include <esp_task_wdt.h>
#include <strings.h>
#include "ping/ping_sock.h"
#include "lwip/ip_addr.h"
#include "lwip/sockets.h"
#include "tunnel.h"   // 0.68: tunnel_active() — przy sesji terminalowej TLS czeka na większy blok (rezerwa tunelu)

static QueueHandle_t s_hiQ = nullptr, s_loQ = nullptr, s_resQ = nullptr;
static volatile bool s_busy = false;
// Worker trzyma s_run przez czas joba; OTA bierze go, żeby nowe joby (TLS) nie konkurowały
// z pobieraniem o stertę. Mutex oddawany przed wysyłką wyniku, więc pełna s_resQ nie blokuje OTA.
static SemaphoreHandle_t s_run = nullptr;
static volatile bool     s_hold = false;   // OTA czeka: nie bierz s_run ponownie (worker ma wyższy priorytet niż loop)
// metryki (worker pisze, loop czyta 1/min — telemetria, wyścigi nieszkodliwe)
static volatile uint32_t s_busy_acc_ms = 0;   // suma czasu wykonywania w oknie
static volatile float    s_wait_ema    = 0;   // EMA czekania joba w kolejce (ms)
static uint32_t          s_win_start   = 0;   // początek okna busy% (reset przy odczycie)
static uint8_t           s_last_busy   = 0;   // ostatni policzony busy% (cache dla [health])

// ── ICMP blokujący (tylko worker — jeden task, więc statyki bezpieczne) ──
static volatile int   w_recv;
static volatile float w_sum, w_sumsq;
static volatile bool  w_done;
static void w_ok(esp_ping_handle_t h, void*) {
    uint32_t el = 0; esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &el, sizeof(el));
    w_recv++; w_sum += (float)el; w_sumsq += (float)el * (float)el;
}
static void w_to(esp_ping_handle_t, void*) {}
static void w_end(esp_ping_handle_t, void*) { w_done = true; }

static bool nw_is_held() { return __atomic_load_n(&s_hold, __ATOMIC_ACQUIRE); }

static void nw_probe_icmp(CnJob& j, CnResult& r, const IPAddress* pinned_ip) {
    int cnt = j.count > 0 ? j.count : CHECKNET_PING_COUNT;
    if (cnt > 10) cnt = 10;
    ip_addr_t target; memset(&target, 0, sizeof(target));
    uint8_t oct[4];
    if (pinned_ip) {
        if (!nw_ip_to_ipv4(*pinned_ip, oct)) { r.ok = false; r.loss_pct = 100; return; }
    } else {
        IPAddress ip;
        if (!nw_resolve_ipv4(j.host, ip) || !nw_ip_to_ipv4(ip, oct)) {
            r.ok = false; r.loss_pct = 100; return;
        }
    }
    IP_ADDR4(&target, oct[0], oct[1], oct[2], oct[3]);
    w_recv = 0; w_sum = 0; w_sumsq = 0; w_done = false;
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr = target;
    cfg.count       = cnt;
    cfg.timeout_ms  = CHECKNET_PING_TIMEOUT_MS;
    cfg.interval_ms = CHECKNET_PING_INTERVAL_MS;
    cfg.task_stack_size = 2560;
    esp_ping_callbacks_t cbs = {};
    cbs.on_ping_success = w_ok; cbs.on_ping_timeout = w_to; cbs.on_ping_end = w_end;
    esp_ping_handle_t s = nullptr;
    if (esp_ping_new_session(&cfg, &cbs, &s) != ESP_OK || !s) { r.ok = false; r.loss_pct = 100; return; }
    esp_ping_start(s);
    unsigned long t0 = millis();
    unsigned long budget = (unsigned long)cnt * (CHECKNET_PING_TIMEOUT_MS + CHECKNET_PING_INTERVAL_MS) + 500;
    while (!w_done && !nw_is_held() && millis() - t0 < budget) vTaskDelay(pdMS_TO_TICKS(20));
    bool held_abort = (!w_done && nw_is_held());
    esp_ping_stop(s); esp_ping_delete_session(s);
    // 54: przerwanie przez OTA w trakcie pingu unieważnia niekompletne próbki (bez fałszywej straty)
    if (held_abort) {
        r.rtt_ms = 0; r.jitter_ms = 0; r.loss_pct = 100; r.samples = 0; r.ok = false;
        return;
    }
    int recv = w_recv; r.samples = recv;
    if (recv > 0) {
        float avg = w_sum / recv;
        float var = w_sumsq / recv - avg * avg; if (var < 0) var = 0;
        r.rtt_ms = avg; r.jitter_ms = sqrtf(var);
        r.loss_pct = 100.0f * (cnt - recv) / cnt; r.ok = true;
    } else { r.rtt_ms = 0; r.jitter_ms = 0; r.loss_pct = 100; r.ok = false; }
}

// ── Fetch (skrypty): GET + JSON-path na workerze ──────────────
// (logika 1:1 z dawnego script_async — wartosc po sciezce "a.b.0.c")
static float nw_json_path(JsonDocument& doc, const char* path) {
    if (!path || strlen(path) == 0) {
        if (doc.is<JsonObject>()) {
            for (JsonPair kv : doc.as<JsonObject>()) {
                if (kv.value().is<float>() || kv.value().is<int>())
                    return kv.value().as<float>();
            }
        } else if (doc.is<float>() || doc.is<int>()) {
            return doc.as<float>();
        }
        return NAN;
    }
    char buf[64]; strncpy(buf, path, sizeof(buf)-1); buf[sizeof(buf)-1] = '\0';
    JsonVariant node = doc.as<JsonVariant>();
    char* tok = strtok(buf, ".");
    while (tok && !node.isNull()) {
        bool is_num = true;
        for (int i = 0; tok[i]; i++) if (!isdigit(tok[i])) { is_num = false; break; }
        if (is_num && node.is<JsonArray>()) node = node.as<JsonArray>()[atoi(tok)];
        else                                node = node[tok];
        tok = strtok(nullptr, ".");
    }
    if (node.is<float>() || node.is<int>()) return node.as<float>();
    if (node.is<const char*>()) {
        float v = atof(node.as<const char*>());
        return (v != 0.0f || strcmp(node.as<const char*>(), "0") == 0) ? v : NAN;
    }
    return NAN;
}

// Guard TLS: poczekaj az bedzie ciagly blok na sesje (~45KB). Dolki largest-block to
// glownie bursty buforow RX drivera WiFi (HA/WS/sondy naraz) — trwaja 3-8s i MIJAJA.
// Retry do 8s zamiast DEFER (ktory kosztuje caly cykl monitora). Worker jest szeregowy,
// wiec czekanie niczego nie blokuje poza samym worem; opoznienie widac w q_lag.
static bool nw_wait_tls_heap(uint32_t* out_blk) {
    // 0.68 (B): sesja terminalowa → podnieś próg o rezerwę tunelu, żeby TLS (~34KB) nie zjadł
    // bloku potrzebnego tunelowi (WS enc/TX). Monitor NIE pada — odracza cykl (DEFER) i wróci,
    // gdy blok wróci (między burstami htopa). Bez tunelu — próg jak dotąd (30k).
    const uint32_t need = MONITORS_HTTP_MIN_HEAP + (tunnel_active() ? TUNNEL_TLS_RESERVE : 0);
    uint32_t blk = ESP.getMaxAllocHeap();
    for (int t = 0; t < 80 && blk < need; t++) {
        if (nw_is_held()) { if (out_blk) *out_blk = blk; return false; }
        vTaskDelay(pdMS_TO_TICKS(100));
        blk = ESP.getMaxAllocHeap();
    }
    if (out_blk) *out_blk = blk;
    return blk >= need;
}

// Guard TLS dla url https:// — plain http nie potrzebuje ciaglego bloku
static bool nw_tls_defer(const char* url, uint32_t* out_blk) {
    if (strncmp(url, "https://", 8) != 0) return false;
    return !nw_wait_tls_heap(out_blk);
}

// 0.71 — UNIWERSALNA bramka RAM per job. Minimalny wolny TOTAL heap, by BEZPIECZNIE wykonać job
// danego typu (zostawiając zapas dla loop()/WebServer/WS — alokują asynchronicznie i padają na
// bad_alloc przy OOM = crash 0.70). TLS dodatkowo wymaga ciągłego bloku ≥ MONITORS_HTTP_MIN_HEAP.
static uint32_t nw_gate_min_free(const char* k) {
    if (!strcmp(k, "http") || !strcmp(k, "fetch") || !strcmp(k, "whook"))  // whook: może być https (integracja/skrypt)
        return HEAP_GATE_TLS + (tunnel_active() ? TUNNEL_TLS_RESERVE : 0);
    if (!strcmp(k, "trace")) return HEAP_GATE_MED;
    return HEAP_GATE_LIGHT;
}
static bool nw_heap_gate(const char* k, uint32_t job_t0, uint32_t budget, uint32_t* out_free, uint32_t* out_blk) {
    bool tls = (!strcmp(k, "http") || !strcmp(k, "fetch") || !strcmp(k, "whook"));
    uint32_t need = nw_gate_min_free(k), freeh = 0, blk = 0;
    for (int t = 0; t < 25; t++) {  // max ~500 ms, sprawdzanie s_hold co 20 ms (N6)
        uint32_t elapsed = (uint32_t)(millis() - job_t0);
        if (nw_is_held() || elapsed >= budget) break;
        freeh = ESP.getFreeHeap(); blk = ESP.getMaxAllocHeap();
        if (freeh >= need && (!tls || blk >= MONITORS_HTTP_MIN_HEAP)) break;
        uint32_t left = budget - elapsed;
        vTaskDelay(pdMS_TO_TICKS(left < 20u ? left : 20u));
    }
    if (out_free) *out_free = freeh;
    if (out_blk)  *out_blk  = blk;
    return !nw_is_held() && freeh >= need && (!tls || blk >= MONITORS_HTTP_MIN_HEAP);
}

// 0.72: strumieniowy odbiór body z twardym capem. getString() alokował CAŁE body wg
// Content-Length (strona 40KB = spike +40KB w środku sesji TLS) + druga kopia w `clean`.
// Teraz: jeden bufor FETCH_BODY_LIMIT, chunked dekoduje HTTPClient (writeToStream),
// strip znaków kontrolnych w locie, po capie transfer przerwany (mamy swoje).
struct FetchCapStream : public Stream {
    char*  buf;
    size_t cap, len = 0;
    FetchCapStream(char* b, size_t c) : buf(b), cap(c) {}
    size_t write(uint8_t c) override {
        if (len >= cap) return 0;                          // cap → writeToStream przerywa
        if (c >= 0x20 || c == '\0') buf[len++] = (char)c;  // kontrolne (\n\t\r) psuły JSON
        return 1;
    }
    size_t write(const uint8_t* d, size_t n) override {
        size_t i = 0;
        for (; i < n; i++) if (!write(d[i])) break;
        return i;
    }
    int available() override { return 0; }
    int read()      override { return -1; }
    int peek()      override { return -1; }
};

static void nw_run_fetch(NetJob& nj, NetResult& out) {
    CnResult& r = out.res;
    if (nw_tls_defer(nj.url, &out.heap_largest)) { out.deferred = true; return; }
    WiFiClientSecure sec;
    HTTPClient http;
    if (!http_begin_url(http, sec, String(nj.url))) { r.ok = false; return; }
    http.setTimeout(HTTP_TIMEOUT_FETCH);
    http.setUserAgent(HTTP_PROBE_UA);                              // fetch/change-watcher: jak browser
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);        // przejdź 301/302 do realnej treści
    http.setRedirectLimit(HTTP_PROBE_REDIRECT_MAX);
    int code = http.GET();
    r.status_code = code;
    if (code != 200) {
        http.end();
        r.ok = false;
        snprintf(out.payload, sizeof(out.payload), "{\"http_error\":%d,\"status\":%d}", code, code);
        return;
    }
    char* buf = (char*)malloc(FETCH_BODY_LIMIT + 1);
    if (!buf) {
        http.end();
        r.ok = false;
        snprintf(out.payload, sizeof(out.payload), "{\"http_error\":-1,\"status\":0}");
        return;
    }
    FetchCapStream capw(buf, FETCH_BODY_LIMIT);
    http.writeToStream(&capw);                                     // dekoduje chunked; po capie krótki write → stop
    http.end();
    buf[capw.len] = 0;
    r.ok = true;
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, buf);          // uwaga: doc linkuje stringi z buf (zero-copy)
    if (!err) {
        float val = nw_json_path(doc, nj.fetch_path[0] ? nj.fetch_path : nullptr);
        if (!isnan(val)) {
            out.has_value = true; out.store_val = val;
            snprintf(out.payload, sizeof(out.payload), "{\"value\":%.4f,\"path\":\"%s\"}", val, nj.fetch_path);
        } else {
            serializeJson(doc, out.payload, sizeof(out.payload));   // raw fallback do BE
        }
    } else {
        float plain = atof(buf);                                    // nie-JSON → plain number
        if (plain != 0.0f) {
            out.has_value = true; out.store_val = plain;
            snprintf(out.payload, sizeof(out.payload), "{\"value\":%.4f}", plain);
        } else {
            r.ok = false;
            snprintf(out.payload, sizeof(out.payload), "{\"parse_error\":0,\"status\":0}");
        }
    }
    free(buf);
}

static void nw_run_webhook(NetJob& nj, NetResult& out) {
    if (nw_tls_defer(nj.url, &out.heap_largest)) { out.deferred = true; return; }
    // NW_INTEGRATION: ciało (batch telemetryczny) w statyku node_integration, nie w nj.body (za małe)
    const char* body = (nj.src == NW_INTEGRATION) ? node_integration_wor_body()
                                                  : (nj.body[0] ? nj.body : "{}");
    int code = http_post_json(nj.url, body, HTTP_TIMEOUT_WEBHOOK);
    out.res.status_code = code;
    out.res.ok = (code >= 200 && code < 400);
}

// ── Skan WiFi (NW_SYSTEM) — na worze, bo DRIVER trzyma ~34KB przez ~7s skanu ──
// Serializacja z TLS = zero kolizji z guardem heapu (DEFER-y monitorow przy skanie).
// Wynik (liczba sieci) w res.samples; scanDelete od razu — nie trzymac rekordow AP.
static void nw_run_scan(NetResult& out) {
    WiFi.scanDelete();
    WiFi.scanNetworks(true);                       // async start (task WiFi)
    int n = WIFI_SCAN_RUNNING;
    unsigned long t0 = millis();
    // Czekaj AŻ SKOŃCZY (hard cap 30s): wyjście z trwającym skanem = driver dalej trzyma
    // ~34KB i mierzy, a worker już odpala TLS → DEFER-y. Sens serializacji = skan MUSI
    // domknąć się zanim worker weźmie następny job.
    while ((n = WiFi.scanComplete()) == WIFI_SCAN_RUNNING && millis() - t0 < 30000UL)
        vTaskDelay(pdMS_TO_TICKS(200));
    out.res.ok = n >= 0;
    out.res.samples = n > 0 ? n : 0;
    WiFi.scanDelete();
    LOGD("net", "wifi scan: %d nets in %lums", n, millis() - t0);
}

// ── Ścisły parser IPv4 + zakresy specjalne (zgodne 1:1 z BE probe_logic.js) ──
bool nw_parse_ipv4_strict(const char* s, uint8_t out[4]) {
    if (!s || !*s) return false;
    const char* p = s;
    for (int i = 0; i < 4; i++) {
        if (*p < '0' || *p > '9') return false;
        if (*p == '0' && p[1] >= '0' && p[1] <= '9') return false;  // zakaz wiodących zer (ósemkowe)
        unsigned val = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            if (++digits > 3) return false;
            val = val * 10u + (unsigned)(*p - '0');
            p++;
        }
        if (val > 255u) return false;
        out[i] = (uint8_t)val;
        if (i < 3) {
            if (*p != '.') return false;
            p++;
        }
    }
    return *p == '\0';
}

bool nw_ipv4_is_public(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    (void)d;
    if (a == 0)                          return false;   // 0.0.0.0/8
    if (a == 10)                         return false;   // 10.0.0.0/8
    if (a == 100 && (b & 0xC0) == 64)    return false;   // 100.64.0.0/10 (CGNAT)
    if (a == 127)                        return false;   // 127.0.0.0/8
    if (a == 169 && b == 254)            return false;   // 169.254.0.0/16 (link-local)
    if (a == 172 && (b & 0xF0) == 16)    return false;   // 172.16.0.0/12
    if (a == 192 && b == 0 && c == 0)    return false;   // 192.0.0.0/24 (IETF protocol)
    if (a == 192 && b == 0 && c == 2)    return false;   // 192.0.2.0/24 (TEST-NET-1)
    if (a == 192 && b == 88 && c == 99)  return false;   // 192.88.99.0/24 (6to4 relay)
    if (a == 192 && b == 168)            return false;   // 192.168.0.0/16
    if (a == 198 && (b & 0xFE) == 18)    return false;   // 198.18.0.0/15 (benchmark)
    if (a == 198 && b == 51 && c == 100) return false;   // 198.51.100.0/24 (TEST-NET-2)
    if (a == 203 && b == 0 && c == 113)  return false;   // 203.0.113.0/24 (TEST-NET-3)
    if (a >= 224)                        return false;   // 224.0.0.0/4 + 240.0.0.0/4
    return true;
}

bool nw_ipv4_u32_is_public(uint32_t ip) {
    return nw_ipv4_is_public((uint8_t)(ip & 0xFF), (uint8_t)((ip >> 8) & 0xFF),
                             (uint8_t)((ip >> 16) & 0xFF), (uint8_t)((ip >> 24) & 0xFF));
}

static bool nw_ends_with_ci(const char* s, size_t slen, const char* suf) {
    size_t flen = strlen(suf);
    if (slen < flen) return false;
    return strncasecmp(s + slen - flen, suf, flen) == 0;
}

bool nw_host_public_syntax(const char* h, bool allow_ip) {
    if (!h) return false;
    size_t l = strlen(h);
    if (l == 0 || l >= 64) return false;

    uint8_t oct[4];
    if (nw_parse_ipv4_strict(h, oct)) {
        return allow_ip && nw_ipv4_is_public(oct[0], oct[1], oct[2], oct[3]);
    }

    if (l < 3) return false;
    if (!strcasecmp(h, "localhost") ||
        nw_ends_with_ci(h, l, ".localhost") ||
        nw_ends_with_ci(h, l, ".local") ||
        nw_ends_with_ci(h, l, ".internal") ||
        nw_ends_with_ci(h, l, ".lan")) return false;

    int labels = 0;
    const char* p = h;
    const char* last_lbl = h;
    size_t last_len = 0;
    while (*p) {
        const char* start = p;
        while (*p && *p != '.') {
            unsigned char c = (unsigned char)*p;
            if (!(isalnum(c) || c == '-')) return false;
            p++;
        }
        size_t llen = (size_t)(p - start);
        if (llen == 0 || llen > 63) return false;
        if (start[0] == '-' || start[llen - 1] == '-') return false;
        last_lbl = start;
        last_len = llen;
        labels++;
        if (*p == '.') {
            p++;
            if (!*p) return false;   // zakaz końcowej kropki
        }
    }
    if (labels < 2) return false;

    // TLD: wyłącznie litery [A-Za-z]{2,} albo punycode xn--... — odcina niekanoniczne IP
    // typu 0177.0.0.1, 127.1, 0x7f.0.0.1, 192.168.1.999.
    bool all_alpha = (last_len >= 2);
    for (size_t i = 0; i < last_len && all_alpha; i++) {
        if (!isalpha((unsigned char)last_lbl[i])) all_alpha = false;
    }
    if (all_alpha) return true;
    return last_len >= 5 && strncasecmp(last_lbl, "xn--", 4) == 0;
}

// SSRF guard + jednokrotne rozwiązanie DNS (ograniczone czasowo i przerywalne na OTA)
// oraz pinning zweryfikowanego publicznego IPv4.
enum NwResolveRes : uint8_t { NW_RES_OK = 0, NW_RES_BLOCKED = 1, NW_RES_DNS_FAIL = 2, NW_RES_ABORTED = 3 };

static NwResolveRes nw_resolve_public(const char* host, IPAddress& out_ip, float* out_dns_ms,
                                      uint32_t timeout_ms, bool (*abort_fn)()) {
    if (abort_fn && abort_fn()) return NW_RES_ABORTED;
    if (!host || !*host) return NW_RES_BLOCKED;
    uint8_t oct[4];
    if (nw_parse_ipv4_strict(host, oct)) {
        if (!nw_ipv4_is_public(oct[0], oct[1], oct[2], oct[3])) return NW_RES_BLOCKED;
        out_ip = IPAddress(oct[0], oct[1], oct[2], oct[3]);
        if (out_dns_ms) *out_dns_ms = 0.0f;
        return NW_RES_OK;
    }
    if (!nw_host_public_syntax(host, false)) return NW_RES_BLOCKED;

    IPAddress r;
    unsigned long d0 = millis();
    bool dok = nw_resolve_ipv4(host, r);
    if (out_dns_ms) *out_dns_ms = (float)(millis() - d0);
    if (!dok || !nw_ip_to_ipv4(r, oct)) return NW_RES_DNS_FAIL;
    if (!nw_ipv4_is_public(oct[0], oct[1], oct[2], oct[3])) return NW_RES_BLOCKED;
    out_ip = IPAddress(oct[0], oct[1], oct[2], oct[3]);
    return NW_RES_OK;
}

// ── Wykonanie jednego joba ────────────────────────────────────
static void nw_execute(NetJob& j, NetResult& out) {
    const unsigned long job_t0 = millis();
    memset(&out, 0, sizeof(out));
    out.src = j.src; out.ref_id = j.ref_id; out.ref_idx = j.ref_idx;
    CnResult& r = out.res; r.loss_pct = 100;
    r.dns_ms = -1; r.tcp_ms = -1;
    const char* k = j.job.kind;

    // Wyjątek self-diag (v0.59): gateway-ping — jedyny dozwolony prywatny cel to AKTUALNA
    // brama, porównana bajt po bajcie z żywym WiFi.gatewayIP() (bez alokacji String).
    IPAddress gw_ip;
    bool gw_self = false;
    if (j.src == NW_CHECKNET && !strcmp(k, "icmp") && j.job.host[0]) {
        gw_ip = WiFi.gatewayIP();
        uint8_t hoct[4], gwoct[4];
        if (nw_ip_to_ipv4(gw_ip, gwoct) && (uint32_t)gw_ip != 0 && nw_parse_ipv4_strict(j.job.host, hoct) &&
            hoct[0] == gwoct[0] && hoct[1] == gwoct[1] && hoct[2] == gwoct[2] && hoct[3] == gwoct[3]) {
            gw_self = true;
        }
    }

    // SSRF + pinning: monitor, checknet i check-now (Probe API) rozwiązują nazwę RAZ,
    // sprawdzają pełny katalog zakresów specjalnych i przekazują przypięty IP do executorów.
    bool is_conn_probe = !strcmp(k, "icmp") || !strcmp(k, "tcp") || !strcmp(k, "http") || !strcmp(k, "trace");
    bool need_pin = !gw_self &&
        (j.src == NW_MONITOR || j.src == NW_CHECKNET || j.src == NW_CHECKNOW) &&
        is_conn_probe;

    IPAddress pinned_ip;
    bool has_pinned = false;
    float pre_dns_ms = -1.0f;
    uint32_t job_budget = UINT32_MAX;
    if (!strcmp(k, "http") || !strcmp(k, "tcp") || !strcmp(k, "dns")) {
        bool tcp = !strcmp(k, "tcp");
        uint32_t cap = !strcmp(k, "http") ? CN_HTTP_MAX_TIMEOUT_MS : CN_TCP_MAX_TIMEOUT_MS;
        job_budget = j.job.timeout_ms > 0 ? (uint32_t)j.job.timeout_ms : (tcp ? 3000u : 5000u);
        if (job_budget > cap) job_budget = cap;
    }
    if (need_pin) {
        uint32_t elapsed = (uint32_t)(millis() - job_t0);
        uint32_t dns_to = elapsed < job_budget ? job_budget - elapsed : 0u;
        if (dns_to > 3000u) dns_to = 3000u;
        NwResolveRes rr = nw_resolve_public(j.job.host, pinned_ip, &pre_dns_ms, dns_to, nw_is_held);
        if (rr == NW_RES_ABORTED) {
            out.deferred = true;
            r.ok = false;
            return;
        }
        if (rr == NW_RES_BLOCKED) {
            LOGW("net", "blocked target %s (%s) - private/special (SSRF guard)", j.job.host, k);
            r.ok = false;
            out.blocked = true;
            // MONITOR i CHECKNOW: od razu stan końcowy (bez ponowki).
            // CHECKNET: deferred — prywatny peer to błąd doboru celu, nie awaria łącza.
            out.deferred = (j.src == NW_CHECKNET);
            return;
        }
        if (rr == NW_RES_DNS_FAIL) {
            // Błąd resolvera zamyka próbę połączenia — brak ponownego DNS w executorach.
            LOGD("net", "dns failed for %s (%s)", j.job.host, k);
            r.ok = false;
            r.loss_pct = 100;
            if (!strcmp(k, "http") && j.job.phases) r.dns_ms = pre_dns_ms;
            if (!strcmp(k, "trace")) out.is_trace = true;
            return;
        }
        uint8_t poct[4];
        if (!nw_ip_to_ipv4(pinned_ip, poct)) {
            r.ok = false;
            r.loss_pct = 100;
            if (!strcmp(k, "trace")) out.is_trace = true;
            return;
        }
        has_pinned = true;
        snprintf(r.resolved_ip, sizeof(r.resolved_ip), "%u.%u.%u.%u",
                 poct[0], poct[1], poct[2], poct[3]);
    } else if (gw_self) {
        pinned_ip = gw_ip;
        has_pinned = true;
    }

    // 0.71: UNIWERSALNA bramka RAM — nie startuj joba, jeśli po jego szczycie zostałoby za mało
    // heapu dla loop()/WebServer (crash 0.70: WebServer `new` na wyczerpanym heapie). Za mało → DEFER.
    {
        uint32_t gf = 0, gb = 0;
        if (!nw_heap_gate(k, job_t0, job_budget, &gf, &gb)) {
            out.deferred = true; r.ok = false; out.heap_largest = gb;
            LOGW("wor", "DEFER %s %s | heap=%uk blk=%uk < prog", k, j.job.host, gf / 1024, gb / 1024);
            return;
        }
    }

    if (!strcmp(k, "trace")) {
        out.is_trace = true;
        out.hop_n = has_pinned
            ? (int16_t)traceroute_run_ip(pinned_ip, out.hops, TR_MAX_HOPS, 1000, &out.reached)
            : (int16_t)traceroute_run(j.job.host, out.hops, TR_MAX_HOPS, 1000, &out.reached);
        // Trace z samymi pustymi TTL (brak jakiejkolwiek odpowiedzi) nie jest ok.
        bool any_reply = out.reached;
        for (int h = 0; h < out.hop_n && !any_reply; h++) {
            if (out.hops[h].ip != 0) any_reply = true;
        }
        r.ok = any_reply;
        // rDNS najgłębszego PUBLICZNEGO hopa → tylko checknet (walidacja ccTLD vs kraj peera).
        if (j.src == NW_CHECKNET) {
            for (int h = out.hop_n - 1; h >= 0; h--) {
                uint32_t ip = out.hops[h].ip;
                if (!ip || !nw_ipv4_u32_is_public(ip)) continue;
                rdns_ptr(ip, out.lh_host, sizeof(out.lh_host), 2000);
                break;
            }
        }
        return;
    }
    if (!strcmp(k, "stun"))  { punch_exec_stun(j, out);  return; }
    if (!strcmp(k, "punch")) { punch_exec_punch(j, out); return; }
    if (!strcmp(k, "fetch")) { nw_run_fetch(j, out);   return; }
    if (!strcmp(k, "whook")) { nw_run_webhook(j, out); return; }
    if (!strcmp(k, "scan"))  { nw_run_scan(out);       return; }
    if (!strcmp(k, "wenv"))  { wifi_env_run_scan(out); return; }   // fingerprint WiFi (hashe, wifi_env.cpp)
    if (nw_is_held()) {
        out.deferred = true;
        r.ok = false;
        return;
    }
    const uint32_t pre_ms = (uint32_t)(millis() - job_t0);

    if (!strcmp(k, "http")) {
        cn_probe_http(j.job, r, has_pinned ? &pinned_ip : nullptr, pre_dns_ms,
                      out.location, sizeof(out.location), pre_ms, nw_is_held);
        if (nw_is_held() && !r.ok) out.deferred = true;
        return;
    }
    if (!strcmp(k, "tcp")) {
        cn_probe_tcp(j.job, r, has_pinned ? &pinned_ip : nullptr, pre_ms, nw_is_held);
        if (nw_is_held() && !r.ok) out.deferred = true;
        return;
    }
    if (!strcmp(k, "dns"))   {
        cn_probe_dns(j.job, r, pre_ms < job_budget ? job_budget - pre_ms : 0u, nw_is_held);
        if (nw_is_held() && !r.ok) { out.deferred = true; return; }
        // Probe API DNS: nie ujawniaj prywatnego/specjalnego IP z domowego resolvera.
        if (j.src == NW_CHECKNOW && r.ok) {
            uint8_t oct[4];
            if (!nw_parse_ipv4_strict(r.resolved_ip, oct) || !nw_ipv4_is_public(oct[0], oct[1], oct[2], oct[3])) {
                LOGW("net", "blocked dns result %s - private/special IP", j.job.host);
                r.resolved_ip[0] = 0;
                r.ok = false;
                r.loss_pct = 100;
                out.blocked = true;
            }
        }
        return;
    }
    if (!strcmp(k, "icmp")) {
        nw_probe_icmp(j.job, r, has_pinned ? &pinned_ip : nullptr);
        if (nw_is_held() && !r.ok) out.deferred = true;
        return;
    }
    // nieznany kind → out.res.ok=false (loss 100)
}

// Standard logu wora: nazwa źródła joba (typ akcji).
static const char* nw_src_name(uint8_t s) {
    switch (s) {
        case NW_CHECKNET: return "CN";
        case NW_MONITOR:  return "MON";
        case NW_SCRIPT:   return "SCRIPT";
        case NW_SYSTEM:   return "SYS";
        case NW_PUNCH:    return "PUNCH";
        case NW_CHECKNOW: return "CHECKNOW";
        case NW_INTEGRATION: return "NI";
        default:          return "?";
    }
}

// ── Task: hi przed lo, idle-poll gdy pusto ────────────────────
static void nw_task(void*) {
    NetJob j;
    bool run = false; uint32_t run_t0 = 0, run_h0 = 0; int run_n = 0;
    for (;;) {
        if (s_hold) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if (xSemaphoreTake(s_run, pdMS_TO_TICKS(100)) != pdTRUE) continue;
        // punch-gate: po STUN nie zaczynaj lo-jobów (trace = 30s) — okno punch by przepadło
        bool got = (xQueueReceive(s_hiQ, &j, 0) == pdTRUE) ||
                   (!punch_gate_active() && xQueueReceive(s_loQ, &j, 0) == pdTRUE);
        if (!got) {
            xSemaphoreGive(s_run);
            if (run) {   // kolejki puste → koniec PRZEBIEGU wora: END z podsumowaniem (ile jobów, czas, heap)
                LOGI("wor", "END pass: %d job%s | %ums | heap=%uk->%uk",
                     run_n, run_n == 1 ? "" : "s", millis() - run_t0, run_h0 / 1024, ESP.getFreeHeap() / 1024);
                run = false;
            }
            vTaskDelay(pdMS_TO_TICKS(20)); continue;
        }
        if (!run) {   // pierwszy job przebiegu → BEG
            run = true; run_t0 = millis(); run_n = 0; run_h0 = ESP.getFreeHeap();
            LOGI("wor", "BEG pass | heap=%uk blk=%uk", run_h0 / 1024, ESP.getMaxAllocHeap() / 1024);
        }
        run_n++;
        s_busy = true;
        uint32_t wait = millis() - j.enq_ms;
        s_wait_ema = (s_wait_ema == 0) ? (float)wait : s_wait_ema * 0.7f + (float)wait * 0.3f;
        uint32_t t0 = millis(), jh0 = ESP.getFreeHeap();
        NetResult out;
        nw_execute(j, out);
        uint32_t dt = millis() - t0;
        s_busy_acc_ms += dt;
        // per-job: typ + host + heap before->after + blk + czas + wynik (diff heapu = ile job realnie trzyma)
        LOGI("wor", "  %s %s %s | heap %uk->%uk blk %uk | %ums %s",
             nw_src_name(j.src), j.job.kind, j.job.host, jh0 / 1024, ESP.getFreeHeap() / 1024,
             ESP.getMaxAllocHeap() / 1024, dt, out.deferred ? "DEFER" : (out.res.ok ? "OK" : "FAIL"));
        xSemaphoreGive(s_run);
        xQueueSend(s_resQ, &out, portMAX_DELAY);
        s_busy = false;
    }
}

// ── API ───────────────────────────────────────────────────────
bool net_worker_init() {
    s_hiQ  = xQueueCreate(NET_JOBQ_DEPTH, sizeof(NetJob));
    s_loQ  = xQueueCreate(NET_JOBQ_DEPTH, sizeof(NetJob));
    s_resQ = xQueueCreate(NET_RESQ_DEPTH, sizeof(NetResult));
    s_run  = xSemaphoreCreateMutex();
    if (!s_hiQ || !s_loQ || !s_resQ || !s_run) { LOGE("net", "queue alloc failed"); return false; }
    // prio 5 (>loop=1): sondy głównie blokują na I/O i oddają CPU; spike potwierdził brak
    // głodzenia loop() przy tym prio. Ostatni rdzeń (dual: APP=1, C3 single-core: 0) —
    // nie kolidować z WiFi/lwIP na core 0 tam, gdzie są dwa rdzenie.
    const BaseType_t core = portNUM_PROCESSORS - 1;
    BaseType_t ok = xTaskCreatePinnedToCore(nw_task, "net_worker", NET_WORKER_STACK, nullptr, 5, nullptr, core);
    LOGI("net", "worker up (core %d, stack %d)", (int)core, NET_WORKER_STACK);
    return ok == pdPASS;
}

bool net_worker_enqueue(const NetJob& j, bool hi) {
    QueueHandle_t q = hi ? s_hiQ : s_loQ;
    if (!q) return false;
    NetJob stamped = j;
    stamped.enq_ms = millis();
    return xQueueSend(q, &stamped, 0) == pdTRUE;
}

bool net_worker_hold(uint32_t timeout_ms) {
    if (!s_run) return true;
    s_hold = true;
    uint32_t t0 = millis();
    do {
        if (xSemaphoreTake(s_run, pdMS_TO_TICKS(100)) == pdTRUE) return true;
        esp_task_wdt_reset();
    } while (millis() - t0 < timeout_ms);
    s_hold = false;
    return false;
}

void net_worker_release() {
    if (!s_run) return;
    xSemaphoreGive(s_run);
    s_hold = false;
}

bool net_worker_poll(NetResult& out) {
    if (!s_resQ) return false;
    return xQueueReceive(s_resQ, &out, 0) == pdTRUE;
}

uint16_t net_worker_pending() {
    if (!s_hiQ || !s_loQ) return 0;
    return (uint16_t)(uxQueueMessagesWaiting(s_hiQ) + uxQueueMessagesWaiting(s_loQ));
}


void net_worker_stats(uint16_t* wait_ms, uint8_t* busy_pct, uint16_t* depth) {
    uint32_t now = millis();
    uint32_t win = now - s_win_start;
    if (wait_ms)  *wait_ms  = (uint16_t)(s_wait_ema > 65535 ? 65535 : s_wait_ema);
    uint32_t pct = win > 0 ? (100UL * s_busy_acc_ms) / win : 0;
    if (pct > 100) pct = 100;
    s_last_busy = (uint8_t)pct;
    if (busy_pct) *busy_pct = s_last_busy;
    if (depth) *depth = net_worker_pending() + (s_busy ? 1 : 0);
    s_busy_acc_ms = 0;            // nowe okno od tego odczytu
    s_win_start   = now;
}

uint8_t net_worker_last_busy() { return s_last_busy; }
