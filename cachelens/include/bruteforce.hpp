// bruteforce.hpp - research validation: one real LRU cache per capacity, replayed next to the one-pass answer.
#pragma once
#include <chrono>
#include <list>
#include <random>
#include "analysis.hpp"

namespace cl {

// A plain byte-capacity LRU cache: move to front on use, evict from the back until it fits.
struct LruSim {
    ll cap, used = 0;
    std::list<std::pair<uint64_t, ll>> q;
    std::unordered_map<uint64_t, std::list<std::pair<uint64_t, ll>>::iterator> at;
    explicit LruSim(ll c) : cap(c) {}
    bool has(uint64_t k) const { return at.count(k) > 0; }
    void erase(uint64_t k) { auto it = at.find(k); if (it == at.end()) return; used -= it->second->second; q.erase(it->second); at.erase(it); }
    void put(uint64_t k, ll s) {
        erase(k); q.push_front({k, s}); at[k] = q.begin(); used += s;
        while (used > cap) erase(q.back().first);
    }
    void clear() { q.clear(); at.clear(); used = 0; }
};

struct CapResult {
    ll cap = 0;
    ll hitsTruth = 0, hitsPeak = 0, hitsNow = 0;     // out of `checks` reads of live keys
    ll badPeak = 0, badNow = 0;                      // reads where the method disagrees with the real cache
    ll nowOverstates = 0;                            // shortcut said hit, real cache missed
    bool belowLargest = false;                       // capacity smaller than the largest item: outside assumption A4
};

class Validator : public Model::Observer {
public:
    std::vector<CapResult> r;
    ll liveReads = 0, allReads = 0;

    explicit Validator(const std::vector<ll>& caps, ll largestHint = 0) {
        for (ll c : caps) { sims_.emplace_back(c); CapResult x; x.cap = c; x.belowLargest = c < largestHint; r.push_back(x); }
    }
    void read(bool, bool live, ll peak, ll now) override {
        ++allReads;
        if (!live) return;
        ++liveReads;
        // the key arrives in hit() right after; the comparison happens there
        pendingPeak_ = peak; pendingNow_ = now; havePending_ = true;
    }
    void hit(uint64_t key) override {
        if (!havePending_) return;
        havePending_ = false;
        for (size_t i = 0; i < sims_.size(); i++) {
            bool truth = sims_[i].has(key), p = pendingPeak_ <= sims_[i].cap, n = pendingNow_ <= sims_[i].cap;
            CapResult& c = r[i];
            c.hitsTruth += truth; c.hitsPeak += p; c.hitsNow += n;
            c.badPeak += p != truth; c.badNow += n != truth; c.nowOverstates += n && !truth;
        }
    }
    void put(uint64_t key, ll size, Model::Put) override { for (auto& s : sims_) s.put(key, size); }
    void remove(uint64_t key, ll, Model::Why) override { for (auto& s : sims_) s.erase(key); }
    void clear() override { for (auto& s : sims_) s.clear(); }
    size_t caps() const { return sims_.size(); }
private:
    std::vector<LruSim> sims_;
    ll pendingPeak_ = 0, pendingNow_ = 0; bool havePending_ = false;
};

struct SelfTestResult { ll workloads = 0, checks = 0, badPeak = 0, badNow = 0, compactions = 0; };

// Random workloads with deletes, expiry, size changes, NX/XX/KEEPTTL and flushes, on a deliberately tiny
// engine (forces compaction) against one real LRU cache per capacity.
inline SelfTestResult selfTest(int trials, unsigned seed = 99) {
    std::mt19937 g(seed);
    SelfTestResult out;
    for (int t = 0; t < trials; t++) {
        int keys = 2 + g() % 40, steps = 100 + g() % 900; ll mx = 1 + g() % 12;
        std::vector<ll> caps; for (ll c = mx + 2; c <= (mx + 2) * keys; c += 1 + c / 16) caps.push_back(c);   // >= largest item (assumption A4)
        Validator v(caps);
        Model::Config cfg; cfg.minSlots = 2; cfg.sizes.overhead = (t % 3 == 0) ? 1 : 0; cfg.fillOnMiss = t % 2 == 0;
        Model m(cfg, &v);
        ll now = 0;
        for (int i = 0; i < steps; i++) {
            now += g() % 3000;                                   // ms
            Event e; e.ts = now; e.key = 1 + g() % keys; int op = g() % 20;
            e.klen = 1; e.vlen = 1 + g() % mx;
            if (op < 9) { e.op = Op::Read; e.vlen = (g() % 4 == 0) ? e.vlen : 0; }
            else if (op < 14) { e.op = Op::Write; e.expireAt = g() % 3 ? NEVER : now + 1000 * (1 + g() % 50); e.flags = g() % 6 == 0 ? F_NX : g() % 6 == 0 ? F_XX : g() % 6 == 0 ? F_KEEPTTL : 0; }
            else if (op < 17) e.op = Op::Delete;
            else if (op < 19) { e.op = Op::SetTtl; e.expireAt = g() % 2 ? NEVER : now + 1000 * (1 + g() % 30); }
            else if (g() % 8 == 0) e.op = Op::Flush;
            else e.op = Op::Tick;
            m.apply(e);
        }
        out.compactions += m.curve.compactions();
        ++out.workloads;
        for (auto& c : v.r) { out.checks += v.liveReads; out.badPeak += c.badPeak; out.badNow += c.badNow; }
    }
    return out;
}

}  // namespace cl
