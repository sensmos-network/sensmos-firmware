#pragma once
#include <Arduino.h>
#include "net_transport.h"
#include "config.h"       // MAX_DATA_LEN
#include "checknet.h"     // CnJob, CnResult (deskryptor sondy + wynik)
#include "traceroute.h"   // TrHop

// Async net worker ("wór") — DOCS/dev/ASYNC-QUEUE.md.
// Jeden task na core 1 pobiera po jednym jobie z kolejek (hi=monitory > lo=checknet),
// wykonuje sonde (JEDEN TLS/socket naraz — heap-safe) i odsyla wynik do resultQ.
// loop() tylko kolejkuje (enqueue) i konsumuje wyniki (poll) — nigdy nie blokuje sie na TLS.

enum NetSrc : uint8_t { NW_CHECKNET = 0, NW_MONITOR = 1, NW_SCRIPT = 2, NW_SYSTEM = 3, NW_PUNCH = 4, NW_CHECKNOW = 5, NW_INTEGRATION = 6, NW_WSWD = 7, NW_MQTT = 8, NW_WIFIENV = 9 };

struct NetJob {
    uint8_t src;        // NetSrc — steruje priorytetem (hi/lo) i routingiem wyniku
    int32_t ref_id;     // monitor: id monitora; skrypt: token await; checknet: nieuzywane
    int16_t ref_idx;    // monitor: slot; checknet: indeks joba; skrypt: indeks kroku
    uint32_t enq_ms;    // stemplowane w net_worker_enqueue (metryka czekania w kolejce)
    CnJob   job;        // job.kind decyduje o executorze: icmp|tcp|dns|http|trace|fetch|whook
    // skrypty (fetch/webhook): pelny URL + body (template wypelniony przy odpaleniu kroku)
    char    url[MAX_DATA_LEN];
    char    body[160];      // whook: POST body (body_tmpl[128] + wartości; 256 było na wyrost)
    char    fetch_path[48]; // fetch: JSON path (ekstrakcja na workerze)
};

struct NetResult {
    uint8_t  src;
    int32_t  ref_id;
    int16_t  ref_idx;
    bool     deferred;  // http/TLS pominiete (za maly ciagly blok) — retry, nie licz jako fail
    bool     blocked;   // cel TRWALE nieuzywalny (prywatny / nierozwiazywalny / hijack DNS na prywatne IP).
                        // Dla monitora to normalna PORAZKA (zla domena = klient ma dostac alert), nie retry —
                        // inaczej monitor wisial w 'unknown' w nieskonczonosc i nikt sie nie dowiadywal.
    uint32_t heap_largest;  // largest-block z CHWILI decyzji o defer (log w loop bylby mylacy)
    bool     is_trace;  // wynik traceroute (hops[] wypelnione)
    CnResult res;
    // fetch: wartosc wyciagnieta JSON-path na workerze + payload raportu do BE;
    // http (3xx przy no_redir): przefiltrowany naglowek Location (wzajemnie wykluczajace sie)
    float    store_val;
    bool     has_value;
    union {
        char payload[128];
        char location[128];
    };
    TrHop    hops[TR_MAX_HOPS];
    int16_t  hop_n;
    bool     reached;
    char     lh_host[80];   // rDNS (PTR) najgłębszego publicznego hopa — walidacja ccTLD w checknet
};

bool     net_worker_init();                      // twórz task + kolejki (po WiFi/traceroute_init)
bool     net_worker_enqueue(const NetJob& j, bool hi);  // hi=true → priorytet monitorów
bool     net_worker_poll(NetResult& out);        // pobierz jeden gotowy wynik (nieblokujące)
bool     net_worker_hold(uint32_t timeout_ms);   // OTA: poczekaj na koniec joba i wstrzymaj kolejne (loop)
void     net_worker_release();                   // OTA: wznów workera po nieudanej aktualizacji
uint16_t net_worker_pending();                   // głębokość kolejek hi+lo (metryka)
// Metryki saturacji (ASYNC-QUEUE §10) — wołaj 1/min z pinga; busy% liczone od
// poprzedniego wywołania (okno = okres raportowania), wait = EMA czekania w kolejce.
void     net_worker_stats(uint16_t* wait_ms, uint8_t* busy_pct, uint16_t* depth);
uint8_t  net_worker_last_busy();   // ostatni policzony busy% (bez resetu okna) — do [health]

// Walidacja celów publicznych (wspólne reguły z BE probe_logic.js):
// ścisły parser kanonicznego IPv4 (bez wiodących zer, oct/hex, skrótów),
// filtr zakresów prywatnych/specjalnych oraz walidacja składni nazwy hosta.
bool     nw_parse_ipv4_strict(const char* s, uint8_t out[4]);
bool     nw_ipv4_is_public(uint8_t a, uint8_t b, uint8_t c, uint8_t d);
bool     nw_ipv4_u32_is_public(uint32_t net_order_ip);
bool     nw_host_public_syntax(const char* host, bool allow_ip = true);
