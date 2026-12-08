// redis_sizer: "how much maxmemory does this Redis workload need?"
// Reads a Redis MONITOR log and prints predicted hit rate for any number of memory sizes
// from a single pass. String commands only. See README.md for assumptions.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <list>
#include <map>
#include <random>
#include <string>
#include <vector>
#include "lru_curve.hpp"
using std::string; using std::vector; using ll = long long;

// ---------- memory model: Redis 7.0, 64-bit, jemalloc, string values ----------
static ll jeClass(ll x) {
    if (x <= 8) return 8;
    if (x <= 128) return (x + 15) / 16 * 16;
    int lg = 63 - __builtin_clzll((unsigned long long)(x - 1));
    ll step = 1LL << (lg - 2);
    return (x + step - 1) / step * step;
}
static ll sdsBytes(ll len, bool tiny) { return len + (tiny && len < 32 ? 1 : len < 256 ? 3 : len < 65536 ? 5 : 9) + 1; }
static ll footprint(ll klen, ll vlen, bool ttl) {
    ll s = jeClass(24) + jeClass(sdsBytes(klen, true)) + 11;                 // entry, key, hash slot share
    s += vlen <= 44 ? jeClass(16 + vlen + 4) : 16 + jeClass(sdsBytes(vlen, false)); // value object
    if (ttl) s += jeClass(24) + 11;                                           // expiry table entry
    return s;
}

// ---------- one pass over the commands ----------
struct Sizer {
    LruCurve curve;
    std::unordered_map<uint64_t, std::pair<int, int>> len;   // live key -> (key bytes, value bytes)
    std::map<ll, ll> peakHist, nowHist;                      // distance in KiB (rounded up) -> reads
    std::map<string, ll> unsupported;
    ll reads = 0, liveReads = 0, writes = 0, deletes = 0, expired = 0, commands = 0;
    ll start = -1, warmupMs = 0, largest = 0;

    static uint64_t id(const string& db, const string& key) { return std::hash<string>{}(db + '\x1f' + key); }

    void tick(ll now) {
        if (start < 0) start = now;
        expired += curve.expire(now);
    }
    void read(uint64_t k, ll now) {
        bool counted = now - start >= warmupMs;
        if (counted) reads++;
        LruCurve::Distance d;
        if (!curve.distance(k, d)) return;                   // miss at every size; a SET may follow
        if (counted) { liveReads++; peakHist[(d.peak + 1023) / 1024]++; nowHist[(d.now + 1023) / 1024]++; }
        ll size = 0, exp = LruCurve::NEVER; curve.lookup(k, size, exp);
        curve.touch(k, size, exp);                           // cache-aside: present again at every size
    }
    void write(uint64_t k, int klen, int vlen, ll expireAt, ll now) {
        writes++;
        if (expireAt != LruCurve::NEVER && expireAt <= now) { curve.erase(k); len.erase(k); return; }
        ll size = footprint(klen, vlen, expireAt != LruCurve::NEVER);
        largest = std::max(largest, size);
        len[k] = {klen, vlen};
        curve.touch(k, size, expireAt);
    }
    void del(uint64_t k) {
        ll s, e; if (curve.lookup(k, s, e)) deletes++;
        curve.erase(k); len.erase(k);
    }
    void command(ll now, const string& db, vector<string>& a) {
        string c = a[0]; for (auto& ch : c) ch = toupper((unsigned char)ch);
        tick(now); commands++;
        auto K = [&](size_t i) { return id(db, a[i]); };
        auto num = [&](size_t i) { return atoll(a[i].c_str()); };
        ll size, exp;
        if (c == "GET" && a.size() >= 2) read(K(1), now);
        else if (c == "MGET") for (size_t i = 1; i < a.size(); i++) read(K(i), now);
        else if (c == "GETDEL" && a.size() >= 2) { read(K(1), now); del(K(1)); }
        else if (c == "SET" && a.size() >= 3) {
            ll expireAt = LruCurve::NEVER; bool nx = false, xx = false, keep = false;
            for (size_t i = 3; i < a.size(); i++) {
                string o = a[i]; for (auto& ch : o) ch = toupper((unsigned char)ch);
                if (o == "NX") nx = true; else if (o == "XX") xx = true; else if (o == "KEEPTTL") keep = true;
                else if (i + 1 < a.size()) {
                    if (o == "EX") expireAt = now + 1000 * num(++i); else if (o == "PX") expireAt = now + num(++i);
                    else if (o == "EXAT") expireAt = 1000 * num(++i); else if (o == "PXAT") expireAt = num(++i);
                }
            }
            bool exists = curve.lookup(K(1), size, exp);
            if (nx && exists) curve.touch(K(1), size, exp);
            else if (!(xx && !exists)) write(K(1), a[1].size(), a[2].size(), keep && exists ? exp : expireAt, now);
        }
        else if ((c == "SETEX" || c == "PSETEX") && a.size() >= 4)
            write(K(1), a[1].size(), a[3].size(), now + num(2) * (c == "SETEX" ? 1000 : 1), now);
        else if (c == "SETNX" && a.size() >= 3) { if (!curve.lookup(K(1), size, exp)) write(K(1), a[1].size(), a[2].size(), LruCurve::NEVER, now); }
        else if (c == "MSET") for (size_t i = 1; i + 1 < a.size(); i += 2) write(K(i), a[i].size(), a[i + 1].size(), LruCurve::NEVER, now);
        else if (c == "DEL" || c == "UNLINK") for (size_t i = 1; i < a.size(); i++) del(K(i));
        else if ((c == "EXPIRE" || c == "PEXPIRE" || c == "EXPIREAT" || c == "PEXPIREAT" || c == "PERSIST") && a.size() >= 2) {
            if (!curve.lookup(K(1), size, exp)) return;
            ll at = LruCurve::NEVER;
            if (c != "PERSIST") {
                if (a.size() < 3) return;
                ll v = num(2); at = c == "EXPIRE" ? now + 1000 * v : c == "PEXPIRE" ? now + v : c == "EXPIREAT" ? 1000 * v : v;
            }
            auto l = len[K(1)]; write(K(1), l.first, l.second, at, now); writes--;
        }
        else if (c == "FLUSHALL") { curve.clear(); len.clear(); }
        else if (c != "PING" && c != "SELECT" && c != "CONFIG" && c != "INFO" && c != "AUTH" && c != "CLIENT" &&
                 c != "HELLO" && c != "MONITOR" && c != "COMMAND" && c != "DBSIZE") unsupported[c]++;
        if (commands % 100000 == 0)                          // drop lengths of expired keys
            for (auto it = len.begin(); it != len.end();) { if (!curve.lookup(it->first, size, exp)) it = len.erase(it); else ++it; }
    }
};

// ---------- MONITOR line:  1700000000.123456 [0 127.0.0.1:5000] "set" "k" "v" ----------
static bool parseMonitor(const string& s, ll& now, string& db, vector<string>& args) {
    size_t lb = s.find(" ["), rb = s.find("] ");
    if (lb == string::npos || rb == string::npos || !isdigit((unsigned char)s[0])) return false;
    now = llround(atof(s.c_str()) * 1000.0);
    db = s.substr(lb + 2, s.find(' ', lb + 2) - lb - 2);
    args.clear();
    auto hex = [](char c) { return isdigit((unsigned char)c) ? c - '0' : (tolower((unsigned char)c) - 'a' + 10); };
    for (size_t i = rb + 2; i < s.size(); i++) {
        if (s[i] != '"') continue;
        string t;
        for (++i; i < s.size() && s[i] != '"'; i++) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                char e = s[++i];
                if (e == 'x' && i + 2 < s.size()) { t += char(hex(s[i + 1]) * 16 + hex(s[i + 2])); i += 2; }
                else t += e == 'n' ? '\n' : e == 'r' ? '\r' : e == 't' ? '\t' : e == 'a' ? '\a' : e == 'b' ? '\b' : e;
            } else t += s[i];
        }
        args.push_back(t);
    }
    return !args.empty();
}

// ---------- report ----------
static double rate(const std::map<ll, ll>& h, double bytes, ll reads) {
    ll hits = 0; for (auto& p : h) { if (p.first * 1024 > bytes) break; hits += p.second; }
    return reads ? 100.0 * hits / reads : 0;
}
static ll needed(const std::map<ll, ll>& h, double targetPct, ll reads) {   // bytes, or -1
    ll hits = 0; for (auto& p : h) { hits += p.second; if (100.0 * hits / reads >= targetPct) return p.first * 1024; }
    return -1;
}
static void writeHtml(const string& path, const Sizer& z, double baseMB, double maxMB) {
    std::ofstream o(path);
    auto X = [&](double mb) { return 60 + 640 * (mb - baseMB) / (maxMB - baseMB); };
    auto Y = [](double pct) { return 360 - 3.2 * pct; };
    o << "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><title>Redis sizing report</title>"
         "<style>body{font:15px system-ui;max-width:760px;margin:24px auto;padding:0 16px;background:#fff;color:#111}svg{width:100%;height:auto}"
         "td,th{padding:4px 14px;text-align:right;border-bottom:1px solid #ddd}text{font:12px system-ui;fill:#444}</style><h1>Redis sizing report</h1>";
    o << "<p>" << z.reads << " reads, " << z.writes << " writes, " << z.deletes << " deletes, " << z.expired << " expiries.</p><svg viewBox='0 0 720 400'>";
    for (int p = 0; p <= 100; p += 20) o << "<line x1=60 x2=700 y1=" << Y(p) << " y2=" << Y(p) << " stroke=#e5e5e5 /><text x=24 y=" << Y(p) + 4 << ">" << p << "%</text>";
    for (int i = 0; i <= 8; i++) { double m = baseMB + (maxMB - baseMB) * i / 8; char b[32]; snprintf(b, sizeof b, "%.1f", m); o << "<text x=" << X(m) - 10 << " y=378>" << b << "</text>"; }
    o << "<text x=330 y=396>maxmemory (MiB)</text>";
    for (int s = 0; s < 2; s++) {
        o << "<polyline fill=none stroke-width=2 stroke='" << (s ? "#d9480f' stroke-dasharray='6 4" : "#1864ab") << "' points='";
        for (int i = 0; i <= 200; i++) { double m = baseMB + (maxMB - baseMB) * i / 200; o << X(m) << "," << Y(rate(s ? z.nowHist : z.peakHist, (m - baseMB) * 1048576, z.reads)) << " "; }
        o << "'/>";
    }
    o << "<text x=500 y=320 style='fill:#1864ab'>&#9473; correct (peak distance)</text><text x=500 y=338 style='fill:#d9480f'>&#9476; naive (current distance)</text></svg>"
         "<table><tr><th>maxmemory MiB</th><th>predicted hit rate</th><th>naive method says</th></tr>";
    for (int i = 1; i <= 12; i++) {
        double m = baseMB + (maxMB - baseMB) * i / 12; char b[160];
        snprintf(b, sizeof b, "<tr><td>%.2f</td><td>%.2f%%</td><td>%.2f%%</td></tr>", m, rate(z.peakHist, (m - baseMB) * 1048576, z.reads), rate(z.nowHist, (m - baseMB) * 1048576, z.reads));
        o << b;
    }
    o << "</table><p>Model: exact LRU, cache-aside refill, Redis 7.0 string memory estimate. Real Redis uses sampled LRU, so verify before relying on it.</p>";
}

// ---------- self test: LruCurve against one real LRU list per capacity ----------
static int selftest(int trials) {
    std::mt19937 g(99); ll checks = 0, bad = 0, naiveBad = 0, compactions = 0;
    for (int t = 0; t < trials; t++) {
        int keys = 2 + g() % 40, steps = 100 + g() % 900; ll mx = 1 + g() % 12, now = 0;
        struct It { int k; ll size; };
        vector<ll> cap; for (ll c = mx; c <= mx * keys; c += 1 + c / 16) cap.push_back(c);
        vector<std::list<It>> sim(cap.size()); vector<ll> used(cap.size(), 0);
        LruCurve cur(2);                                     // tiny on purpose: forces compaction
        vector<ll> exp(keys, -1), size(keys, 0);
        auto drop = [&](int k) { for (size_t c = 0; c < cap.size(); c++) for (auto it = sim[c].begin(); it != sim[c].end(); ++it) if (it->k == k) { used[c] -= it->size; sim[c].erase(it); break; } };
        for (int i = 0; i < steps; i++) {
            now += g() % 3;
            for (int k = 0; k < keys; k++) if (size[k] && exp[k] >= 0 && exp[k] <= now) { drop(k); size[k] = 0; }
            cur.expire(now);
            int k = g() % keys, op = g() % 10;
            if (op >= 8) { cur.erase(k); drop(k); size[k] = 0; continue; }
            if (op < 5) {                                    // read
                LruCurve::Distance d; bool live = cur.distance(k, d);
                if (live != (size[k] > 0)) bad++;
                for (size_t c = 0; c < cap.size(); c++) {
                    bool hit = false; for (auto& x : sim[c]) if (x.k == k) { hit = true; break; }
                    checks++; bad += hit != (live && d.peak <= cap[c]); naiveBad += hit != (live && d.now <= cap[c]);
                }
                if (!live) continue;
            } else { size[k] = 1 + g() % mx; exp[k] = g() % 3 ? -1 : now + 1 + g() % 50; }
            cur.touch(k, size[k], exp[k]);
            for (size_t c = 0; c < cap.size(); c++) {
                for (auto it = sim[c].begin(); it != sim[c].end(); ++it) if (it->k == k) { used[c] -= it->size; sim[c].erase(it); break; }
                sim[c].push_front({k, size[k]}); used[c] += size[k];
                while (used[c] > cap[c]) { used[c] -= sim[c].back().size; sim[c].pop_back(); }
            }
        }
        compactions += cur.compactions();
    }
    printf("selftest: %d random workloads, %lld checks, %lld compactions | mismatches: correct method=%lld, naive method=%lld\n", trials, checks, compactions, bad, naiveBad);
    return bad ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[1], "--selftest")) return selftest(argc >= 3 ? atoi(argv[2]) : 3000);
    if (argc < 2) {
        fprintf(stderr, "usage: redis_sizer MONITOR.log [--sizes 8,16,32 (MiB)] [--baseline MiB] [--target PCT]\n"
                        "                   [--warmup SECONDS] [--html report.html]\n       redis_sizer --selftest [N]\n");
        return 2;
    }
    Sizer z; double baseMB = 1.0, target = -1; string html; vector<double> sizes;
    for (int i = 2; i + 1 < argc; i += 2) {
        string f = argv[i], v = argv[i + 1];
        if (f == "--sizes") for (char* p = strtok(&v[0], ","); p; p = strtok(NULL, ",")) sizes.push_back(atof(p));
        else if (f == "--baseline") baseMB = atof(v.c_str());
        else if (f == "--target") target = atof(v.c_str());
        else if (f == "--warmup") z.warmupMs = llround(1000 * atof(v.c_str()));
        else if (f == "--html") html = v;
        else { fprintf(stderr, "unknown option %s\n", f.c_str()); return 2; }
    }
    std::ifstream in(argv[1]); if (!in) { perror(argv[1]); return 1; }
    string line, db; vector<string> args; ll now;
    while (std::getline(in, line)) if (parseMonitor(line, now, db, args)) z.command(now, db, args);
    if (!z.reads) { fprintf(stderr, "no reads found after warm-up\n"); return 1; }
    ll top = z.peakHist.empty() ? 1 : z.peakHist.rbegin()->first * 1024;
    double maxMB = baseMB + top / 1048576.0;
    if (sizes.empty()) for (int i = 1; i <= 10; i++) sizes.push_back(baseMB + (maxMB - baseMB) * i / 10);
    printf("commands=%lld reads=%lld writes=%lld deletes=%lld expiries=%lld\n", z.commands, z.reads, z.writes, z.deletes, z.expired);
    printf("reads of keys not live (never written here, deleted or expired): %.2f%% - misses at any size\n", 100.0 * (z.reads - z.liveReads) / z.reads);
    printf("live data at end of log: %zu keys, estimated %.2f MiB above baseline\n", z.curve.live(), z.curve.liveBytes() / 1048576.0);
    for (auto& u : z.unsupported) printf("WARNING: ignored unsupported command %s x%lld\n", u.first.c_str(), u.second);
    printf("\n maxmemory_MiB   predicted_hit%%   naive_method%%\n");
    for (double m : sizes) {
        double b = (m - baseMB) * 1048576;
        printf(" %13.2f   %14.2f   %13.2f%s\n", m, rate(z.peakHist, b, z.reads), rate(z.nowHist, b, z.reads), b < z.largest ? "   (below one item: unreliable)" : "");
    }
    if (target >= 0) {
        ll p = needed(z.peakHist, target, z.reads), q = needed(z.nowHist, target, z.reads);
        if (p < 0) printf("\n%.1f%% is not reachable at any size (maximum %.2f%%)\n", target, 100.0 * z.liveReads / z.reads);
        else printf("\nfor a %.1f%% hit rate set maxmemory to at least %.2f MiB (naive method would say %.2f MiB)\n", target, baseMB + p / 1048576.0, baseMB + q / 1048576.0);
    }
    if (!html.empty()) { writeHtml(html, z, baseMB, maxMB); printf("\nreport written to %s\n", html.c_str()); }
}
