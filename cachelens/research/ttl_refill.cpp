// How much does assumption A3 matter?
// An application refills a missed key. Does the refill keep the old expiry time (A3 holds)
// or start a new TTL (A3 broken: expiry now depends on the cache size)?
// The prediction only ever sees the log of an unlimited server, as redis_sizer does.
#include <cmath>
#include <cstdio>
#include <list>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>
#include "../include/lru_curve.hpp"
using ll = long long;

struct Sim {                                             // one real LRU cache; expiry frees at once
    struct E { int key; ll exp; };
    size_t cap;                                          // in items (all items are 100 bytes)
    std::list<E> q;
    std::unordered_map<int, std::list<E>::iterator> at;
    std::set<std::pair<ll, int>> timers;
    void erase(int k) {
        auto it = at.find(k); if (it == at.end()) return;
        timers.erase({it->second->exp, k}); q.erase(it->second); at.erase(it);
    }
    void expire(ll now) { while (!timers.empty() && timers.begin()->first <= now) erase(timers.begin()->second); }
    void put(int k, ll exp) {
        erase(k); q.push_front({k, exp}); at[k] = q.begin(); timers.insert({exp, k});
        if (q.size() > cap) erase(q.back().key);
    }
};

int main() {
    const int KEYS = 20000, N = 1000000;
    std::vector<double> w(KEYS); for (int i = 0; i < KEYS; i++) w[i] = std::pow(i + 1.0, -0.8);
    const std::vector<int> caps = {500, 1000, 2000, 4000, 6000, 8000, 12000, 16000};
    printf("TTL_s refill       | mean |error| of predicted hit rate (points) | largest\n");
    for (ll ttl : {30, 120, 600}) for (int reset = 0; reset < 2; reset++) {
        std::mt19937 g(3); std::discrete_distribution<int> zipf(w.begin(), w.end());
        LruCurve curve;                                  // sees the unlimited server only
        std::vector<ll> db(KEYS, -1);                    // expiry on the unlimited server
        std::vector<Sim> sims(caps.size()); for (size_t c = 0; c < caps.size(); c++) sims[c].cap = caps[c];
        std::vector<ll> truth(caps.size(), 0), pred(caps.size(), 0); ll reads = 0;
        for (int i = 0; i < N; i++) {
            ll now = i;                                  // milliseconds: 1000 requests per second
            int k = zipf(g);
            curve.expire(now);
            reads++;
            bool live = db[k] > now;
            LruCurve::Distance d;
            if (live && curve.distance(k, d)) {
                for (size_t c = 0; c < caps.size(); c++) pred[c] += d.peak <= 100LL * caps[c];
                curve.touch(k, 100, db[k]);
            } else { db[k] = now + 1000 * ttl; curve.touch(k, 100, db[k]); }   // unlimited server: miss, SET
            for (size_t c = 0; c < caps.size(); c++) {
                sims[c].expire(now);
                bool hit = sims[c].at.count(k) > 0;
                truth[c] += hit;
                ll exp = hit ? sims[c].at[k]->exp : reset ? now + 1000 * ttl : db[k];
                sims[c].put(k, exp);
            }
        }
        double sum = 0, worst = 0;
        for (size_t c = 0; c < caps.size(); c++) {
            double e = 100.0 * std::fabs((double)(pred[c] - truth[c])) / reads;
            sum += e; worst = std::max(worst, e);
        }
        printf("%5lld %-12s | %41.4f | %.4f\n", ttl, reset ? "new TTL" : "same expiry", sum / caps.size(), worst);
    }
}
