// report.hpp - text, JSON and HTML output.
#pragma once
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "analysis.hpp"
#include "bruteforce.hpp"

namespace cl {

static const char* VERSION = "0.1.0";

struct ValidationOut {
    std::string label;
    std::vector<CapResult> caps;
    ll events = 0, liveReads = 0, allReads = 0;
    double secOnePass = 0, secWithBrute = 0;
    bool truncated = false;
};

struct Report {
    std::string mode;                          // analyze | compare | validate
    std::vector<Workload> ws;
    std::vector<ll> grid;                      // tested capacities (bytes of cache, without baseline)
    double target = 95;
    ll baseline = 0;
    bool haveTarget = false;
    ValidationOut val; bool haveVal = false;
};

// ---------- small helpers ----------
static inline std::string jstr(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"') o += "\\\""; else if (c == '\\') o += "\\\\"; else if (c == '\n') o += "\\n";
        else if (c == '<') o += "\\u003c"; else if (c == '>') o += "\\u003e"; else if (c == '&') o += "\\u0026";
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o + "\"";
}
static inline std::string jnum(double v) { char b[40]; if (!std::isfinite(v)) return "null"; snprintf(b, sizeof b, "%.6g", v); return b; }
static inline std::string jint(ll v) { return std::to_string(v); }
static inline std::string jopt(ll v) { return v < 0 ? "null" : std::to_string(v); }

// dense log-spaced capacities for drawing curves
static inline std::vector<ll> curveCaps(ll lo, ll hi, int n = 700) {
    std::vector<ll> c; lo = std::max<ll>(lo, 1); if (hi <= lo) hi = lo * 2;
    for (int i = 0; i <= n; i++) { ll v = (ll)std::llround(lo * std::pow((double)hi / lo, (double)i / n)); if (c.empty() || v > c.back()) c.push_back(v); }
    return c;
}

struct Range { ll lo, hi; };
static inline Range plotRange(const std::vector<Workload>& ws) {
    ll lo = 0, hi = 0;
    for (auto& w : ws) { lo = lo ? std::min(lo, std::max<ll>(w.largest, 1)) : std::max<ll>(w.largest, 1); hi = std::max(hi, w.maxDistance()); }
    return {lo, (ll)(hi * 1.03) + 1};
}

// ---------- JSON (also embedded in the HTML dashboard) ----------
static inline std::string toJson(const Report& R) {
    std::ostringstream o;
    Range pr = plotRange(R.ws);
    auto caps = curveCaps(pr.lo, pr.hi);
    o << "{\"tool\":\"cachelens\",\"version\":" << jstr(VERSION) << ",\"mode\":" << jstr(R.mode)
      << ",\"target\":" << (R.haveTarget ? jnum(R.target) : "null") << ",\"baseline\":" << jint(R.baseline) << ",\"grid\":[";
    for (size_t i = 0; i < R.grid.size(); i++) o << (i ? "," : "") << R.grid[i];
    o << "],\"curveCaps\":[";
    for (size_t i = 0; i < caps.size(); i++) o << (i ? "," : "") << caps[i];
    o << "],\"workloads\":[";
    for (size_t k = 0; k < R.ws.size(); k++) {
        const Workload& w = R.ws[k];
        o << (k ? "," : "") << "{\"label\":" << jstr(w.label) << ",\"format\":" << jstr(w.format) << ",\"sizeModel\":" << jstr(w.sizeModel)
          << ",\"stats\":{\"events\":" << w.events << ",\"reads\":" << w.reads << ",\"liveReads\":" << w.liveReads << ",\"writes\":" << w.writes
          << ",\"deletes\":" << w.deletes << ",\"expired\":" << w.expired << ",\"flushes\":" << w.flushes << ",\"largest\":" << w.largest
          << ",\"maxLiveBytes\":" << w.maxLiveBytes << ",\"maxLiveItems\":" << w.maxLiveItems << ",\"finalLiveBytes\":" << w.finalLiveBytes
          << ",\"finalLiveItems\":" << w.finalLiveItems << ",\"affectedReads\":" << w.affected << ",\"spanSeconds\":" << jnum(w.spanSeconds)
          << ",\"seconds\":" << jnum(w.seconds) << ",\"maxReachable\":" << jnum(w.maxReachable()) << ",\"fillOnMiss\":" << (w.fillOnMiss ? "true" : "false") << "}";
        o << ",\"curve\":{\"peak\":[";
        for (size_t i = 0; i < caps.size(); i++) o << (i ? "," : "") << jnum(w.hit(caps[i]));
        o << "],\"now\":[";
        for (size_t i = 0; i < caps.size(); i++) o << (i ? "," : "") << jnum(w.naive(caps[i]));
        o << "]},\"table\":[";
        for (size_t i = 0; i < R.grid.size(); i++)
            o << (i ? "," : "") << "{\"cap\":" << R.grid[i] << ",\"peak\":" << jnum(w.hit(R.grid[i])) << ",\"now\":" << jnum(w.naive(R.grid[i])) << "}";
        o << "]";
        Gap g = impact(w, pr.lo, pr.hi);
        o << ",\"gap\":{\"maxPts\":" << jnum(g.maxPts) << ",\"atCap\":" << g.atCap << ",\"peakHit\":" << jnum(g.peakHit) << ",\"nowHit\":" << jnum(g.nowHit)
          << ",\"affectedPct\":" << jnum(g.affectedPct) << "}";
        if (R.haveTarget) {
            ll p = w.needed(R.target), n = w.needed(R.target, true), tested = -1;
            for (ll c : R.grid) if (w.hit(c) >= R.target) { tested = c; break; }
            o << ",\"rec\":{\"target\":" << jnum(R.target) << ",\"reachable\":" << (p >= 0 ? "true" : "false") << ",\"exact\":" << jopt(p) << ",\"shortcut\":" << jopt(n)
              << ",\"tested\":" << jopt(tested) << ",\"hitIfShortcutSized\":" << (n >= 0 ? jnum(w.hit(n)) : "null") << "}";
        }
        const GenStats& s = w.gen;
        o << ",\"gen\":{\"ended\":" << s.ended() << ",\"endedUnread\":" << s.endedUnread() << ",\"endedBytes\":" << s.endedBytes()
          << ",\"endedUnreadBytes\":" << s.endedUnreadBytes() << ",\"total\":" << s.total() << ",\"alive\":" << (s.aliveN[0] + s.aliveN[1]) << "}";
        o << "}";
    }
    o << "]";
    if (R.haveVal) {
        const ValidationOut& v = R.val;
        o << ",\"validation\":{\"label\":" << jstr(v.label) << ",\"events\":" << v.events << ",\"liveReads\":" << v.liveReads << ",\"allReads\":" << v.allReads
          << ",\"secOnePass\":" << jnum(v.secOnePass) << ",\"secWithBrute\":" << jnum(v.secWithBrute) << ",\"truncated\":" << (v.truncated ? "true" : "false") << ",\"caps\":[";
        for (size_t i = 0; i < v.caps.size(); i++) {
            const CapResult& c = v.caps[i];
            o << (i ? "," : "") << "{\"cap\":" << c.cap << ",\"truth\":" << jnum(v.liveReads ? 100.0 * c.hitsTruth / v.allReads : 0)
              << ",\"peak\":" << jnum(v.liveReads ? 100.0 * c.hitsPeak / v.allReads : 0) << ",\"now\":" << jnum(v.liveReads ? 100.0 * c.hitsNow / v.allReads : 0)
              << ",\"badPeak\":" << c.badPeak << ",\"badNow\":" << c.badNow << ",\"nowOverstates\":" << c.nowOverstates << ",\"belowLargest\":" << (c.belowLargest ? "true" : "false") << "}";
        }
        o << "]}";
    }
    o << "}";
    return o.str();
}

// ---------- text ----------
static inline void printWorkloadHeader(const Workload& w) {
    printf("workload: %s  (%s format, %s events in %.1f s of log time, analysed in %.2f s)\n", w.label.c_str(), w.format.c_str(), fmtCount(w.events).c_str(), w.spanSeconds, w.seconds);
    printf("  reads %s | writes %s | deletes %s | expiries %s%s\n", fmtCount(w.reads).c_str(), fmtCount(w.writes).c_str(), fmtCount(w.deletes).c_str(), fmtCount(w.expired).c_str(),
           w.flushes ? (" | flushes " + fmtCount(w.flushes)).c_str() : "");
    printf("  reads of keys that were not live (never written here, deleted or expired): %.2f%%  -> these miss at any size; best possible hit rate %.2f%%\n",
           w.reads ? 100.0 * (w.reads - w.liveReads) / w.reads : 0.0, w.maxReachable());
    printf("  live data: up to %s keys / %s; %s keys / %s at the end of the log\n", fmtCount((ll)w.maxLiveItems).c_str(), fmtBytes((double)w.maxLiveBytes).c_str(),
           fmtCount((ll)w.finalLiveItems).c_str(), fmtBytes((double)w.finalLiveBytes).c_str());
    printf("  item size model: %s\n", w.sizeModel.c_str());
    for (auto& u : w.unsupported) printf("  WARNING: ignored unsupported command/op '%s' x%s\n", u.first.c_str(), fmtCount(u.second).c_str());
    if (w.linesSkipped) printf("  note: %s lines could not be parsed and were skipped\n", fmtCount(w.linesSkipped).c_str());
}

static inline void printAnalyze(const Report& R) {
    const Workload& w = R.ws[0];
    printf("CacheLens %s\n\n", VERSION);
    printWorkloadHeader(w);
    printf("\n1. Hit rate at every cache size (exact byte-capacity LRU, one pass)\n\n");
    printf("   %12s  %12s  %14s  %12s\n", R.baseline ? "memory" : "capacity", "hit rate", "shortcut says", "overstated by");
    for (ll c : R.grid) {
        double p = w.hit(c), n = w.naive(c);
        printf("   %12s  %11.2f%%  %13.2f%%  %9.2f pts%s\n", fmtBytes((double)(c + R.baseline)).c_str(), p, n, n - p, c < w.largest ? "   (below one item: unreliable)" : "");
    }
    Range pr = plotRange(R.ws); Gap g = impact(w, pr.lo, pr.hi);
    printf("\n2. What deletes and expiry do to the estimate\n\n");
    if (w.deletes + w.expired == 0) printf("   No live key was deleted or expired in this log, so the two methods agree.\n");
    else {
        printf("   %s deletes and %s expiries. The usual shortcut (distance measured now) ignores that a deleted or\n", fmtCount(w.deletes).c_str(), fmtCount(w.expired).c_str());
        printf("   expired item already pushed others out. For %.2f%% of reads it gives a different distance than the exact\n", g.affectedPct);
        printf("   method; at worst it overstates the hit rate by %.2f points (at %s: really %.2f%%, shortcut %.2f%%).\n", g.maxPts, fmtBytes((double)(g.atCap + R.baseline)).c_str(), g.peakHit, g.nowHit);
    }
    const GenStats& s = w.gen;
    if (s.ended()) {
        printf("   Objects written and then deleted, expired or overwritten: %s; %.1f%% of them (%.1f%% of the bytes) were never read.\n",
               fmtCount(s.ended()).c_str(), 100.0 * s.endedUnread() / s.ended(), s.endedBytes() ? 100.0 * s.endedUnreadBytes() / s.endedBytes() : 0.0);
    }
    if (R.haveTarget) {
        ll p = w.needed(R.target), n = w.needed(R.target, true), tested = -1;
        for (ll c : R.grid) if (w.hit(c) >= R.target) { tested = c; break; }
        printf("\n3. Memory recommendation for a %.1f%% hit rate\n\n", R.target);
        if (p < 0) printf("   Not reachable at any size: the best possible hit rate for this workload is %.2f%%.\n", w.maxReachable());
        else {
            printf("   Smallest size that reaches it:        %s\n", fmtBytes((double)(p + R.baseline)).c_str());
            if (tested >= 0) printf("   Smallest tested size on the table:    %s\n", fmtBytes((double)(tested + R.baseline)).c_str());
            else printf("   No size on the table reaches it; the largest tested size is too small.\n");
            if (n >= 0 && n < p) printf("   The shortcut would say:               %s  -> that size really gives %.2f%%, not %.1f%%\n", fmtBytes((double)(n + R.baseline)).c_str(), w.hit(n), R.target);
            else if (n >= 0) printf("   The shortcut would say:               %s (same)\n", fmtBytes((double)(n + R.baseline)).c_str());
        }
    }
}

static inline void printCompare(const Report& R) {
    const Workload &a = R.ws[0], &b = R.ws[1];
    printf("CacheLens %s - workload comparison\n\n", VERSION);
    printWorkloadHeader(a); printf("\n"); printWorkloadHeader(b);
    printf("\nHit rate at each cache size\n\n   %12s  %14s  %14s  %10s\n", R.baseline ? "memory" : "capacity", a.label.substr(0, 14).c_str(), b.label.substr(0, 14).c_str(), "B minus A");
    for (ll c : R.grid) printf("   %12s  %13.2f%%  %13.2f%%  %+8.2f pts\n", fmtBytes((double)(c + R.baseline)).c_str(), a.hit(c), b.hit(c), b.hit(c) - a.hit(c));
    if (R.haveTarget) {
        ll pa = a.needed(R.target), pb = b.needed(R.target);
        printf("\nMemory needed for a %.1f%% hit rate\n\n", R.target);
        auto line = [&](const Workload& w, ll p) {
            if (p < 0) printf("   %-24s not reachable (best possible %.2f%%)\n", w.label.c_str(), w.maxReachable());
            else printf("   %-24s %s\n", w.label.c_str(), fmtBytes((double)(p + R.baseline)).c_str());
        };
        line(a, pa); line(b, pb);
        if (pa >= 0 && pb >= 0) {
            double d = (double)(pb - pa);
            printf("   -> %s needs %s %s (%+.0f%%)\n", b.label.c_str(), fmtBytes(std::fabs(d)).c_str(), d >= 0 ? "more" : "less", pa ? 100.0 * d / pa : 0.0);
        } else if (pa >= 0 || pb >= 0)
            printf("   -> only %s can reach %.1f%%\n", (pa >= 0 ? a.label : b.label).c_str(), R.target);
    }
}

static inline void printValidate(const Report& R) {
    const ValidationOut& v = R.val;
    printf("CacheLens %s - research validation\n\n", VERSION);
    printf("workload: %s  (%s events%s, %s reads, %s of them of live keys)\n", v.label.c_str(), fmtCount(v.events).c_str(), v.truncated ? ", truncated by --max-events" : "",
           fmtCount(v.allReads).c_str(), fmtCount(v.liveReads).c_str());
    printf("brute force = one real LRU cache simulated per capacity; shortcut = distance measured now; peak = this method\n\n");
    printf("   %12s  %10s  %10s  %10s  %14s  %14s\n", "capacity", "brute", "peak", "shortcut", "peak wrong", "shortcut wrong");
    ll badP = 0, badN = 0, checks = 0, over = 0;
    for (auto& c : v.caps) {
        double d = v.allReads ? 100.0 / v.allReads : 0;
        printf("   %12s  %9.3f%%  %9.3f%%  %9.3f%%  %14s  %14s%s\n", fmtBytes((double)c.cap).c_str(), c.hitsTruth * d, c.hitsPeak * d, c.hitsNow * d,
               fmtCount(c.badPeak).c_str(), fmtCount(c.badNow).c_str(), c.belowLargest ? "  (below largest item: outside the model)" : "");
        if (!c.belowLargest) { badP += c.badPeak; badN += c.badNow; over += c.nowOverstates; checks += v.liveReads; }
    }
    printf("\n   comparisons: %s | peak distance wrong: %s | shortcut wrong: %s (%s of them said hit where the real cache missed)\n",
           fmtCount(checks).c_str(), fmtCount(badP).c_str(), fmtCount(badN).c_str(), fmtCount(over).c_str());
    double brute = std::max(0.0, v.secWithBrute - v.secOnePass);   // engine + brute force, minus engine alone
    printf("   time: the one pass that covers every size %.2f s | the %zu brute-force caches %.2f s (%.1fx the one pass; grows with the number of sizes)\n", v.secOnePass, v.caps.size(), brute, v.secOnePass > 0 ? brute / v.secOnePass : 0.0);
    printf("   %s\n", badP == 0 ? "RESULT: peak distance matches the brute-force simulation on every read at every capacity tested." : "RESULT: MISMATCH - peak distance disagrees with the brute-force simulation.");
}

}  // namespace cl
