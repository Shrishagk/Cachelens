// Cost of the one-pass structure vs. the exact alternative (one LRU simulation per cache size).
//   ./bench LIVE_KEYS MODE        MODE = curve | sim1 | sim20
// Mix: 85% read, 10% write with a new size, 5% delete (the key returns on its next use).
// A tenth of writes carry an expiry time. Keys are uniform, the worst case for locality.
// The memory figures assume Linux (ru_maxrss in KiB).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <random>
#include <set>
#include <string>
#include <sys/resource.h>
#include <unordered_map>
#include <vector>
#include "../include/lru_curve.hpp"
using ll = long long;

struct Sim {                                             // one ordinary byte-capacity LRU cache
    struct E { uint64_t key; ll size, exp; };
    ll cap, used = 0;
    std::list<E> q;
    std::unordered_map<uint64_t, std::list<E>::iterator> at;
    std::set<std::pair<ll, uint64_t>> timers;
    void erase(uint64_t k) {
        auto it = at.find(k); if (it == at.end()) return;
        used -= it->second->size; if (it->second->exp >= 0) timers.erase({it->second->exp, k});
        q.erase(it->second); at.erase(it);
    }
    void put(uint64_t k, ll s, ll e) {
        erase(k); q.push_front({k, s, e}); at[k] = q.begin(); used += s; if (e >= 0) timers.insert({e, k});
        while (used > cap) erase(q.back().key);
    }
    void expire(ll now) { while (!timers.empty() && timers.begin()->first <= now) erase(timers.begin()->second); }
};

static long peakKB() { rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_maxrss; }

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: bench LIVE_KEYS curve|sim1|sim20\n"); return 2; }
    const ll L = atoll(argv[1]), OPS = 2000000;
    int K = !strcmp(argv[2], "sim1") ? 1 : !strcmp(argv[2], "sim20") ? 20 : 0;
    std::mt19937_64 g(5);
    struct Db { ll size, exp; };
    std::vector<Db> db(L);                               // size 0 = deleted
    long before = peakKB();
    LruCurve curve;
    std::vector<Sim> sims(K);
    for (int i = 0; i < K; i++) sims[i].cap = (ll)(600.0 * L * (i + 1) / K);   // up to ~all live bytes
    auto put = [&](uint64_t k, ll now) {
        (void)now;
        if (K) for (auto& s : sims) s.put(k, db[k].size, db[k].exp); else curve.touch(k, db[k].size, db[k].exp);
    };
    for (ll k = 0; k < L; k++) { db[k] = {100 + (ll)(g() % 1000), -1}; put(k, 0); }
    ll sink = 0;
    auto start = std::chrono::steady_clock::now();
    for (ll i = 0; i < OPS; i++) {
        ll now = i;
        if (K) for (auto& s : sims) s.expire(now); else curve.expire(now);
        uint64_t k = g() % L; int dice = g() % 100;
        if (db[k].exp >= 0 && db[k].exp <= now) db[k] = {0, -1};
        if (dice < 85) {
            if (!db[k].size) { db[k] = {100 + (ll)(g() % 1000), -1}; put(k, now); continue; }
            if (K) for (auto& s : sims) sink += s.at.count(k);
            else { LruCurve::Distance d; if (curve.distance(k, d)) sink += d.peak; }
            put(k, now);
        } else if (dice < 95) {
            db[k] = {100 + (ll)(g() % 1000), g() % 10 ? -1 : now + 1 + (ll)(g() % (2 * L))}; put(k, now);
        } else {
            db[k] = {0, -1};
            if (K) for (auto& s : sims) s.erase(k); else curve.erase(k);
        }
    }
    double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / OPS;
    size_t live = K ? sims.back().at.size() : curve.live();
    printf("%-6s live_keys=%-8zu ns_per_op=%-8.0f peak_extra_MB=%-8.1f bytes_per_live_key=%.0f%s\n", argv[2], live, ns,
           (peakKB() - before) / 1024.0, (peakKB() - before) * 1024.0 / L, sink == 42 ? " " : "");
}
