# Changelog — SENSMOS Firmware (ESP32)

Firmware ships via **OTA** (app-only bins served by the backend) and the **web flasher**
(`firmware/sensmos-*.bin` on the `main` branch) — **not** via GitHub Releases.
This file is the version history reconstructed from commits. Current version:
`FW_VERSION` in `src/data_sender.h`.

## 1.18 — 2026-12-12 (w testach)

- **Sondy na żądanie wielu rodzajów** (`checknow.cpp`). Komenda `check` obsługuje opcjonalne `kind`: `tcp` (host, port 80/443/8080/8443/853), `icmp` (host, 1–10 pakietów: rtt, jitter, strata), `dns` (rozwiązanie nazwy resolverem łącza) i `trace` (hopy z TTL, `[[ttl,"ip",ms],…]`, cisza jako `null`). Brak `kind` = HTTP jak dotąd, więc landing upfromwhere i starsze BE działają bez zmian; HTTP akceptuje `method:"HEAD"`. Odpowiedzi korzystają ze wspólnego `g_tx_scratch` (zero dodatkowego statycznego RAM).
- **Bariera SSRF, ścisły parser IPv4 i pinning adresu** (`net_worker.cpp`, `checknet.cpp`, `traceroute.cpp`, `checknow.cpp`). Wspólny ścisły parser IPv4 (bez wiodących zer, notacji ósemkowej/szesnastkowej i skróconych adresów) z pełnym zestawem zakresów specjalnych zgodnym z BE (`probe_logic.js`). Nazwa celu rozwiązywana raz, weryfikowana i przypinana do executorów TCP, ICMP, trace i HTTP(S) bez ponownego DNS (HTTP/HTTPS zachowuje `Host` i TLS SNI oraz wyłącza automatyczne przekierowania). Sondy `dns` nie ujawniają prywatnych/specjalnych adresów z lokalnego resolvera (`blocked:true`).
- **Jawne stany odmowy i poprawny wynik trace** (`checknow.cpp`, `net_worker.cpp`). Zajęty slot, pełna kolejka workera, powtórne odroczenie heapowe oraz cel odrzucony zwracają natychmiast `checknow_result` z `id` i flagą `busy` / `deferred` / `blocked` zamiast milczenia lub zwykłego `ok:false`. `trace` z samymi pustymi TTL zwraca `ok:false`.
- **Nagłówek `Location` przy odpowiedzi HTTP 3xx** (`checknet.cpp`, `checknow.cpp`, `net_worker.h`, `net_worker.cpp`). Przy wyłączonych auto-przekierowaniach (`no_redir`) checknet, check-now i monitory zbierają `Location` dla odpowiedzi 300–399. Filtr przepuszcza ASCII `0x21..0x7E` z wyłączeniem `"` i `\`. Przy obcięciu adresu wymaga domkniętej części authority. Checknet wysyła niepustą wartość w `x.location` ramki `measure`, a check-now w polu `location` ramki `checknow_result`. Dla 3xx `measure` zawiera również `rtt` i `x.ttfb_ms`, także gdy oczekiwano statusu 200. Transport przez unię z `NetResult::payload` (+0 B w kolejce `s_resQ` i w `CnResult`) oraz współdzieloną pulę 256 B i odchudzone metadane jobów w `checknet.cpp` (spadek statycznego DRAM względem bazy 1.17).
- **Resolver IPv4 (`AF_INET`) i obsługa błędów DNS** (`net_worker.cpp`, `checknet.cpp`, `traceroute.cpp`). Rozwiązywanie celów sond (w tym sondy `dns` oraz wariantów `trace` po nazwie) wymusza rekord A (`AF_INET`) i sprawdza rodzinę `IPv4` przed dostępem do oktetów, eliminując błędne traktowanie odpowiedzi AAAA/IPv6. Błędy resolvera nie są mylone z sukcesem ani z blokadą `blocked`, a surowa sonda `dns` w `checknet` nie zgłasza fałszywego sukcesu.
- **Filtr nazwy PTR przed raportem checknet** (`rdns.cpp`). Nazwa z odpowiedzi PTR przechodzi tylko z bezpiecznym alfabetem nazwy hosta (A-Z a-z 0-9 `-` `_` i `.`); inny znak, zła długość etykiety albo pętla kompresji = pusta nazwa (bez wstrzykiwania tekstu do raportu).
- **Wi-Fi na ESP32-C3 SuperMini** (`wifi_manager.cpp`, `serial_cmd.cpp`). Część płytek C3 SuperMini ma wadliwą antenę: skan widzi AP, ale router nie dostaje żadnej ramki. Tylko na ESP32-C3: po 2 nieudanych próbach na domyślnej mocy trzecia idzie na 8,5 dBm, a po sukcesie moc zostaje zapisana w NVS (`sensmos_wifi/wifi_txp`) i stosowana przy każdym starcie. Złe hasło (powód 15/202) nie obniża mocy. Inne płytki bez zmian. Nowa komenda serial `{"cmd":"set_txpower","dbm":8.5}` (wszystkie cele; `0` = domyślna po restarcie), `get_info` zwraca pole `txp` (dBm). Zgłoszenie testera z FW 1.16.

## 1.17 — 2026-12-03 (w testach)

Wydanie tylko z poprawkami ścieżki OTA i pamięci; bez nowych funkcji.

- **Znacznik `pending` przed przełączeniem slotu** (`ota.cpp`). Wcześniej `Update.end(true)` przełączało slot, a dopiero potem zapisywano `pending` bez sprawdzenia. Teraz zapis jest odczytywany kontrolnie przed `Update.end`, a błąd `Update.end` usuwa `pending`. Gdy NVS nie przyjmie zapisu, kod usuwa klucze OTA i ponawia raz. Jeśli dalej się nie da, aktualizacja idzie jak w 1.16, bez siatki rollbacku: pełne NVS nie blokuje OTA. Nowy obraz zgłasza to w `identify` jako `ota_note: "no_rollback_net"` i w logu noda.
- **Rollback sprawdzany** (`ota.cpp`). Flagi `pending/pboots` znikają dopiero po udanym `rollBack()`. Porażka zwiększa licznik `rbfail` w NVS i trafia do logu noda, bez restartu. Kolejna próba przy następnym boocie, po 3 porażkach nod zostaje na bieżącym obrazie (dalej przyjmuje OTA).
- **OTA ma pierwszeństwo przed worem** (`net_worker.cpp`). Przed pobraniem OTA czeka do 30 s na koniec bieżącego joba i wstrzymuje kolejne, potem do 10 s na stertę pod TLS. Bez końca joba OTA nie startuje (BE ponawia). Przy niedoborze sterty próbuje mimo to.
- **Limity czasu OTA**: handshake TLS 15 s (było 120 s, tyle co watchdog), connect 10 s, łączny limit pobierania 10 min.
- **Raport checknet bez zapisu poza buforem** (`checknet.cpp`). Obcięte dopisanie zawijało rozmiar w `size_t` i kolejne pisały poza `g_tx_scratch`.
- **Kolejność klienta TLS i `HTTPClient`** (sondy HTTP, fetch, webhook). `~HTTPClient` wołał `stop()` na zniszczonym kliencie TLS po nieudanym połączeniu.

## 1.16 — 2026-11-29 (w testach)

- **Komendy portu szeregowego także z natywnego USB** (`serial_cmd.cpp`). Na ESP32-C3 i ESP32-S3 build ma `Serial` = UART0 (bez CDC on boot), więc płytki bez układu USB-UART (np. ESP32-C3 SuperMini, XIAO ESP32-S3) pokazywały przez USB tylko baner ROM, a `sensmos.com/my/add/` kończyło się „The node did not answer”. Teraz komendy są czytane z UART0 i z USB-Serial-JTAG (`HWCDCSerial`), odpowiedź idzie na port, z którego przyszła komenda, a baner `[serial] ready` na oba. Płytki z CP2102/CH340 na UART0 bez zmian; bez podłączonego hosta zapis na USB nie blokuje.

## 1.15 — 2026-11-22

- **GPS na płytce** (`gnss.cpp`). Opcjonalny moduł NMEA (NEO-6M/M8N, ATGM336H…) na UART1, domyślnie wyłączony. Włączenie: port szeregowy `{"cmd":"gnss","on":true,"rx":16,"baud":9600}` albo `POST /node/gnss` za PIN-em (`GET /node/gnss` = stan). Po ~1 min stabilnego fixu (≥5 satelitów, HDOP ≤3, w promieniu 200 m) nod wysyła po WS `{"type":"gnss","lat","lon","sats","hdop","stable_s"}` z pozycją przyciętą do 0,01° (~1 km), potem co 30 min. Fix niczego nie przesuwa: serwer tylko porównuje go z pozycją z ustawienia i podnosi poziom pewności lokalizacji (×1,1, z sąsiadem LoRa innego właściciela ×1,5). UART2 zostaje dla Modbus.
- **Modbus na ESP32-C3: jawnie nieobsługiwany** (`modbus_rtu.cpp`). C3 ma tylko UART0 i UART1 (UART1 = GPS), a Modbus potrzebuje UART2, więc od 1.13 na C3 dawał tylko ciche timeouty. Teraz `POST /node/modbus` z `on`/`bridge` zwraca 400 `{"error":"modbus_unsupported_chip"}`, `GET /node/modbus` ma `"supported":false`, a zapisany włączony config na C3 nie startuje odpytywania ani mostu TCP:502 (jeden LOGW przy starcie). Pozostałe płytki bez zmian.

## 1.14 — 2026-11-14

Zawiera całe 1.13 (Modbus RTU, odczyt Deye/Sunsynk, wciąż niezweryfikowany na prawdziwym falowniku).

- **Dodawanie noda z komputera przez USB** (`usb_provision.cpp`). Trzy nowe komendy portu szeregowego dla strony `sensmos.com/my/add/` (Web Serial w Chrome/Edge): `usb_register` (właściciel + WiFi, podpis kluczem noda w tym samym kształcie co BLE `register`), `usb_round` (rundy timing jak `trust_round`) i `usb_sign` (atest `{"v":3,"via":"usb",…}` z pozycją z przeglądarki; pole `via` nie pozwala przenieść podpisu do ceremonii BLE). Zmiana właściciela już przypisanego noda wymaga PIN-u noda. Serwer (`POST /v1/attest/usb`) sprawdza dodatkowo, że przeglądarka i nod wychodzą z tego samego IP, i trzyma noda w kwarantannie do 7 dni zgodnej lokalizacji. Ścieżki OTA, WiFi i BLE bez zmian; bufory na heapie tylko na czas komendy.

## 1.13 — 2026-11-08 (beta na kanale tester, bez fal; zastąpiona przez 1.14)

- **Uniwersalny Modbus RTU (RS485)** (`modbus_rtu.cpp`): (1) most Modbus TCP → RTU na porcie 502 — Home Assistant (wbudowana integracja Modbus), Node-RED, SCADA rozmawiają przez nod z dowolnym urządzeniem RS485 (falownik, licznik, pompa ciepła, rekuperator); FC1–4 zawsze, zapis FC5/6/15/16 tylko po włączeniu `write`; (2) własna lista do 16 rejestrów (FC03/FC04; u16/s16/u32/s32/f32; kolejność słów; skala; jednostka) odpytywana co 10 s jako encje `own.mb_<nazwa>` albo natywne `pub.*`. Presety do jednego kliknięcia (`modbus_maps.h`): Deye/Sunsynk 1-faz., 3-faz. LV, licznik Eastron SDM120. Prędkość 1200–115200, parzystość N/E/O. Domyślnie wyłączone; config z apki w LAN: `GET/POST /node/modbus` za PIN-em.

## 1.12 — 2026-11-04
- **Node logs fit the encrypted frame** (`ws_client.cpp`). The 1.11 reply with all 48 ring lines
  (~5 KB) exceeded the 3 KB seal buffer, so the node sealed nothing and the backend timed out.
  The reply now takes the newest lines that fit (`skipped` = how many older ones were left out).

## 1.11 — 2026-11-03
- **Node logs on request** (`log.cpp`, `ws_client.cpp`). Every E/W/I log line also lands in a
  static RAM ring (48 × 96 B). The backend sends `{type:"logs"}` on the encrypted channel and
  the node answers with one frame: uptime, heap (free / largest block / min since boot),
  reset reason, lines dropped, and the last lines as `"<uptime_s> <lvl> [tag] text"`.
  Used by the tester programme ("send node logs") and by the "node went silent" diagnosis —
  no serial cable needed. `LOGx` macros now go through `log_emit()`; serial output is unchanged.

## 0.89 — 2026-08-22
- **WebSocket watchdog** (`ws_client.cpp`). A node could end up with WiFi alive but the
  WS client wedged — connected to nothing, retrying nothing — and stay silent for hours
  (seen in the field: 1 node of 263 after a server-side nginx restart). The watchdog
  probes the WS endpoint with a bare TCP connect (via the net worker, non-blocking)
  as soon as WS drops: every 20 s for the first 5 minutes, then every 60 s.
  - TCP passes while WS has been dead ≥ 5 min → the node itself is wedged → restart
    (the 5-min grace keeps fleet-wide backend deploys, which cut WS for 10-30 s,
    from triggering mass restarts).
  - TCP and WS both dead for 2 h straight → one prophylactic restart (fresh network
    stack for when the link returns).
- **Outage evidence** (`ws_outage`). The watchdog keeps an episode record with
  **absolute timestamps**: when WS dropped and when the first TCP probe failed (the
  clock is trustworthy at that moment — synced by the very session that just died).
  The record survives watchdog restarts and even power loss (NVS), and is reported
  to the backend after reconnect. Failed probes mark the window in which the
  household's internet was actually down — groundwork for an ISP-outage history
  that can back a complaint to the provider.
- **`POST /node/reboot`** (PIN-protected, local HTTP). Plain remote restart over LAN —
  until now the only remote path was the BLE-mode detour, and the WS `reboot` command
  needs a live WS, which is exactly what's missing when you need it.
- **LoRa build identifies itself as `esp32s3-lora`** in firmware integrity checks
  (`fw_digest.h`). The check used to fail on the chip-string comparison before ever
  reaching the hash — every LoRa node showed a false `version_mismatch`.

## 0.80 — 2026-07-28
- **Hardware task watchdog** on the main loop (120 s, `esp_task_wdt`). All software
  safeguards (BLE timeout, WiFi-down reboot, onboarding watchdog) live inside `loop()`
  and die with it — a hung node used to stay offline forever with nothing noticing.
  Now a hang turns into a hard reset within two minutes. OTA download loop feeds the
  watchdog explicitly (a 1.6 MB image on a slow link can legitimately take that long).

## 0.79 — 2026-07-28
- **Onboarding watchdog no longer wipes the node's identity.** On timeout it used to
  clear the whole NVS namespace — including the device keypair — so every failed
  onboarding minted a brand-new `device_id` (one user burned through 7 IDs in
  21 minutes). Now it clears only owner/WiFi config and reboots into BLE provisioning
  with the identity kept.
- BLE provisioning exits on its own after 5 min if a WiFi config exists (clean
  deinit + restart) — a node stuck in BLE after a transient WiFi failure now returns
  to normal operation instead of sitting in provisioning forever.

## 0.78 — 2026-07-27
- **All runtime logs in English** — full sweep of every log literal in the tree
  (286 strings audited), not a spot fix.

## 0.77 — 2026-07-27
- Monitor results report `reason=blocked` (distinguishes "target refused" from
  "target down"). WiFi password failure diagnostics. First batch of English logs.
  Web-flasher bins refreshed.

## 0.75 — 2026-07-27
- **mon-split**: NET telemetry moves to its own `mon[12]` entity buffer and its own
  WS frame (`mon_batch`), separated from the public entity stream. Groundwork for
  treating network telemetry independently of sellable/subscribable data.

## 0.74 — 2026-07-25
- **WiFi reconnect watchdog** (`wifi_maintain()` in `loop()`): reconnect every 20 s
  when WiFi drops, hard reboot after 4 min down, `setAutoReconnect(true)`. Fixes
  nodes dying overnight after a router reboot and never coming back.

## 0.73 — 2026-07-24
- **Loop-context TLS eliminated**: `/remote/data`+`/subscribe` → WS fire-and-forget;
  `/wallet/*` and `/remote/available` removed (app/HA read the backend directly).
- `node_integration` → a job on the async worker every 60 s (one batched POST).
  Tunnel is **on-demand** with teardown (~27 KB RAM only for the session's lifetime).
  Streaming fetch with a hard cap.
- Monitor slots 24→16. ESP-IDF log shim through Serial (no more garbled UART).
  BT controller memory released before `wifi_init`.

## 0.65 — 2026-07-23
- **RemoteTerminal (FW side)**: `tunnel.cpp` — a dumb TCP pipe LAN↔backend
  (encrypted), on its own task (doesn't starve net_worker/monitors). Opt-in via NVS
  `remote_ok` (fleet default = zero footprint), **RFC1918 targets only**, idle 5 min /
  session 2 h, `remote` flag in identify.

## 0.64 — 2026-07-22
- WS `identify` confirms onboarding (disarms the factory-reset watchdog).

## 0.62–0.63 — 2026-07-21
- `monitor_status` (levels + age every 60 s, immediate reply after set/clear).
  Confirmation burst (~8 s while a state transition is in flight — detection ≈
  interval+16 s instead of N×interval). Minimum interval 30 s.

## 0.61 — 2026-07-20
- **WS encryption** (ECDH + HKDF + AES-GCM) as the **only** mechanism. K3/nonce/
  batch-sig/session_token all removed.

## 0.59–0.60 — 2026-07-19
- **gateway-ping** (the hop to your own router, `pub.link_*`). **UDP punch-trace**
  through the NAT hole (`traceroute_run_udp` + conntrack). `net_loss` fix (dead peers
  were poisoning loss by ~20%). SSRF exception for the gateway.

## 0.57–0.58 — 2026-07-14/15
- **checknow**: returns the target IP as seen by the node (GeoDNS/CDN — proof the
  probe is real; lwIP cache lookup after a successful HTTP). **DNS** and **TCP
  connect** phases measured separately.

## 0.56 — 2026-07-14
- **checknow**: one-shot HTTP probe from a signed backend command (third net_worker
  client). WiFi **fuzzy match** (space/case-insensitive via BSSID), hidden-SSID retry
  without the trailing space + config fix-up on success. **esp32s3-n16r8** OTA target
  (octal PSRAM) from 0.56 on.

## 0.51–0.55 — 2026-07-11/12  (the WiFi saga)
- 0.55: SSID robustness — trim on save + connect to the AP actually seen in the scan
  (exact bytes + BSSID); ends the "GladiLANtor " hidden-trailing-space saga.
- 0.54: diagnostic scan moved BEFORE connect (post-fail scan falsely returned 0 →
  "dead radio" was a false reading).
- 0.53: `NimBLEDevice::deinit()` before reset — clean BLE→WiFi radio handoff
  (otherwise WiFi RX could come up dead).
- 0.52: WiFi country '01', channels 1–13 (EU hotspots on ch12/13 were invisible →
  NO_AP_FOUND). `esp32s3-n16r8` build variant added.
- 0.51: connect-failure diagnostics (ESP-IDF reason code + AP scan: what's visible /
  is the target present + RSSI).

## 0.50 — 2026-07-11
- `NATIVE_MAX` 32→40 (the catalog has 37 entities — `grid_v`/`pv_power`/`load_power`
  come back). OTA logs its outcome to `node_log` (diagnosis without a serial cable).

## 0.45–0.49 — 2026-07-09
- 0.49: RAM audit (~25 KB more free heap in node mode).
- 0.48: `set_device_id` renames BLE to `SENSMOS-<new id>` (restore/attestation fix).
- 0.46–0.47: `device_id` override — restoring a node's identity after a reflash;
  `ble_mac` in `/info` (later reverted).
- 0.45: WS `deleted` → BLE onboarding (owner-initiated soft delete).

## 0.41–0.43 — 2026-07-09
- 0.43: **UDP hole punch** (real end-to-end peer measurement) + global trace cooldown.
- 0.42: trace up to 30 hops + geo validation of the last hop (rDNS on the node).
- 0.41: **async network worker** + queue metrics + resumable scripts.

## 0.35–0.38 — 2026-07-07
- OTA rollout (min_spiffs partitions, 2 slots; NimBLE made the app fit). BLE ceremony
  fix on classic ESP32. BLE commands handled in `loop()` instead of the NimBLE
  callback. Chip/firmware in identify (once per connection). RAM optimizations.

## 0.30–0.34 — 2026-07-06
- Migration to **NimBLE**. Version banner from `FW_VERSION` (was hardcoded 0.33).
  Boot / identity work.

## 0.21–0.29 — 2026-07-02/05
- Early versions: checknet / traceroute / monitor foundations, critical fixes from
  the first code review.
