#pragma once
#include <ArduinoJson.h>
#include <IPAddress.h>

// checknet: pomiary jakości internetu sterowane przez BE.
// Cykl: checknet_run() -> WS check_assign -> BE odsyła check_jobs -> mierzymy ICMP
// (rtt/jitter/loss, async, nie blokuje pętli) -> WS check_result.
struct NetResult;   // net_worker.h (fwd — unikamy cyklu include)

void checknet_init();
void checknet_run();                    // wyzwól cykl (rdzeń samonapędza; akcja skryptu deprecated)
void checknet_update();                 // wołaj z loop() — samonapęd + maszyna stanów
void checknet_on_jobs(JsonArray jobs);  // z ws_client przy check_jobs
void checknet_on_net_result(const NetResult& nr);  // wynik sondy z net_worker (dispatch w loop)
// Config z BE (WS cn_config): enabled + interwał (adaptacyjny wg floty) + limity
// + globalny cooldown autonomicznego trace (trace_cd_s). Persist w NVS.
void checknet_set_config(bool enabled, uint32_t interval_ms, int max_jobs, int ping_count, uint32_t trace_cd_s);
bool checknet_busy();                   // cykl w toku

// ── Współdzielone typy sond (używa też monitors.cpp — REUSE executorów R2) ──
struct CnJob {
    char kind[6];            // icmp|tcp|dns|http
    char host[64];
    char target_kind[8];
    char to_region[8];
    char to_lat[16];
    char to_lon[16];
    int  count;              // icmp: pakiety
    int  port;               // tcp/http
    int  timeout_ms;         // per-probe (0 = default per kind)
    char path[64];           // http
    char expected[40];       // dns: oczekiwane IP (prefix); integralność
    uint16_t expected_status; // http (0 = dowolny 2xx/3xx)
    uint8_t  https;          // http: 1=https
    uint8_t  http_get;       // http: 0=HEAD, 1=GET
    uint8_t  phases;         // http: 1 = zmierz DNS i TCP-connect OSOBNO (check-now)
};
enum CnTlsState : uint8_t {
    CN_TLS_NONE       = 0,   // plain HTTP lub brak ukończonego handshake TLS
    CN_TLS_UNVERIFIED = 1,   // HTTPS bez weryfikacji certyfikatu
    CN_TLS_VERIFIED   = 2,   // HTTPS ze zweryfikowanym łańcuchem CA (ESP-IDF CA bundle)
    CN_TLS_CERT_ERR   = 3,   // HTTPS odrzucone z powodu błędu certyfikatu X.509/CN/CA/daty
};

struct CnResult {
    bool  ok;
    float rtt_ms;            // pierwotna latencja: rtt(icmp)/connect(tcp)/resolve(dns)/total(http)
    float jitter_ms;         // icmp
    float loss_pct;          // icmp
    int   samples;           // icmp
    float ttfb_ms;           // http (czas do pierwszego bajtu odpowiedzi)
    int   status_code;       // http
    bool  match;             // dns (vs expected)
    uint8_t tls_state;       // http: CnTlsState (jawne oznaczenie VERIFY_NONE dla sond HTTPS)
    char  resolved_ip[40];   // dns; http+phases: IP celu z fazy DNS (jest TEŻ gdy sonda padnie)
    // http+phases — rozbicie na fazy. Sens: http total = DNS+TCP+TLS+czas_myślenia_serwera,
    // więc jako miara ODLEGŁOŚCI jest bezużyteczny. Czysty TCP-connect to dokładnie 1 RTT
    // bez przetwarzania serwera → jedyna uczciwa linijka (porównywalna z podłogą pingu).
    float dns_ms;            // -1 = nie mierzono, 0 = z cache
    float tcp_ms;            // -1 = nie mierzono / connect padł
};

// Górne granice czasu sond (N6 — chronią 30 s okno rezerwacji OTA net_worker_hold)
#define CN_HTTP_MAX_TIMEOUT_MS 10000
#define CN_TCP_MAX_TIMEOUT_MS  5000

// Egzekutory blokujące (tcp/dns/http) — współdzielone z monitors.cpp.
// Gdy podano pinned_ip (zweryfikowany adres publiczny z net_workera), tcp i http
// łączą się wprost do niego bez ponownego DNS, a http wyłącza automatyczne przekierowania
// (opcjonalnie zwraca przefiltrowany nagłówek Location przy odpowiedzi 3xx do out_location).
// pre_elapsed_ms odejmuje czas zużyty na DNS i bramkę RAM; abort_fn przerywa na żądanie OTA.
void cn_probe_tcp(CnJob& j, CnResult& r, const IPAddress* pinned_ip = nullptr,
                  uint32_t pre_elapsed_ms = 0, bool (*abort_fn)() = nullptr);
void cn_probe_dns(CnJob& j, CnResult& r, uint32_t budget_ms = 5000u, bool (*abort_fn)() = nullptr);
void cn_probe_http(CnJob& j, CnResult& r, const IPAddress* pinned_ip = nullptr,
                   float pre_dns_ms = -1.0f, char* out_location = nullptr, size_t out_location_cap = 0,
                   uint32_t pre_elapsed_ms = 0, bool (*abort_fn)() = nullptr);
