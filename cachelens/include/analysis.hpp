// analysis.hpp - from model callbacks to hit-rate curves, recommendations and impact numbers.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>
#include "model.hpp"

namespace cl {

// ---------- distances kept in a histogram, rounded UP to 16 significant bits ----------
// Below 65,536 bytes they are exact; above, the capacity axis has a resolution of 0.0015%.
// Rounding up means a prediction can only be a hair pessimistic, never optimistic.
struct Hist {
    std::map<ll, ll> m;
    static ll up(ll d) {
        if (d < 65536) return d;
        int shift = 63 - __builtin_clzll((unsigned long long)d) - 16;
        return ((d + (1LL << shift) - 1) >> shift) << shift;
    }
    void add(ll d) { ++m[up(d)]; }
};

// Cumulative form for fast queries.
struct Cum {
    std::vector<ll> bound, cum;
    void build(const Hist& h) {
        ll c = 0;
        for (auto& p : h.m) { bound.push_back(p.first); c += p.second; cum.push_back(c); }
    }
    ll hitsAt(ll cap) const {                       // reads with (rounded) distance <= cap
        size_t i = std::upper_bound(bound.begin(), bound.end(), cap) - bound.begin();
        return i ? cum[i - 1] : 0;
    }
    ll maxBound() const { return bound.empty() ? 0 : bound.back(); }
};

struct GenStats {                                   // what happened to written objects
    // [reason][0 = never read while live, 1 = read at least once]; reasons: Delete, Expire, Replace, Flush
    ll n[4][2] = {}, bytes[4][2] = {};
    ll aliveN[2] = {}, aliveBytes[2] = {};
    ll total() const { ll t = 0; for (auto& r : n) t += r[0] + r[1]; return t + aliveN[0] + aliveN[1]; }
    ll ended() const { ll t = 0; for (auto& r : n) t += r[0] + r[1]; return t; }
    ll endedUnread() const { ll t = 0; for (auto& r : n) t += r[0]; return t; }
    ll endedBytes() const { ll t = 0; for (auto& r : bytes) t += r[0] + r[1]; return t; }
    ll endedUnreadBytes() const { ll t = 0; for (auto& r : bytes) t += r[0]; return t; }
};

class Analyzer : public Model::Observer {
public:
    Hist peak, now;
    ll affected = 0;                                // reads where deletes/expiry change the answer (peak > now)
    GenStats gs;

    void read(bool counted, bool live, ll p, ll n) override {
        if (!counted || !live) return;
        peak.add(p); now.add(n);
        if (p > n) ++affected;
    }
    void hit(uint64_t key) override { auto it = gen_.find(key); if (it != gen_.end()) it->second.read = true; }
    void put(uint64_t key, ll size, Model::Put how) override {
        if (how == Model::Put::Insert || how == Model::Put::Replace || how == Model::Put::Fill) gen_[key] = {size, false};
        else { auto it = gen_.find(key); if (it != gen_.end()) it->second.size = size; }
    }
    void remove(uint64_t key, ll size, Model::Why why) override {
        auto it = gen_.find(key);
        if (it == gen_.end()) return;
        int r = (int)why, rd = it->second.read ? 1 : 0;
        gs.n[r][rd]++; gs.bytes[r][rd] += size;
        gen_.erase(it);
    }
    void clear() override {
        for (auto& kv : gen_) { int rd = kv.second.read ? 1 : 0; gs.n[(int)Model::Why::Flush][rd]++; gs.bytes[(int)Model::Why::Flush][rd] += kv.second.size; }
        gen_.clear();
    }
    void finish() {
        for (auto& kv : gen_) { int rd = kv.second.read ? 1 : 0; gs.aliveN[rd]++; gs.aliveBytes[rd] += kv.second.size; }
        gen_.clear();
    }
private:
    struct Gen { ll size; bool read; };
    std::unordered_map<uint64_t, Gen> gen_;
};

// ---------- everything known about one analysed workload ----------
struct Workload {
    std::string label, format;
    ll events = 0, reads = 0, liveReads = 0, writes = 0, deletes = 0, expired = 0, flushes = 0, skipped = 0;
    ll largest = 0, maxLiveBytes = 0, finalLiveBytes = 0, baseline = 0;
    size_t maxLiveItems = 0, finalLiveItems = 0;
    ll affected = 0;
    double seconds = 0, spanSeconds = 0;
    GenStats gen;
    Cum peak, now;
    std::map<std::string, ll> unsupported;
    ll linesRead = 0, linesSkipped = 0, linesDropped = 0;
    bool fillOnMiss = false;
    std::string sizeModel;

    double hit(ll cap) const { return reads ? 100.0 * peak.hitsAt(cap) / reads : 0; }       // the exact answer
    double naive(ll cap) const { return reads ? 100.0 * now.hitsAt(cap) / reads : 0; }      // the shortcut
    double maxReachable() const { return reads ? 100.0 * liveReads / reads : 0; }
    // smallest capacity (bytes) whose hit rate is at least `target` percent; -1 if no capacity gets there
    ll needed(double target, bool shortcut = false) const {
        const Cum& c = shortcut ? now : peak;
        for (size_t i = 0; i < c.bound.size(); i++) if (reads && 100.0 * c.cum[i] / reads >= target) return c.bound[i];
        return -1;
    }
    ll maxDistance() const { return std::max(peak.maxBound(), now.maxBound()); }
};

inline Workload finishWorkload(const Model& m, Analyzer& a) {
    a.finish();
    Workload w;
    w.events = m.events; w.reads = m.reads; w.liveReads = m.liveReads; w.writes = m.writes; w.deletes = m.deletes;
    w.expired = m.expired; w.flushes = m.flushes; w.skipped = m.skipped; w.largest = m.largest;
    w.maxLiveBytes = m.maxLiveBytes; w.maxLiveItems = m.maxLiveItems;
    w.finalLiveBytes = m.curve.liveBytes(); w.finalLiveItems = m.curve.live();
    w.affected = a.affected; w.gen = a.gs;
    w.peak.build(a.peak); w.now.build(a.now);
    w.spanSeconds = m.start < 0 ? 0 : (m.clock - m.start) / 1000.0;
    w.fillOnMiss = m.cfg.fillOnMiss;
    return w;
}

// ---------- deletion / expiry impact ----------
struct Gap {
    double maxPts = 0; ll atCap = 0; double peakHit = 0, nowHit = 0;
    double affectedPct = 0;                           // % of counted reads whose answer the shortcut gets wrong at some capacity
};
inline Gap impact(const Workload& w, ll lo, ll hi) {
    Gap g; if (!w.reads) return g;
    g.affectedPct = 100.0 * w.affected / w.reads;
    if (hi <= lo) hi = lo + 1;
    for (int i = 0; i <= 400; i++) {
        ll cap = (ll)std::llround(lo * std::pow((double)hi / lo, i / 400.0));
        double d = w.naive(cap) - w.hit(cap);
        if (d > g.maxPts) { g.maxPts = d; g.atCap = cap; g.peakHit = w.hit(cap); g.nowHit = w.naive(cap); }
    }
    return g;
}

// ---------- capacity grids and units ----------
inline std::vector<ll> niceMemoryGrid(ll capLo, ll capHi, ll baseline, size_t maxPts = 16) {
    // round numbers in *memory* (capacity + baseline): ..., 1, 1.5, 2, 3, 4, 6, 8, 12, 16, ... x 2^k
    capLo = std::max<ll>(capLo, 1);
    if (capHi < capLo) capHi = capLo;
    std::vector<ll> pw, half;
    for (int k = 0; k < 61; k++) { pw.push_back(1LL << k); if (k >= 1) half.push_back(3LL << (k - 1)); }
    auto build = [&](bool both) {
        std::vector<ll> c = pw; if (both) c.insert(c.end(), half.begin(), half.end());
        std::sort(c.begin(), c.end());
        std::vector<ll> out;
        ll memLo = capLo + baseline, memHi = capHi + baseline;
        size_t i = 0; while (i < c.size() && c[i] - baseline < capLo) ++i;      // first value that is a usable capacity
        size_t j = i; while (j < c.size() && c[j] < memHi) ++j;                  // first value at or above the top
        for (size_t k = i; k <= j && k < c.size(); k++) out.push_back(c[k] - baseline);
        (void)memLo;
        return out;
    };
    auto g = build(true);
    if (g.size() > maxPts) g = build(false);
    while (g.size() > maxPts) { std::vector<ll> t; for (size_t i = 0; i < g.size(); i += 2) t.push_back(g[i]); if (t.back() != g.back()) t.push_back(g.back()); g = t; }
    return g;
}

inline bool parseBytes(const std::string& in, ll& out, ll bareUnit = 1LL << 20) {   // "512M" "1.5GiB" "64k" "4096" ; bare number = MiB
    char* end = nullptr; double v = strtod(in.c_str(), &end);
    if (end == in.c_str() || v < 0) return false;
    std::string u = lower(end);
    ll mul = bareUnit;
    if (!u.empty()) {
        char c = u[0];
        mul = c == 'k' ? 1LL << 10 : c == 'm' ? 1LL << 20 : c == 'g' ? 1LL << 30 : c == 't' ? 1LL << 40 : c == 'b' ? 1 : 0;
        if (!mul) return false;
    }
    out = (ll)std::llround(v * (double)mul);
    return true;
}

inline std::string fmtBytes(double b) {
    const char* u[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    int i = 0; while (std::fabs(b) >= 1024 && i < 4) { b /= 1024; ++i; }
    char buf[48];
    if (i == 0) snprintf(buf, sizeof buf, "%.0f %s", b, u[i]);
    else snprintf(buf, sizeof buf, std::fabs(b) >= 100 ? "%.0f %s" : std::fabs(b) >= 10 ? "%.1f %s" : "%.2f %s", b, u[i]);
    return buf;
}
inline std::string fmtCount(ll n) {
    std::string s = std::to_string(n < 0 ? -n : n), o;
    for (size_t i = 0; i < s.size(); i++) { if (i && (s.size() - i) % 3 == 0) o += ','; o += s[i]; }
    return (n < 0 ? "-" : "") + o;
}

}  // namespace cl
