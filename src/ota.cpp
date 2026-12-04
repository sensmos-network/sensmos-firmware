#include "ota.h"
#include <esp_task_wdt.h>
#include "config.h"
#include "identity.h"
#include "data_sender.h"   // FW_VERSION
#include "ws_client.h"
#include "ws_enc.h"        // komenda ota tylko przez szyfrowany kanał
#include "log.h"
#include "node_log.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include <Preferences.h>
#include <mbedtls/sha256.h>
#include "lora_config.h"   // LORA_ENABLED — decyduje o targecie OTA (niżej)
#include "net_worker.h"

// Biny testowe (nigdy wydaniowe): 1 = zapis pending w NVS "pada" (OTA idzie bez siatki), 2 = brak potwierdzenia
// i nieudany rollBack(), 3 = brak potwierdzenia (rollback po OTA_CONFIRM_TIMEOUT_MS),
// 4 = restart przed potwierdzeniem (rollback po OTA_CONFIRM_BOOTS_MAX bootach).
#ifndef OTA_FAULT_INJECT
#define OTA_FAULT_INJECT 0
#endif

// Build radiowy ma WŁASNY target OTA. Bez tego jedyną drogą wydania było podmienianie
// sensmos-esp32s3.bin, czyli chwilowe wystawienie eksperymentu CAŁEJ flocie S3 — BE nie
// ma bina per node, wysyła całą mapę targetów i to node wybiera swój. Z osobnym kluczem
// płytka z SX1262 nigdy nie weźmie bina floty ani odwrotnie, nawet w jednym rollout.
#if LORA_ENABLED
  // JEDEN target na wszystkie plytki radiowe — piny wykrywa sonda przy starcie
  // (lora_config.h), wiec ten sam bin chodzi na XIAO, Heltecu i reszcie tablicy.
  // Osobny od floty, bo flota nie ma czego robic z RadioLib w binie.
  #define OTA_CHIP "esp32s3-lora"
#elif CONFIG_IDF_TARGET_ESP32
  #define OTA_CHIP "esp32"
#elif CONFIG_IDF_TARGET_ESP32S3
  // Build z octal-PSRAM (PSRAM=opi, wariant N16R8) MUSI brać własny bin — generic-s3
  // (PSRAM=disabled) na N16R8 = martwe WiFi RX (KNOWN-ISSUES #2), a po OTA nie ma
  // powrotu bez USB. Nody N16R8 na FW ≤0.55 zgłaszają się jeszcze jako "esp32s3" —
  // przy ich OTA targetować indywidualnie binem n16r8!
  #ifdef CONFIG_SPIRAM_MODE_OCT
    #define OTA_CHIP "esp32s3-n16r8"
  #else
    #define OTA_CHIP "esp32s3"
  #endif
#elif CONFIG_IDF_TARGET_ESP32C3
  #define OTA_CHIP "esp32c3"
#elif CONFIG_IDF_TARGET_ESP32S2
  #define OTA_CHIP "esp32s2"
#elif CONFIG_IDF_TARGET_ESP32C6
  #define OTA_CHIP "esp32c6"
#else
  #define OTA_CHIP "esp32"
#endif

#define NVS_NS_OTA "sensmos_ota"

static bool          s_confirm_armed = false;
static unsigned long s_boot_ms       = 0;
// Aktualizacja bez znacznika pending (NVS nie przyjął zapisu): znacznik w RTC przeżywa
// ESP.restart(), nowy obraz zgłasza go w identify jako ota_note.
#define OTA_NO_NET_MAGIC 0x4E4F4E54UL
RTC_NOINIT_ATTR static uint32_t s_rtc_no_net;
static bool          s_no_net_boot   = false;

// ── Pobierz bin i zapisz do nieaktywnego slotu ────────────────
// sha256 liczony na streamie. Zwraca true z otwartym Update — slot przełącza dopiero
// ota_handle (Update.end) po zapisaniu znacznika pending.
static bool ota_download_flash(const char* url, const char* sha_expect) {
    WiFiClientSecure sec;
    WiFiClient       plain;
    HTTPClient       http;
    bool https = !strncmp(url, "https://", 8);
    // Handshake TLS domyślnie do 120 s = tyle co TWDT, a GET nie odświeża watchdoga.
    if (https) { sec.setInsecure(); sec.setHandshakeTimeout(OTA_HANDSHAKE_TIMEOUT_S); if (!http.begin(sec, url)) return false; }
    else       {                                                                    if (!http.begin(plain, url)) return false; }
    http.setConnectTimeout(OTA_CONNECT_TIMEOUT_MS);
    http.setTimeout(20000);

    esp_task_wdt_reset();
    int code = http.GET();
    if (code != 200) {
        LOGE("ota", "HTTP %d", code);
        http.end(); return false;
    }
    int len = http.getSize();
    if (len <= 0) { LOGE("ota", "no Content-Length"); http.end(); return false; }
    if (!Update.begin(len)) {
        LOGE("ota", "Update.begin: %s (bin %dB too big for slot?)", Update.errorString(), len);
        http.end(); return false;
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);

    WiFiClient* s = http.getStreamPtr();
    uint8_t buf[2048];
    size_t done = 0;
    unsigned long t_start = millis(), last_data = t_start, last_log = 0;
    while (done < (size_t)len) {
        if (millis() - t_start > OTA_DOWNLOAD_MAX_MS) { LOGW("ota", "download over %lus", OTA_DOWNLOAD_MAX_MS / 1000UL); break; }
        size_t av = s->available();
        if (av) {
            int r = s->readBytes(buf, av > sizeof(buf) ? sizeof(buf) : av);
            if (r <= 0) break;
            mbedtls_sha256_update(&sha, buf, r);
            if (Update.write(buf, r) != (size_t)r) {
                LOGE("ota", "write: %s", Update.errorString());
                Update.abort(); http.end(); return false;
            }
            done += r; last_data = millis();
            if (millis() - last_log > 3000) {
                LOGI("ota", "downloading %u/%d KB", done / 1024, len / 1024);
                last_log = millis();
            }
        } else {
            if (!s->connected()) break;
            if (millis() - last_data > 20000) { LOGW("ota", "stall 20s"); break; }
            delay(1);
        }
        // Pobranie 1.6 MB na slabym laczu moze przekroczyc timeout TWDT, a reset
        // w polowie zapisu do flasha jest gorszy niz problem, ktory watchdog leczy.
        esp_task_wdt_reset();
        yield();
    }
    http.end();

    if (done != (size_t)len) {
        LOGE("ota", "incomplete download %u/%d", done, len);
        Update.abort(); return false;
    }
    uint8_t h[32]; char h_hex[65];
    mbedtls_sha256_finish(&sha, h);
    mbedtls_sha256_free(&sha);
    bytes_to_hex(h, 32, h_hex);
    if (strcasecmp(h_hex, sha_expect) != 0) {
        LOGE("ota", "sha256 mismatch (got %.16s want %.16s) — rejected", h_hex, sha_expect);
        Update.abort(); return false;
    }
    return true;
}

// Znacznik pending zapisany i odczytany PRZED przełączeniem slotu: bez niego nowy obraz
// nie miałby okna potwierdzenia ani rollbacku.
static bool ota_mark_pending(const char* version) {
    Preferences p;
    if (!p.begin(NVS_NS_OTA, false)) return false;
    p.remove("pboots"); p.remove("rbfail");
#if OTA_FAULT_INJECT == 1
    p.end();
    return false;
#else
    size_t w = p.putString("pending", version);
    String back = p.getString("pending", "");
    p.end();
    return w == strlen(version) && back == version;
#endif
}

static void ota_clear_flags(bool all) {
    Preferences p; p.begin(NVS_NS_OTA, false);
    p.remove("pending"); p.remove("pboots");
    if (all) p.remove("rbfail");
    p.end();
}

// Flagi znikają dopiero po udanym rollBack(). Porażka: licznik rbfail w NVS, bez restartu
// (ten sam obraz zostaje i dalej przyjmuje OTA); kolejna próba przy następnym boocie,
// po OTA_ROLLBACK_TRIES porzucamy pending.
static void ota_rollback(const char* why) {
    bool ok = Update.canRollBack();
#if OTA_FAULT_INJECT == 2
    ok = false;
#else
    if (ok) ok = Update.rollBack();
#endif
    if (ok) {
        ota_clear_flags(true);
        LOGW("ota", "ROLLBACK (%s) — restarting into previous slot", why);
        node_log_push("ota", why, false);
        delay(200);
        ESP.restart();
    }
    Preferences p; p.begin(NVS_NS_OTA, false);
    uint8_t f = p.getUChar("rbfail", 0) + 1;
    p.putUChar("rbfail", f);
    if (f >= OTA_ROLLBACK_TRIES) { p.remove("pending"); p.remove("pboots"); }
    p.end();
    LOGE("ota", "rollback FAILED (%s), try %u/%u — staying on %s", why, f, OTA_ROLLBACK_TRIES, FW_VERSION);
    node_log_push("ota", "rollback FAILED — staying", false);
}

// Pierwszeństwo OTA: wór kończy bieżący job i nie bierze następnych, potem czekamy na stertę.
static bool ota_reserve() {
    if (!net_worker_hold(OTA_WORKER_WAIT_MS)) {
        LOGW("ota", "net worker busy > %lus — retry later", OTA_WORKER_WAIT_MS / 1000UL);
        return false;
    }
    uint32_t t0 = millis(), fr = ESP.getFreeHeap(), blk = ESP.getMaxAllocHeap();
    while ((fr < OTA_MIN_FREE || blk < OTA_MIN_BLK) && millis() - t0 < OTA_HEAP_WAIT_MS) {
        esp_task_wdt_reset();
        delay(100);
        fr = ESP.getFreeHeap(); blk = ESP.getMaxAllocHeap();
    }
    if (fr < OTA_MIN_FREE || blk < OTA_MIN_BLK)
        LOGW("ota", "low heap %uk blk %uk — trying anyway", fr / 1024, blk / 1024);
    return true;
}

// ── Handler WS "ota" ──────────────────────────────────────────
// Autentyczność komendy = zaszyfrowana ramka (tag GCM). Integralność binarki = sha256 na streamie.
void ota_handle(JsonDocument& doc) {
    if (!ws_enc_active()) { LOGW("ota", "cmd outside encryption — rejected"); return; }
    const char* version = doc["version"] | "";
    JsonObject  t       = doc["targets"][OTA_CHIP];
    if (t.isNull()) { LOGD("ota", "no target for %s — ignored", OTA_CHIP); return; }
    const char* url     = t["url"]    | "";
    const char* sha     = t["sha256"] | "";
    if (!*version || !*url || strlen(sha) != 64) {
        LOGW("ota", "incomplete message — rejected");
        node_log_push("ota", "incomplete msg — rejected", false); return;
    }
    if (!strcmp(version, FW_VERSION)) { LOGD("ota", "already on %s — ignored", version); return; }

    LOGI("ota", "%s -> %s", FW_VERSION, version);
    if (!ota_reserve()) { node_log_push("ota", "worker busy — not started", false); return; }
    node_log_push("ota", version, true);   // start pobierania
    if (!ota_download_flash(url, sha)) {
        net_worker_release();
        LOGE("ota", "failed — staying on %s", FW_VERSION);
        node_log_push("ota", "download/flash FAILED (partition? http?)", false); return; }
    // Zasada nr 1: pełne NVS nie może blokować aktualizacji. Najpierw zwalniamy klucze OTA
    // i ponawiamy raz; dalej bez zapisu = przełączenie jak w 1.16, bez siatki rollbacku.
    bool net = ota_mark_pending(version);
    if (!net) { ota_clear_flags(true); net = ota_mark_pending(version); }
    if (!net) {
        LOGW("ota", "NVS pending write failed — updating WITHOUT rollback net");
        node_log_push("ota", "ota_no_rollback_net", false);
        s_rtc_no_net = OTA_NO_NET_MAGIC;
    }
    if (!Update.end(true)) {
        s_rtc_no_net = 0;
        if (net) ota_clear_flags(false);
        net_worker_release();
        LOGE("ota", "Update.end: %s — staying on %s", Update.errorString(), FW_VERSION);
        node_log_push("ota", "Update.end FAILED", false); return; }

    LOGI("ota", "ok — restarting into %s", version);
    delay(500);
    ESP.restart();
}

// ── Potwierdzenie po boocie / rollback ────────────────────────
void ota_init() {
    if (s_rtc_no_net == OTA_NO_NET_MAGIC) {
        s_no_net_boot = true;
        LOGW("ota", "%s installed without rollback net (NVS)", FW_VERSION);
        node_log_push("ota", "ota_no_rollback_net", false);
    }
    s_rtc_no_net = 0;
    Preferences p; p.begin(NVS_NS_OTA, true);
    String pend = p.getString("pending", "");
    uint8_t rbf = p.getUChar("rbfail", 0);
    p.end();
    if (rbf) LOGW("ota", "earlier rollback failed x%u", rbf);
    if (!pend.length()) return;
    if (pend == FW_VERSION) {
        // KNOWN-ISSUES #8: nowy FW ginący na starcie (crash softowy albo brownout przy
        // inicjalizacji radia) resetuje millis() → 5-min timer w ota_tick NIGDY nie zapada.
        // Licznik bootów w NVS przeżywa resety: po OTA_CONFIRM_BOOTS_MAX nieudanych bootach
        // cofamy slot JUŻ TUTAJ — w tanim prądowo oknie, zanim radio zdąży ubić zasilanie.
        // Awaria softowa → rollback naprawia na pewno; elektryczna → nie szkodzi.
        Preferences w; w.begin(NVS_NS_OTA, false);
        uint8_t boots = w.getUChar("pboots", 0) + 1;
        if (boots >= OTA_CONFIRM_BOOTS_MAX) {
            w.end();
            LOGW("ota", "boot #%u of %s without confirm — ROLLBACK before radio init", boots, FW_VERSION);
            ota_rollback("rollback: boot-loop on new fw");
            return;
        }
        w.putUChar("pboots", boots); w.end();
        s_confirm_armed = true;
        s_boot_ms = millis();
        LOGI("ota", "boot %u/%u of %s — awaiting WS (%lus to rollback)",
             boots, OTA_CONFIRM_BOOTS_MAX, FW_VERSION, OTA_CONFIRM_TIMEOUT_MS / 1000UL);
    } else {
        // wersja inna niż pending → wcześniejszy rollback / stary slot; wyczyść flagi
        ota_clear_flags(false);
        LOGW("ota", "boot %s with pending=%s — flag cleared (rollback?)", FW_VERSION, pend.c_str());
    }
}

void ota_tick() {
    if (!s_confirm_armed) return;
#if OTA_FAULT_INJECT == 4
    if (millis() - s_boot_ms > 20000UL) { LOGW("ota", "FAULT_INJECT: restart before confirm"); delay(100); ESP.restart(); }
#endif
#if OTA_FAULT_INJECT < 2
    if (ws_client_connected()) {
        s_confirm_armed = false;
        ota_clear_flags(true);
        LOGI("ota", "%s confirmed (WS online)", FW_VERSION);
        return;
    }
#endif
    if (millis() - s_boot_ms > OTA_CONFIRM_TIMEOUT_MS) {
        s_confirm_armed = false;
        LOGW("ota", "no WS after update — ROLLBACK to previous slot");
        ota_rollback("rollback: no WS after update");
    }
}

const char* ota_boot_note() { return s_no_net_boot ? "no_rollback_net" : nullptr; }
