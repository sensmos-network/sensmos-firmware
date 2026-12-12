#pragma once
#include <Arduino.h>
#include "lora_config.h"   // LORA_ENABLED — dokleja sufiks do wersji (niżej)

// Jeden numer bazowy dla obu wariantow — podbijasz go w JEDNYM miejscu przy wydaniu.
// Sufiks "-lora" dokleja sie sam z flagi kompilacji, zeby build radiowy dalo sie odroznic
// w panelu i zeby rollout floty nigdy nie zlapal plytek z radiem (rozne stringi wersji).
#define FW_BASE "1.18"
#define WS_PROTO 2          // 2 = pomiary jako `measure` (checknet, punch); wersja protokołu WS: kontrakt/protokol/ws.md §1.1
// Biny testowe OTA (ota.cpp, OTA_FAULT_INJECT=N) mają sufiks "-fiN" — inna wersja niż wydanie;
// inne biny testowe: -DFW_TEST_TAG=xyz daje sufiks "-xyz".
#define FW_FI_STR2(x) #x
#define FW_FI_STR(x)  FW_FI_STR2(x)
#if defined(OTA_FAULT_INJECT) && OTA_FAULT_INJECT
  #define FW_FI_SUFFIX  "-fi" FW_FI_STR(OTA_FAULT_INJECT)
#elif defined(FW_TEST_TAG)
  #define FW_FI_SUFFIX  "-" FW_FI_STR(FW_TEST_TAG)
#else
  #define FW_FI_SUFFIX  ""
#endif
#if LORA_ENABLED
  #define FW_VERSION FW_BASE "-lora2" FW_FI_SUFFIX
#else
  #define FW_VERSION FW_BASE FW_FI_SUFFIX
#endif

struct NetResult;   // net_worker.h (fwd)

// Współdzielony bufor TX (RAM-AUDIT 0.49): batch (final payload) i checknet (results JSON)
// budują duże JSON-y NAPRZEMIENNIE w kontekście loop() — nigdy równolegle. Jeden scratch
// zamiast osobnych staticów (2800+3072) oszczędza ~2.8KB .bss. NIE używać z innych tasków.
#define TX_SCRATCH_LEN 3072
extern char g_tx_scratch[TX_SCRATCH_LEN];

void data_sender_init();
void data_sender_tick();
void data_sender_on_net_result(const NetResult& nr);  // wynik skanu WiFi z wora
void data_sender_trigger();
void        data_sender_send_ping();                     // heartbeat: heap + metryki wora (q_lag/q_busy/...)
