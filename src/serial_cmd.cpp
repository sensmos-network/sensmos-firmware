#include "serial_cmd.h"
#include "data_sender.h"
#include "identity.h"
#include "ble_config.h"
#include "message_router.h"
#include "wifi_manager.h"
#include "http_server.h"
#include "lora_scan.h"
#include "usb_provision.h"
#include "gnss.h"
#include <ArduinoJson.h>
#include <Preferences.h>
#include <soc/soc_caps.h>

// Natywne USB-Serial-JTAG (C3, S3) jako drugi port komend, gdy Serial = UART0 (build bez CDC on boot). Plytki typu
// ESP32-C3 SuperMini nie maja ukladu USB-UART: bez tego /my/add/ widzi tylko baner ROM, a komendy nie dochodza.
// Plytki z CP2102/CH340 na UART0 dzialaja jak dotad (UART0 dalej czytany).
#if SOC_USB_SERIAL_JTAG_SUPPORTED && ARDUINO_USB_MODE && !ARDUINO_USB_CDC_ON_BOOT
#include <HWCDC.h>
// Rdzen 3.3.5 tworzy HWCDCSerial tylko przy CDC on boot = 1; tu (CDC on boot = 0) wlasna instancja tej samej klasy.
static HWCDC s_usbjtag;
#define SC_USB_JTAG 1
static String s_usb_buffer = "";
#else
#define SC_USB_JTAG 0
#endif

static String serial_buffer = "";
static Stream* s_port = &Serial;
Print& serial_out() { return *s_port; }

// ── Wyślij odpowiedź przez Serial (odpowiednik BLE notify) ────
static void serial_respond(const char* status, const char* cmd,
                           const char* msg = nullptr) {
    char resp[256];
    if (msg) {
        snprintf(resp, sizeof(resp),
            "{\"status\":\"%s\",\"cmd\":\"%s\",\"msg\":\"%s\"}",
            status, cmd, msg);
    } else {
        snprintf(resp, sizeof(resp),
            "{\"status\":\"%s\",\"cmd\":\"%s\"}", status, cmd);
    }
    serial_out().printf("[serial] %s\n", resp);
}

// ── Handlery komend (każdy dostaje doc + nazwę cmd) ──────────
static void cmd_set_wifi(JsonDocument& doc, const char* cmd) {
    const char* ssid = doc["ssid"];
    const char* pass = doc["password"];
    if (!ssid || strlen(ssid) == 0) {
        serial_respond("error", cmd, "no_ssid"); return;
    }
    wifi_save_config(ssid, pass ? pass : "");
    if (wifi_connect(ssid, pass ? pass : "")) {
        char resp[128];
        snprintf(resp, sizeof(resp),
            "{\"status\":\"ok\",\"cmd\":\"set_wifi\",\"ip\":\"%s\"}",
            g_local_ip);
        serial_out().printf("[serial] %s\n", resp);
    } else {
        serial_respond("error", cmd, "wifi_failed");
    }
}

static void cmd_set_backend(JsonDocument& doc, const char* cmd) {
    const char* url = doc["url"];
    if (!url || strlen(url) < 7) {
        serial_respond("error", cmd, "invalid_url"); return;
    }
    strncpy(g_backend_url, url, sizeof(g_backend_url) - 1);
    Preferences prefs;
    prefs.begin("sensmos", false);
    prefs.putString("backend_url", url);
    prefs.end();
    serial_out().printf("[serial] backend: %s\n", g_backend_url);
    serial_respond("ok", cmd);
}

static void cmd_set_pin(JsonDocument& doc, const char* cmd) {
    const char* pin = doc["pin"];
    if (!pin || strlen(pin) < 4 || strlen(pin) > 15) {
        serial_respond("error", cmd, "pin_invalid_length"); return;
    }
    if (strcmp(pin, "123456") == 0 || strcmp(pin, "000000") == 0) {
        serial_respond("error", cmd, "pin_too_simple"); return;
    }
    { Preferences p; p.begin("sensmos", false);
      p.putString("ble_pin", pin); p.end(); }
    serial_respond("ok", cmd);
}

static void cmd_unregister(JsonDocument& doc, const char* cmd) {
    const char* owner = doc["owner"];
    if (!owner || strcmp(owner, g_owner_address) != 0) {
        serial_respond("error", cmd, "owner_mismatch"); return;
    }
    memset(g_owner_address, 0, sizeof(g_owner_address));
    Preferences prefs;
    prefs.begin("sensmos", false);
    prefs.remove("owner_addr");
    prefs.end();
    serial_respond("ok", cmd);
    serial_out().println("[serial] node unregistered");
}

static void cmd_get_info(JsonDocument& doc, const char* cmd) {
    char pubkey_hex[131];
    identity_get_pubkey_hex(pubkey_hex, sizeof(pubkey_hex));
    char resp[600];
    snprintf(resp, sizeof(resp),
        "{\"status\":\"ok\",\"cmd\":\"get_info\","
        "\"device_id\":\"%s\","
        "\"eth_address\":\"%s\","
        "\"owner_address\":\"%s\","
        "\"ip\":\"%s\","
        "\"backend\":\"%s\","
        "\"pubkey\":\"%.32s...\","
        "\"registered\":%s,"
        "\"txp\":%.2f,"
        "\"firmware\":\"" FW_VERSION "\"}",
        g_device_id, g_eth_address, g_owner_address,
        g_local_ip,
        g_backend_url, pubkey_hex,
        strlen(g_owner_address) > 0 ? "true" : "false",
        wifi_txp_current());
    serial_out().printf("[serial] %s\n", resp);
}

// {"cmd":"set_txpower","dbm":8.5}: 19.5/19/18.5/17/15/13/11/8.5/7/5/2/-1; 0 = domyślna po restarcie.
static void cmd_set_txpower(JsonDocument& doc, const char* cmd) {
    if (!doc["dbm"].is<float>() && !doc["dbm"].is<int>()) { serial_respond("error", cmd, "no_dbm"); return; }
    float dbm = doc["dbm"].as<float>();
    if (!wifi_txp_set(dbm)) { serial_respond("error", cmd, "dbm_not_supported"); return; }
    serial_out().printf("[serial] {\"status\":\"ok\",\"cmd\":\"%s\",\"txp\":%.2f}\n", cmd, dbm > 0 ? dbm : 0.0f);
}

static void cmd_get_token(JsonDocument& doc, const char* cmd) {
    char resp[128];
    snprintf(resp, sizeof(resp),
        "{\"status\":\"ok\",\"cmd\":\"get_token\",\"token\":\"%s\"}",
        g_api_token);
    serial_out().printf("[serial] %s\n", resp);
}

static void cmd_done(JsonDocument& doc, const char* cmd) {
    serial_respond("ok", cmd);
    serial_out().println("[serial] session ended - restarting in 1s");
    delay(1000);
    ESP.restart();
}

static void cmd_factory_reset(JsonDocument& doc, const char* cmd) {
    serial_out().println("[serial] FACTORY RESET...");
    Preferences prefs;
    prefs.begin("sensmos",      false); prefs.clear(); prefs.end();
    prefs.begin("sensmos_wifi", false); prefs.clear(); prefs.end();
    prefs.begin("sensmos_api",  false); prefs.clear(); prefs.end();
    serial_out().println("[serial] NVS cleared. restarting in 3s");
    delay(3000);
    ESP.restart();
}

static void cmd_help(JsonDocument& doc, const char* cmd) {
    serial_out().println("\n[serial] JSON commands (same as BLE):");
    serial_out().println("  {\"cmd\":\"set_wifi\",\"ssid\":\"...\",\"password\":\"...\"}");
    serial_out().println("  {\"cmd\":\"set_backend\",\"url\":\"http://IP:3000/v1\"}");
    serial_out().println("  {\"cmd\":\"set_pin\",\"pin\":\"YourPin\"}");
    serial_out().println("  {\"cmd\":\"unregister\",\"owner\":\"0x...\"}");
    serial_out().println("  {\"cmd\":\"get_info\"}");
    serial_out().println("  {\"cmd\":\"get_token\"}");
    serial_out().println("  {\"cmd\":\"set_txpower\",\"dbm\":8.5}  <- WiFi TX power (0 = default)");
    serial_out().println("  {\"cmd\":\"usb_register\"|\"usb_round\"|\"usb_sign\"}  <- USB onboarding");
    serial_out().println("  {\"cmd\":\"factory_reset\"}  <- serial only");
    serial_out().println("  {\"cmd\":\"help\"}            <- serial only\n");
}

static void cmd_get_message_config(JsonDocument& doc, const char* cmd) {
    String cfg = message_router_get_config_json();
    serial_out().printf("[serial] {\"status\":\"ok\",\"cmd\":\"%s\",%s}\n",
        cmd, cfg.c_str());
}

// {"cmd":"gnss"} = stan; {"cmd":"gnss","on":true,"rx":16,"baud":9600} = ustawienie (USB = fizyczny dostęp, jak set_wifi).
static void cmd_gnss(JsonDocument& doc, const char* cmd) {
    if (doc["on"].is<bool>() || doc["rx"].is<int>() || doc["baud"].is<int>()) {
        String js; serializeJson(doc, js);
        const char* err = gnss_set_config_json(js.c_str());
        if (err) { serial_respond("error", cmd, err); return; }
    }
    char st[320]; gnss_status_json(st, sizeof(st));
    serial_out().printf("[serial] {\"status\":\"ok\",\"cmd\":\"%s\",\"gnss\":%s}\n", cmd, st);
}

#if LORA_ENABLED
// Skany trwają od kilkunastu sekund (nasłuch) do kilku minut (łowca sync worda), więc
// komenda tylko zleca robotę taskowi radia. Wyniki lecą logiem [lora], nie odpowiedzią.
static void cmd_lora(JsonDocument& doc, const char* cmd) {
    const char* what = doc["do"] | "status";
    bool ok = false;

    if      (!strcmp(what, "status")) { lora_status(); ok = true; }
    else if (!strcmp(what, "bg"))     { lora_bg_set(doc["on"] | true); ok = true; }
    else if (!strcmp(what, "sweep"))
        ok = lora_sweep(doc["from"] | 863.0f, doc["to"] | 870.0f, doc["step"] | 0.2f);
    else if (!strcmp(what, "camp"))
        ok = lora_camp(doc["freq"] | 869.525f, doc["sec"] | 60);
    else if (!strcmp(what, "listen"))
        ok = lora_listen(doc["freq"] | 868.1f, doc["bw"] | 125.0f, doc["sf"] | 7,
                         doc["cr"] | 5, doc["sync"] | 0x34, doc["sec"] | 30);
    else if (!strcmp(what, "cad"))
        ok = lora_cad(doc["freq"] | 869.525f, doc["bw"] | 62.5f, doc["sf"] | 8, doc["sec"] | 30);
    else if (!strcmp(what, "hunt"))
        ok = lora_hunt(doc["freq"] | 869.525f, doc["bw"] | 62.5f, doc["sf"] | 8,
                       doc["cr"] | 8, doc["dwell"] | 900);
    else { serial_respond("error", cmd, "unknown_do"); return; }

    if (ok) serial_respond("ok", cmd);
    else    serial_respond("error", cmd, lora_available() ? "busy" : "no_radio");
}
#endif

// ── Tablica dispatchu ─────────────────────────────────────────
typedef void (*cmd_handler_t)(JsonDocument&, const char*);
struct CmdEntry { const char* cmd; cmd_handler_t fn; };

static const CmdEntry CMD_TABLE[] = {
    { "set_wifi",        cmd_set_wifi },
    { "set_backend",     cmd_set_backend },
    { "set_pin",         cmd_set_pin },
    { "unregister",      cmd_unregister },
    { "get_info",        cmd_get_info },
    { "get_token",       cmd_get_token },
    { "set_txpower",     cmd_set_txpower },
    { "done",            cmd_done },
    { "factory_reset",   cmd_factory_reset },
    { "help",            cmd_help },
    { "get_webhook",     cmd_get_message_config },
    { "get_message_config", cmd_get_message_config },
    { "usb_register",    usb_cmd_register },   // dodawanie przez USB (sensmos.com/my/add/)
    { "usb_round",       usb_cmd_round },
    { "usb_sign",        usb_cmd_sign },
    { "gnss",            cmd_gnss },           // GPS na płytce (poziom lokalizacji ×1,1)
#if LORA_ENABLED
    { "lora",            cmd_lora },
#endif
};

// ── Główna funkcja — przetwarza JSON identyczny z BLE ────────
static void process_json(String json) {
    JsonDocument doc;
    if (deserializeJson(doc, json)) {
        serial_out().println("[serial] JSON parse error");
        return;
    }

    const char* cmd = doc["cmd"];
    if (!cmd) { serial_out().println("[serial] missing 'cmd' field"); return; }

    for (const CmdEntry& e : CMD_TABLE) {
        if (strcmp(cmd, e.cmd) == 0) { e.fn(doc, cmd); return; }
    }
    serial_respond("error", cmd, "unknown_cmd");
}

void serial_cmd_init() {
    static const char* banner = "[serial] ready. type {\"cmd\":\"help\"} for commands.";
#if SC_USB_JTAG
    // Bez hosta zapis HWCDC nie blokuje (dane ida tylko do bufora); z hostem czeka najwyzej tx_timeout na wolne miejsce.
    // Bufor 2 KB miesci najdluzsza odpowiedz (usb_register z podpisem), krotki timeout chroni petle glowna.
    s_usbjtag.setTxBufferSize(2048);
    s_usbjtag.setTxTimeoutMs(20);
    s_usbjtag.begin();
    s_usbjtag.println(banner);
#endif
    Serial.println(banner);
}

// Linia JSON z jednego portu; komenda odpowiada na port, z ktorego przyszla.
static void serial_feed(Stream& port, String& buf) {
    while (port.available()) {
        char c = port.read();
        if (c == '\n' || c == '\r') {
            if (buf.length() > 0) {
                s_port = &port;
                process_json(buf);
                buf = "";
            }
        } else {
            buf += c;
            if (buf.length() > 512) buf = "";
        }
    }
}

void serial_cmd_tick() {
    serial_feed(Serial, serial_buffer);
#if SC_USB_JTAG
    serial_feed(s_usbjtag, s_usb_buffer);
#endif
}