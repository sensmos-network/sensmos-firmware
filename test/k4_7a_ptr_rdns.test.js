'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const { compile, section } = require('./host_cpp.cjs');

function encodeDnsName(labels) {
    const parts = [];
    for (const lbl of labels) {
        const buf = Buffer.isBuffer(lbl) ? lbl : Buffer.from(lbl, 'latin1');
        parts.push(Buffer.from([buf.length]), buf);
    }
    parts.push(Buffer.from([0]));
    return Buffer.concat(parts);
}

function buildHarness(t) {
    return compile(t, `
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using std::isnan;

#define CHECKNET_MAX_JOBS 6
#define TR_MAX_HOPS 30
#define TX_SCRATCH_LEN 3072
#define LOGI(...) ((void)0)
#define LOGD(...) ((void)0)
#define LOGW(...) ((void)0)

static size_t test_strlcpy(char* d, const char* s, size_t n) {
    if (!d || !n) return s ? std::strlen(s) : 0;
    if (!s) { d[0] = '\\0'; return 0; }
    size_t len = std::strlen(s);
    size_t copy = len >= n ? n - 1 : len;
    std::memcpy(d, s, copy);
    d[copy] = '\\0';
    return len;
}
#define strlcpy test_strlcpy

char g_tx_scratch[TX_SCRATCH_LEN];
static std::string g_ws_sent;
static bool g_ws_called = false;
static bool ws_client_send_raw(const char* s) {
    g_ws_called = true;
    g_ws_sent = s ? s : "";
    return true;
}
static void entity_push(const char*, const char*, const char*) {}

struct TrHop { uint8_t ttl; uint32_t ip; float ms; };
enum CnTlsState : uint8_t { CN_TLS_NONE = 0, CN_TLS_UNVERIFIED = 1, CN_TLS_VERIFIED = 2, CN_TLS_CERT_ERR = 3 };
struct CnJob {
    char kind[6]; char host[64]; char target_kind[8]; char to_region[8];
    char to_lat[16]; char to_lon[16];
    int count, port, timeout_ms;
    char path[64]; char expected[40];
    uint16_t expected_status; uint8_t https, http_get, phases;
};
struct CnResult {
    bool ok; float rtt_ms, jitter_ms, loss_pct; int samples;
    float ttfb_ms; int status_code; bool match; uint8_t tls_state;
    char resolved_ip[40]; float dns_ms, tcp_ms;
};

${section('checknet.cpp', 'struct CnJobMeta {', '// Cooldown trace')}
static float g_ema_ping = NAN, g_ema_jit = NAN, g_ema_loss = NAN, g_ema_node = NAN;
static float g_ema_gw = NAN, g_ema_gwj = NAN, g_ema_gwl = NAN;
${section('checknet.cpp', 'static bool cn_validate_location(', 'static void cn_save_meta(')}
${section('checknet.cpp', 'static int cn_geo_ok(', 'static void cn_finish_cycle(')}
${section('rdns.cpp', 'static bool dns_read_name(', 'bool rdns_ptr(')}

static std::string tohex(const std::string& s) {
    static const char* k = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) { out.push_back(k[c >> 4]); out.push_back(k[c & 0xF]); }
    return out;
}

static std::vector<uint8_t> unhex(const std::string& h) {
    std::vector<uint8_t> out;
    out.reserve(h.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return 0;
    };
    for (size_t i = 0; i + 1 < h.size(); i += 2) {
        out.push_back((uint8_t)((nib(h[i]) << 4) | nib(h[i + 1])));
    }
    return out;
}

static void setup_measure_cycle() {
    std::memset(g_jobs, 0, sizeof(g_jobs));
    std::memset(g_res, 0, sizeof(g_res));
    std::memset(g_res_flags, 0, sizeof(g_res_flags));
    std::memset(g_tr_hops, 0, sizeof(g_tr_hops));
    cn_loc_reset();
    g_jobCount = 2;
    std::strcpy(g_jobs[0].kind, "icmp");
    std::strcpy(g_jobs[0].host, "1.1.1.1");
    std::strcpy(g_jobs[0].target_kind, "peer");
    std::strcpy(g_jobs[0].to_region, "GB");
    std::strcpy(g_jobs[0].to_lat, "51.5");
    std::strcpy(g_jobs[0].to_lon, "-0.1");
    g_res[0].ok = true;
    g_res[0].rtt_ms = 14.2f;
    g_res[0].jitter_ms = 1.3f;
    g_res[0].loss_pct = 0.0f;
    g_res[0].samples = 5;
    g_res_flags[0] = CN_RF_DONE;
    g_tr_job = 0;
    g_tr_n = 3;
    g_tr_reached = true;
    g_tr_hops[0] = { 1, 0x01010101u, 1.0f };
    g_tr_hops[1] = { 2, 0u, 0.0f };
    g_tr_hops[2] = { 3, 0x08080808u, 14.0f };

    std::strcpy(g_jobs[1].kind, "http");
    std::strcpy(g_jobs[1].host, "example.com");
    std::strcpy(g_jobs[1].target_kind, "target");
    std::strcpy(g_jobs[1].to_region, "EU");
    g_res[1].ok = true;
    g_res[1].rtt_ms = 45.5f;
    g_res[1].ttfb_ms = 21.0f;
    g_res[1].status_code = 200;
    g_res[1].tls_state = CN_TLS_VERIFIED;
    g_res_flags[1] = CN_RF_DONE;
}

int main() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\\r') line.pop_back();
        if (line.empty()) continue;
        std::vector<std::string> cols;
        size_t pos = 0;
        for (;;) {
            size_t t = line.find('\\t', pos);
            if (t == std::string::npos) { cols.push_back(line.substr(pos)); break; }
            cols.push_back(line.substr(pos, t - pos));
            pos = t + 1;
        }
        if (cols[0] == "dns") {
            auto pkt = unhex(cols[1]);
            int off = std::stoi(cols[2]);
            size_t cap = std::stoul(cols[3]);
            std::vector<char> out(cap ? cap : 1, 'Z');
            if (cap > 6) std::strcpy(out.data(), "stale");
            else if (cap > 0) out[0] = 'X';
            bool ok = dns_read_name(pkt.data(), (int)pkt.size(), off, out.data(), cap);
            std::string res = cap ? std::string(out.data()) : std::string();
            std::printf("%d %s\\n", (int)ok, res.empty() ? "-" : tohex(res).c_str());
        } else if (cols[0] == "dns_all_bytes") {
            int mismatches = 0;
            for (int b = 0; b < 256; b++) {
                uint8_t pkt[] = { 4, 'g', 'o', 'o', 'd', 3, 'a', (uint8_t)b, 'c', 2, 'p', 'l', 0 };
                char out[80];
                std::strcpy(out, "prev.host");
                bool ok = dns_read_name(pkt, (int)sizeof(pkt), 0, out, sizeof(out));
                bool want = (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') ||
                            (b >= '0' && b <= '9') || b == '-' || b == '_';
                if (ok != want) mismatches++;
                if (want) {
                    char exp[16];
                    std::snprintf(exp, sizeof(exp), "good.a%cc.pl", (char)b);
                    if (std::strcmp(out, exp) != 0) mismatches++;
                } else {
                    if (out[0] != '\\0') mismatches++;
                }
            }
            std::printf("%d\\n", mismatches);
        } else if (cols[0] == "cn") {
            auto pkt = unhex(cols[1]);
            int off = std::stoi(cols[2]);
            setup_measure_cycle();
            std::strcpy(g_tr_lh_host, "stale.old");
            // Celowo ignorujemy wartosc zwrotna bool (jak src/net_worker.cpp:544).
            (void)dns_read_name(pkt.data(), (int)pkt.size(), off, g_tr_lh_host, sizeof(g_tr_lh_host));
            g_ws_called = false;
            g_ws_sent.clear();
            cn_send_results();
            std::printf("%d %s\\n", (int)g_ws_called, g_ws_sent.empty() ? "-" : tohex(g_ws_sent).c_str());
        } else {
            return 2;
        }
    }
    return 0;
}
`);
}

const unhex = h => (h === '-' ? '' : Buffer.from(h, 'hex').toString('utf8'));

test('K4-7a: dns_read_name filtruje znaki etykiet PTR i zeruje out po czesciowym skopiowaniu', t => {
    const run = buildHarness(t);

    const compressedValid = Buffer.concat([
        Buffer.from([7]), Buffer.from('example', 'ascii'),
        Buffer.from([2]), Buffer.from('pl', 'ascii'),
        Buffer.from([0]),
        Buffer.from([5]), Buffer.from('hop-1', 'ascii'),
        Buffer.from([0xC0, 0x00]),
    ]);
    const compressedBadTarget = Buffer.concat([
        Buffer.from([4]), Buffer.from('ba"d', 'ascii'),
        Buffer.from([2]), Buffer.from('pl', 'ascii'),
        Buffer.from([0]),
        Buffer.from([4]), Buffer.from('good', 'ascii'),
        Buffer.from([0xC0, 0x00]),
    ]);
    const loopPkt = Buffer.from([4, 0x67, 0x6f, 0x6f, 0x64, 0xC0, 0x00]); // "good" + petla kompresji
    const truncAfterFirst = Buffer.from([4, 0x67, 0x6f, 0x6f, 0x64, 5, 0x61, 0x62]);
    const noZeroTerm = Buffer.from([4, 0x67, 0x6f, 0x6f, 0x64]);
    const reservedLabel = Buffer.from([4, 0x67, 0x6f, 0x6f, 0x64, 0x41, 0x61, 0x00]);

    const cases = [
        { name: 'valid_simple', pkt: encodeDnsName(['edge1', 'isp', 'co', 'uk']), off: 0, cap: 80, ok: '1', out: 'edge1.isp.co.uk' },
        { name: 'valid_alphabet', pkt: encodeDnsName(['Host-01_A', 'Sub_9', 'EXAMPLE', 'PL']), off: 0, cap: 80, ok: '1', out: 'Host-01_A.Sub_9.EXAMPLE.PL' },
        { name: 'valid_compressed', pkt: compressedValid, off: 12, cap: 80, ok: '1', out: 'hop-1.example.pl' },
        { name: 'bad_quote_inject', pkt: encodeDnsName(['x","injected":true,"y":"z', 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_quote_after_good', pkt: encodeDnsName(['good', 'x"y', 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_backslash', pkt: encodeDnsName(['good', 'a\\b', 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_nul_in_label', pkt: encodeDnsName(['good', Buffer.from([0x61, 0x00, 0x62]), 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_ctrl_lf', pkt: encodeDnsName(['good', Buffer.from('a\nb', 'latin1'), 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_ctrl_0x1f', pkt: encodeDnsName(['good', Buffer.from([0x61, 0x1f, 0x62]), 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_high_0x80', pkt: encodeDnsName(['good', Buffer.from([0x61, 0x80, 0x62]), 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_high_0xff', pkt: encodeDnsName(['good', Buffer.from([0x61, 0xff, 0x62]), 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_dot_in_label', pkt: encodeDnsName(['good', 'a.b', 'pl']), off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_compressed_target', pkt: compressedBadTarget, off: 9, cap: 80, ok: '0', out: '' },
        { name: 'bad_loop_after_good', pkt: loopPkt, off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_trunc_after_good', pkt: truncAfterFirst, off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_no_zero_term', pkt: noZeroTerm, off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_reserved_label', pkt: reservedLabel, off: 0, cap: 80, ok: '0', out: '' },
        { name: 'bad_overflow_after_good', pkt: encodeDnsName(['good', 'toolonglabel']), off: 0, cap: 12, ok: '0', out: '' },
        { name: 'bad_root_empty', pkt: Buffer.from([0]), off: 0, cap: 80, ok: '0', out: '' },
    ];

    const cmds = ['dns_all_bytes', ...cases.map(c => `dns\t${c.pkt.toString('hex')}\t${c.off}\t${c.cap}`)];
    const lines = run([], cmds.join('\n') + '\n').trimEnd().split(/\r?\n/);

    assert.equal(lines[0], '0', 'exhaustive 0x00..0xFF label byte check must have 0 mismatches');
    cases.forEach((c, idx) => {
        const [ok, hex] = lines[idx + 1].split(' ');
        assert.equal(ok, c.ok, `${c.name}: unexpected bool return`);
        assert.equal(unhex(hex), c.out, `${c.name}: unexpected out buffer`);
    });
});

test('K4-7a: cn_send_results pomija lh_host przy blednym PTR i zachowuje pozostale pomiary', t => {
    const run = buildHarness(t);

    const badPackets = [
        { name: 'quote_inject', pkt: encodeDnsName(['edge1', 'x","injected":true,"y":"z', 'pl']) },
        { name: 'backslash', pkt: encodeDnsName(['edge1', 'bad\\host', 'uk']) },
        { name: 'ctrl_lt_0x20', pkt: encodeDnsName(['edge1', Buffer.from([0x61, 0x0a, 0x0d, 0x00, 0x62]), 'uk']) },
        { name: 'high_ge_0x80', pkt: encodeDnsName(['edge1', Buffer.from([0x61, 0x80, 0xc3, 0xb3]), 'uk']) },
    ];
    const validPacket = encodeDnsName(['edge1-a_1', 'isp', 'co', 'uk']);

    const cmds = [
        ...badPackets.map(b => `cn\t${b.pkt.toString('hex')}\t0`),
        `cn\t${validPacket.toString('hex')}\t0`,
    ];
    const lines = run([], cmds.join('\n') + '\n').trimEnd().split(/\r?\n/);

    badPackets.forEach((b, idx) => {
        const [called, hex] = lines[idx].split(' ');
        assert.equal(called, '1', `${b.name}: frame must still be sent`);
        const doc = JSON.parse(unhex(hex));
        assert.equal(doc.type, 'measure');
        assert.equal(doc.v, 1);
        assert.equal(doc.m.length, 2, `${b.name}: both measurements must be preserved`);
        assert.equal(doc.m[0].target, '1.1.1.1');
        assert.equal(doc.m[0].ok, true);
        assert.equal(doc.m[0].rtt, 14.2);
        assert.equal(doc.m[0].jit, 1.3);
        assert.equal(doc.m[0].loss, 0);
        assert.equal(doc.m[0].n, 5);
        assert.equal(doc.m[0].x.lh_host, undefined, `${b.name}: lh_host must be omitted`);
        assert.equal(doc.m[0].x.geo_ok, undefined, `${b.name}: geo_ok must be omitted`);
        assert.equal(doc.m[0].x.injected, undefined, `${b.name}: no injected JSON fields`);
        assert.equal(doc.m[0].x.reached, true);
        assert.equal(doc.m[0].x.hops.length, 2);
        assert.equal(doc.m[1].target, 'example.com');
        assert.equal(doc.m[1].rtt, 45.5);
        assert.equal(doc.m[1].x.status_code, 200);
        assert.equal(doc.m[1].x.tls_verified, true);
    });

    const [okCalled, okHex] = lines[badPackets.length].split(' ');
    assert.equal(okCalled, '1');
    const okDoc = JSON.parse(unhex(okHex));
    assert.equal(okDoc.m.length, 2);
    assert.equal(okDoc.m[0].x.lh_host, 'edge1-a_1.isp.co.uk');
    assert.equal(okDoc.m[0].x.geo_ok, true);
    assert.equal(okDoc.m[0].x.reached, true);
    assert.equal(okDoc.m[0].x.hops.length, 2);
    assert.equal(okDoc.m[1].target, 'example.com');
});
