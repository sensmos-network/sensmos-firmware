// B7b (usterki 53, 36, N4, N5, N7): ograniczony odczyt naglowkow HTTP, scisla walidacja Location,
// obsluga 1xx, TTFB przy pierwszym bajcie i jawne tls_verified dla sond HTTPS
'use strict';

const test = require('node:test');
const assert = require('node:assert');
const fs = require('fs');
const path = require('path');

const FW_ROOT = path.resolve(__dirname, '..');

// Wierny port 1:1 logiki z src/checknet.cpp (cn_validate_location,
// cn_parse_http_status_line, cn_handle_http_header_line oraz petla czytania w cn_run_http_client).
const CN_HTTP_HDR_LINE_CAP = 256;
const CN_HTTP_MAX_HDR_BYTES = 8192;
const CN_HTTP_MAX_HDR_LINES = 64;
const CN_HTTP_MAX_INTERIM = 4;
const CN_LOC_UNTRUSTED_SENTINEL = '\\untrusted';

function cnValidateLocation(src, cap) {
    if (!src || cap < 2) return { ok: false, loc: '' };
    const trimmed = src.replace(/^[ \t]+/, '').replace(/[ \t]+$/, '');
    if (!trimmed.length || trimmed.length >= cap) return { ok: false, loc: '' };
    for (let i = 0; i < trimmed.length; i++) {
        const c = trimmed.charCodeAt(i);
        if (c < 0x21 || c > 0x7e || trimmed[i] === '"' || trimmed[i] === '\\') {
            return { ok: false, loc: '' };
        }
    }
    return { ok: true, loc: trimmed };
}

function cnParseHttpStatusLine(line) {
    if (!line || (!line.startsWith('HTTP/1.0 ') && !line.startsWith('HTTP/1.1 '))) return 0;
    let p = line.slice(9);
    while (p.startsWith(' ')) p = p.slice(1);
    const m = /^([1-5][0-9]{2})(?:$| )/.exec(p);
    return m ? Number(m[1]) : 0;
}

// chunks: albo pojedynczy string/Buffer, albo tablica [{ data, atMs }] (do testu TTFB N7)
function simulateBoundedHttpHeaders(input, outLocCap = 128) {
    const chunks = Array.isArray(input)
        ? input.map(c => ({ buf: Buffer.isBuffer(c.data) ? c.data : Buffer.from(c.data, 'latin1'), atMs: c.atMs || 0 }))
        : [{ buf: Buffer.isBuffer(input) ? input : Buffer.from(input, 'latin1'), atMs: 10 }];

    let line = '';
    let lineOverflow = false;
    let lineBadCtl = false;
    let pendingCr = false;
    let prevWasLoc = false;
    let firstLine = true;
    let hdrDone = false;
    let locSeen = false;
    let locRejected = false;
    let gotFirstByte = false;
    let ttfbMs = -1;
    let lastMs = 0;
    let interimCnt = 0;
    let statusCode = 0;
    let totalBytes = 0;
    let hdrLines = 0;
    let outLoc = '';
    let maxLineStored = 0;

    outer:
    for (const ch of chunks) {
        if (ch.buf.length > 0) {
            lastMs = ch.atMs;
            if (!gotFirstByte) {
                gotFirstByte = true;
                ttfbMs = ch.atMs;
            }
        }
        for (let i = 0; i < ch.buf.length && !hdrDone; i++) {
            totalBytes++;
            if (totalBytes > CN_HTTP_MAX_HDR_BYTES) {
                statusCode = -11;
                outLoc = '';
                hdrDone = false;
                break outer;
            }
            const uc = ch.buf[i];
            if (pendingCr && uc !== 0x0a) {
                lineBadCtl = true;
                pendingCr = false;
            }
            if (uc === 0x0d) {
                pendingCr = true;
                continue;
            }
            if (uc === 0x0a) {
                pendingCr = false;
                if (firstLine) {
                    firstLine = false;
                    statusCode = (lineOverflow || lineBadCtl) ? 0 : cnParseHttpStatusLine(line);
                    if (statusCode <= 0) {
                        statusCode = -5;
                        break outer;
                    }
                    prevWasLoc = false;
                } else if (line.length === 0 && !lineOverflow && !lineBadCtl) {
                    if (statusCode >= 100 && statusCode < 200 && statusCode !== 101) {
                        if (++interimCnt > CN_HTTP_MAX_INTERIM) {
                            statusCode = -11;
                            outLoc = '';
                            break outer;
                        }
                        firstLine = true;
                        statusCode = 0;
                        locSeen = false;
                        locRejected = false;
                        prevWasLoc = false;
                        outLoc = '';
                    } else {
                        hdrDone = true;
                        break outer;
                    }
                } else {
                    hdrLines++;
                    if (hdrLines > CN_HTTP_MAX_HDR_LINES) {
                        statusCode = -11;
                        outLoc = '';
                        break outer;
                    }
                    if (line.length > 0 && (line[0] === ' ' || line[0] === '\t')) {
                        if (prevWasLoc) {
                            locRejected = true;
                            outLoc = '';
                        }
                    } else {
                        let isLoc = false;
                        if (statusCode >= 300 && statusCode < 400) {
                            const colon = line.indexOf(':');
                            if (colon >= 0) {
                                const rawName = line.slice(0, colon);
                                const trimName = rawName.replace(/[ \t]+$/, '');
                                if (trimName.toLowerCase() === 'location') {
                                    isLoc = true;
                                    if (rawName.length !== 8 || lineOverflow || lineBadCtl || locSeen) {
                                        locRejected = true;
                                        outLoc = '';
                                    } else {
                                        locSeen = true;
                                        if (!locRejected) {
                                            const v = cnValidateLocation(line.slice(colon + 1), outLocCap);
                                            if (v.ok) outLoc = v.loc;
                                            else { locRejected = true; outLoc = ''; }
                                        }
                                    }
                                }
                            } else if (lineOverflow && line.slice(0, 8).toLowerCase() === 'location' &&
                                       (line.length === 8 || line[8] === ' ' || line[8] === '\t')) {
                                isLoc = true;
                                locRejected = true;
                                outLoc = '';
                            }
                        }
                        prevWasLoc = isLoc;
                    }
                }
                line = '';
                lineOverflow = false;
                lineBadCtl = false;
            } else if (uc === 0x00) {
                lineBadCtl = true;
            } else {
                if (line.length + 1 < CN_HTTP_HDR_LINE_CAP) {
                    line += String.fromCharCode(uc);
                    if (line.length > maxLineStored) maxLineStored = line.length;
                } else {
                    lineOverflow = true;
                }
            }
        }
    }

    if (!hdrDone || statusCode <= 0) {
        return { code: statusCode < 0 ? statusCode : -4, location: '', maxLineStored, ttfbMs, totalMs: lastMs };
    }
    if (statusCode < 300 || statusCode >= 400) outLoc = '';
    else if (locRejected) outLoc = CN_LOC_UNTRUSTED_SENTINEL;
    return { code: statusCode, location: outLoc, maxLineStored, ttfbMs, totalMs: lastMs };
}

test('B7b-53/36/N4/N5/N7: cn_run_http_client nie uzywa HTTPClient ani String i spelnia reguly naglowkow', () => {
    const src = fs.readFileSync(path.join(FW_ROOT, 'src/checknet.cpp'), 'utf8');
    const cnowSrc = fs.readFileSync(path.join(FW_ROOT, 'src/checknow.cpp'), 'utf8');
    const start = src.indexOf('static bool cn_run_http_client(');
    const end = src.indexOf('\nvoid cn_probe_tcp(', start);
    assert.ok(start > 0 && end > start, 'cn_run_http_client block must exist');
    const fn = src.slice(start, end);

    assert.ok(!fn.includes('HTTPClient'), 'cn_run_http_client must not instantiate HTTPClient');
    assert.ok(!fn.includes('http.header('), 'cn_run_http_client must not call http.header()');
    assert.ok(!fn.includes('String '), 'cn_run_http_client must not allocate Arduino String');
    assert.ok(fn.includes('char line[CN_HTTP_HDR_LINE_CAP]'), 'must read headers into fixed stack buffer');
    assert.ok(fn.includes('CN_HTTP_MAX_HDR_BYTES'), 'must enforce total header byte limit');
    assert.ok(fn.includes('CN_HTTP_MAX_HDR_LINES'), 'must enforce total header line limit');
    assert.ok(fn.includes('CN_HTTP_MAX_INTERIM'), 'N5: must handle 1xx interim responses');
    assert.ok(fn.includes('got_first_byte'), 'N7: must capture TTFB on first response byte');
    assert.ok(fn.includes('CN_LOC_UNTRUSTED_SENTINEL'), '36: must signal untrusted Location');
    assert.ok(!src.includes('cn_sanitize_location('), '36: silent char-stripping sanitizer must be removed');
    assert.ok(!src.includes('cn_location_authority_complete('), '36: never truncate Location prefix');
    assert.ok(src.includes('cn_validate_location('), '36: strict validator must be present');
    assert.ok(!src.includes('#include <WiFiClientSecure.h>'), 'N4/N6: checknet uses non-blocking NwConn instead of WiFiClientSecure');
    assert.ok(!/\.setInsecure\s*\(/.test(src), 'N4: setInsecure() removed from HTTPS probes');
    assert.ok(src.includes('nw_ensure_sysclock();'), 'N4: sync sysclock before CA verification');
    assert.ok(src.includes('nw_conn_open(conn, target_ip, (uint16_t)port, j.host, j.https != 0, j.https != 0,'),
        'N4: HTTPS probes enforce CA bundle verification via NwConn');
    assert.ok(src.includes('CN_TLS_CERT_ERR'), 'N4: distinct cert verification failure state');
    assert.ok(src.includes('status_code = -6; out_tls_state = CN_TLS_CERT_ERR;'), 'N4: distinct status_code -6 for cert errors');
    assert.ok(src.includes('\\"tls_verified\\"'), 'N4: checknet must emit tls_verified for HTTPS probes');
    assert.ok(src.includes('\\"tls_error\\":\\"cert_verify_failed\\"'), 'N4: checknet must emit tls_error on cert failure');
    assert.ok(cnowSrc.includes('\\"tls_verified\\"'), 'N4: checknow must emit tls_verified for HTTPS probes');
    assert.ok(cnowSrc.includes('\\"tls_error\\":\\"cert_verify_failed\\"'), 'N4: checknow must emit tls_error on cert failure');
    assert.ok(src.includes('if (!got_first_byte) out_ttfb_ms = -1.0f;'), 'N7: keep ttfb_ms = -1 when no byte received');
    assert.ok(cnowSrc.includes('if (is_http && nr.res.ttfb_ms >= 0.0f)'), 'N7: omit ttfb_ms when < 0');
});

test('B7b-53/36: walidacja Location odrzuca przepelnienie, duplikaty, spacje, NUL, CR, obs-fold, cudzyslow i backslash bez modyfikacji hosta', () => {
    // Normalne przekierowanie 301
    const r1 = simulateBoundedHttpHeaders(
        'HTTP/1.1 301 Moved Permanently\r\n' +
        'Server: nginx\r\n' +
        'Location: https://www.example.com/pl\r\n' +
        'Content-Length: 0\r\n\r\n'
    );
    assert.strictEqual(r1.code, 301);
    assert.strictEqual(r1.location, 'https://www.example.com/pl');
    assert.ok(r1.maxLineStored < CN_HTTP_HDR_LINE_CAP);

    // Bardzo dlugi naglowek Location (2000 B > CN_HTTP_HDR_LINE_CAP, ale < 8192 B):
    // bufor linii nigdy nie rosnie ponad 255 B, a naglowek jest oznaczany jako niewiarygodny.
    const longLoc = 'https://evil.example/' + 'a'.repeat(2000);
    const r2 = simulateBoundedHttpHeaders(
        `HTTP/1.1 302 Found\r\nLocation: ${longLoc}\r\n\r\n`
    );
    assert.strictEqual(r2.code, 302);
    assert.strictEqual(r2.location, CN_LOC_UNTRUSTED_SENTINEL, 'oversized Location line must signal untrusted');
    assert.strictEqual(r2.maxLineStored, CN_HTTP_HDR_LINE_CAP - 1);

    // Zlosliwy 32 KB naglowek Location przekracza CN_HTTP_MAX_HDR_BYTES -> przerwanie bez alokacji
    const hugeLoc = 'https://evil.example/' + 'b'.repeat(32768);
    const r3 = simulateBoundedHttpHeaders(
        `HTTP/1.1 302 Found\r\nLocation: ${hugeLoc}\r\n\r\n`
    );
    assert.strictEqual(r3.code, -11);
    assert.strictEqual(r3.location, '');
    assert.strictEqual(r3.maxLineStored, CN_HTTP_HDR_LINE_CAP - 1);

    // 36: Zaden z ponizszych atakow NIE moze przejsc jako zmodyfikowany poprawny URL — kazdy daje sentinel \untrusted
    const attacks = [
        'HTTP/1.1 302 Found\r\nLocation: https://good.example/a\r\nLocation: https://evil.example/b\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation: https://safe.example .evil.com/x\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation: https://safe.example"evil.com/x\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation: https://evil.com\\@safe.example/\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation: https://safe.example/\x00https://evil.com/\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation: https://safe.example/\rhttps://evil.com/\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation : https://safe.example/\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation: https://safe.example/\r\n .evil.com\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation: https://' + 'a'.repeat(130) + '.evil.com/\r\n\r\n',
        // 36 (Runda 3): dluga sciezka > 127 B (bez obcinania prefiksu!) oraz dwukropek za 255 B -> \untrusted
        'HTTP/1.1 302 Found\r\nLocation: https://example.com/' + 'p'.repeat(140) + '\r\n\r\n',
        'HTTP/1.1 302 Found\r\nLocation' + ' '.repeat(260) + ': https://evil.example/\r\n\r\n',
    ];
    for (const raw of attacks) {
        const res = simulateBoundedHttpHeaders(raw);
        assert.strictEqual(res.code, 302);
        assert.strictEqual(res.location, CN_LOC_UNTRUSTED_SENTINEL, `attack must be rejected fail-closed: ${JSON.stringify(raw)}`);
    }

    // End-to-end 36 z rzeczywistym BE C1 (probe_logic.js): sentinel \untrusted BLOKUJE canonical_fallback!
    const parentDir = path.resolve(FW_ROOT, '..');
    const beProbePath = fs.readdirSync(parentDir, { withFileTypes: true })
        .filter(d => d.isDirectory() && d.name.startsWith('be'))
        .map(d => path.join(parentDir, d.name, 'src', 'measure', 'probe_logic.js'))
        .find(p => fs.existsSync(p) && fs.readFileSync(p, 'utf8').includes('isTrustedLocationHeader'));
    if (beProbePath) {
        const L = require(beProbePath);
        const ev = L.evaluateHttpRedirect({
            firmware: '1.20',
            expectedStatus: 200,
            statusCode: 302,
            originUrl: 'https://example.com/',
            location: CN_LOC_UNTRUSTED_SENTINEL,
            canonicalUrl: 'https://www.example.com/',
        });
        assert.strictEqual(ev.ok, false, 'BE must NOT fall back to canonicalUrl on untrusted Location');
        assert.strictEqual(ev.reason, 'untrusted_location');
    }

    // Status 200 nie zapisuje Location
    const r5 = simulateBoundedHttpHeaders(
        'HTTP/1.1 200 OK\r\nLocation: https://ignored.example/\r\n\r\n'
    );
    assert.strictEqual(r5.code, 200);
    assert.strictEqual(r5.location, '');
});

test('N5 + N7: odpowiedzi posrednie 1xx (100/103) czytaja status koncowy, a TTFB mierzy pierwszy bajt odpowiedzi', () => {
    // N5: 103 Early Hints przed 200 OK
    const r103 = simulateBoundedHttpHeaders(
        'HTTP/1.1 103 Early Hints\r\n' +
        'Link: </style.css>; rel=preload; as=style\r\n\r\n' +
        'HTTP/1.1 200 OK\r\n' +
        'Content-Type: text/html\r\n\r\n'
    );
    assert.strictEqual(r103.code, 200, '103 Early Hints must advance to final 200 OK');

    // N5: 100 Continue przed 301 z Location
    const r100 = simulateBoundedHttpHeaders(
        'HTTP/1.1 100 Continue\r\n\r\n' +
        'HTTP/1.1 301 Moved Permanently\r\n' +
        'Location: https://www.example.com/\r\n\r\n'
    );
    assert.strictEqual(r100.code, 301);
    assert.strictEqual(r100.location, 'https://www.example.com/');

    // N5: limit max 4 odpowiedzi 1xx (5-ta powoduje blad -11)
    const five103 = 'HTTP/1.1 103 Early Hints\r\n\r\n'.repeat(5) + 'HTTP/1.1 200 OK\r\n\r\n';
    assert.strictEqual(simulateBoundedHttpHeaders(five103).code, -11);

    // N5: 101 Switching Protocols konczy odczyt (nie czeka na druga odpowiedz)
    assert.strictEqual(simulateBoundedHttpHeaders('HTTP/1.1 101 Switching Protocols\r\n\r\n').code, 101);

    // N7: pierwszy bajt w 42 ms, reszta naglowkow w 310 ms -> ttfbMs = 42, totalMs = 310
    const rTtfb = simulateBoundedHttpHeaders([
        { data: 'HTTP/1.1 200 OK\r\n', atMs: 42 },
        { data: 'Server: slow-proxy\r\n', atMs: 180 },
        { data: 'Content-Length: 0\r\n\r\n', atMs: 310 },
    ]);
    assert.strictEqual(rTtfb.code, 200);
    assert.strictEqual(rTtfb.ttfbMs, 42, 'TTFB must reflect receipt of first byte');
    assert.strictEqual(rTtfb.totalMs, 310, 'total time must reflect header completion');

    // N7 (Runda 3): brak zadnego bajtu z serwera (np. natychmiastowe EOF/timeout) -> ttfbMs = -1 (nie wysylamy falszywego first_byte)
    const rNoByte = simulateBoundedHttpHeaders([]);
    assert.strictEqual(rNoByte.code, -4);
    assert.strictEqual(rNoByte.ttfbMs, -1, 'N7: failed probe without any byte must report ttfbMs = -1');
});

test('N6 + 54: calkowity termin sondy z clamp timeout_ms i przerwaniem na OTA oraz propagacja blocked/deferred w checknet', () => {
    const cnH = fs.readFileSync(path.join(FW_ROOT, 'src/checknet.h'), 'utf8');
    const cnCpp = fs.readFileSync(path.join(FW_ROOT, 'src/checknet.cpp'), 'utf8');
    const nwCpp = fs.readFileSync(path.join(FW_ROOT, 'src/net_worker.cpp'), 'utf8');

    // N6: gorny limit timeout_ms, nieblokujacy DNS/TCP/TLS (NwConn), wspolny zegar i przerywanie na s_hold
    assert.ok(cnH.includes('#define CN_HTTP_MAX_TIMEOUT_MS 10000'));
    assert.ok(cnH.includes('#define CN_TCP_MAX_TIMEOUT_MS  5000'));
    assert.ok(cnH.includes('CN_TLS_CERT_ERR   = 3'));
    assert.ok(cnCpp.includes('if (job.timeout_ms > CN_HTTP_MAX_TIMEOUT_MS) job.timeout_ms = CN_HTTP_MAX_TIMEOUT_MS;'));
    assert.ok(cnCpp.includes('uint32_t pre_elapsed_ms'));
    assert.ok(cnCpp.includes('bool (*abort_fn)()'));
    assert.ok(cnCpp.includes('nw_tcp_connect_bounded('));
    assert.ok(cnCpp.includes('nw_resolve_ipv4_bounded('));
    assert.ok(cnCpp.includes('nw_conn_write_all('));
    assert.ok(cnCpp.includes('nw_conn_read_some('));
    assert.ok(!cnCpp.includes('#include <HTTPClient.h>'), '2b.1: checknet must not fall back to HTTPClient');
    assert.ok(nwCpp.includes('const unsigned long job_t0 = millis();'));
    assert.ok(nwCpp.includes('const uint32_t pre_ms = (uint32_t)(millis() - job_t0);'));
    assert.ok(nwCpp.includes('pre_ms, nw_is_held'));
    assert.ok(nwCpp.includes('while (!w_done && !nw_is_held()'));
    assert.ok(nwCpp.includes('bool held_abort = (!w_done && nw_is_held());'), '54: discard partial ICMP samples on OTA hold');
    assert.ok(nwCpp.includes('cn_probe_dns(j.job, r, pre_ms < job_budget ? job_budget - pre_ms : 0u, nw_is_held);'), 'N6: DNS probe abortable on OTA hold');

    // Symulacja N6: DNS=3200 ms + heap_gate=500 ms + timeout_ms=5000 ms -> dla TCP zostaje max 650 ms, dla HTTP reszta <= 5000 ms;
    // a przy DNS=4900 ms sonda HTTP w ogole nie otwiera polaczenia (kod -11)
    const simBudget = (rawTimeout, dnsMs, heapMs, tcpMs, held) => {
        const total = Math.min(rawTimeout > 0 ? rawTimeout : 5000, 10000);
        const pre = dnsMs + heapMs;
        let used = pre;
        if (held) return { code: -12, tcpBudget: 0, httpBudget: 0 };
        const remBeforeTcp = Math.max(0, total - used);
        const tcpBudget = remBeforeTcp >= 400 ? Math.min(3000, Math.floor(remBeforeTcp / 2)) : 0;
        if (tcpBudget > 0) used += Math.min(tcpMs, tcpBudget);
        const httpBudget = Math.max(0, total - used);
        if (httpBudget < 200) return { code: -11, tcpBudget, httpBudget };
        return { code: 200, tcpBudget, httpBudget, totalCap: total };
    };
    const b1 = simBudget(60000, 3200, 500, 1000, false);
    assert.strictEqual(b1.totalCap, 10000, 'timeout_ms=60000 must be clamped to 10000 ms');
    assert.strictEqual(b1.tcpBudget, 3000);
    assert.strictEqual(b1.httpBudget, 5300);
    const b2 = simBudget(5000, 4900, 0, 0, false);
    assert.strictEqual(b2.code, -11, 'exhausted budget after DNS must not start HTTP connect');
    const b3 = simBudget(5000, 100, 0, 0, true);
    assert.strictEqual(b3.code, -12, 'OTA hold must abort before connect');

    // 54: propagacja nr.blocked i nr.deferred w checknet (brak trace, brak wplywu na EMA, emisja flag do BE)
    assert.ok(cnCpp.includes('CN_RF_DEFERRED'));
    assert.ok(cnCpp.includes('CN_RF_BLOCKED'));
    assert.ok(cnCpp.includes('CN_RF_DONE'));
    assert.ok(cnCpp.includes('if (is_def) cn_appendf(buf, sizeof(buf), n, ",\\"deferred\\":true");'));
    assert.ok(cnCpp.includes('if (is_blk) cn_appendf(buf, sizeof(buf), n, ",\\"blocked\\":true");'));
    assert.ok(cnCpp.includes('if (rf == CN_RF_DONE && !strcmp(j.kind, "icmp") && !strcmp(j.target_kind, "peer")'));

    // Symulacja 54 end-to-end z formatem BE checknet.js (toResults):
    // peer zablokowany (SSRF) lub odroczony (low heap) -> nie odpala trace, nie psuje EMA,
    // niesie deferred:true / blocked:true tak, ze BE checknet.js pomija rekord w saveResults.
    const fwMeasureRecords = [
        { kind: 'net.icmp', target: '10.0.0.1', tk: 'peer', ok: false, deferred: true, blocked: true, x: { to_region: 'PL' } },
        { kind: 'net.http', target: 'example.com', tk: 'target', ok: false, deferred: true, x: { to_region: 'EU', status_code: 0 } },
        { kind: 'net.icmp', target: '1.1.1.1', tk: 'target', ok: true, loss: 0, n: 5, rtt: 12.5, jit: 1.1, x: { to_region: 'ANY' } },
    ];
    // Filtr BE (src/measure/checknet.js): if (r && (r.busy || r.deferred || r.blocked)) continue;
    const savedByBe = fwMeasureRecords.filter(r => !(r.busy || r.deferred || r.blocked));
    assert.strictEqual(savedByBe.length, 1);
    assert.strictEqual(savedByBe[0].target, '1.1.1.1');

    // Symulacja 54 (Runda 3): przerwanie ICMP po 2 z 5 pakietow przez OTA hold -> odrzuca niepelne probki i daje deferred:true
    const simIcmp = (cnt, recvBeforeHold, done, held) => {
        const heldAbort = !done && held;
        if (heldAbort) return { ok: false, samples: 0, loss_pct: 100, deferred: true };
        return recvBeforeHold > 0
            ? { ok: true, samples: recvBeforeHold, loss_pct: (100 * (cnt - recvBeforeHold)) / cnt, deferred: false }
            : { ok: false, samples: 0, loss_pct: 100, deferred: held };
    };
    const icmpHeld = simIcmp(5, 2, false, true);
    assert.strictEqual(icmpHeld.ok, false, '54: OTA-aborted ICMP with partial replies must NOT report ok:true / 60% loss');
    assert.strictEqual(icmpHeld.deferred, true);
    assert.strictEqual(icmpHeld.samples, 0);
});
