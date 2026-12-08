// Exact all-capacity LRU analysis with variable sizes, deletes and TTL expiry.
//   truth : one real LRU cache simulated per capacity (ground truth)
//   drop  : stack distance = bytes currently at/above x; removed objects just vanish
//   hwm   : stack distance = highest value "bytes at/above x" reached since x's last use
// Build: g++ -O2 -std=c++17 -o lru_gap lru_gap.cpp
// Usage: ./lru_gap trace.csv      (Twitter cache-trace CSV: ts,key,ksize,vsize,client,op,ttl)
//        ./lru_gap --random 5000  (brute-force correctness check)
//        ./lru_gap --churn        (short-TTL stress workload)
//        ./lru_gap --sample       (spatial-sampling bias experiment)
// Assumes: every write is an upsert, expiry frees memory immediately, capacity >= largest object.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <queue>
#include <random>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
using namespace std;
typedef long long ll;

enum Kind { READ, WRITE, DEL };
struct Req { ll ts; int key; Kind kind; ll size; ll ttl; };   // size 0 = unknown (read only)

// Heart of the program: segment tree, range add + point query of historic maximum.
struct HistTree {
    int n; vector<ll> add, peak;          // peak = highest prefix of the pending adds
    explicit HistTree(int m) { n = 1; while (n < m) n *= 2; add.assign(2 * n, 0); peak.assign(2 * n, 0); }
    void apply(int v, ll a, ll p) { peak[v] = max(peak[v], add[v] + p); add[v] += a; }
    void push(int v) { apply(2 * v, add[v], peak[v]); apply(2 * v + 1, add[v], peak[v]); add[v] = peak[v] = 0; }
    void pushPath(int i) { int leaf = i + n; for (int h = 31 - __builtin_clz(n); h > 0; --h) push(leaf >> h); }
    void rangeAdd(int l, int r, ll d) {   // [l, r)
        if (l >= r || d == 0) return;
        pushPath(l); pushPath(r - 1);     // keep older tags below the new one
        ll p = max(d, 0LL);
        for (l += n, r += n; l < r; l /= 2, r /= 2) {
            if (l & 1) apply(l++, d, p);
            if (r & 1) apply(--r, d, p);
        }
    }
    ll historicMax(int i) { pushPath(i); return peak[i + n]; }
    void start(int i, ll v) { pushPath(i); add[i + n] = peak[i + n] = v; }
};

struct Fenwick {
    vector<ll> f; ll total = 0;
    explicit Fenwick(int n) : f(n + 1, 0) {}
    void update(int i, ll d) { total += d; for (++i; i < (int)f.size(); i += i & -i) f[i] += d; }
    ll fromPos(int i) const { ll s = 0; for (int j = i; j > 0; j -= j & -j) s += f[j]; return total - s; }
};

struct Lru {
    ll cap, used = 0; list<pair<int, ll>> q;
    unordered_map<int, list<pair<int, ll>>::iterator> at;
    explicit Lru(ll c) : cap(c) {}
    bool has(int k) const { return at.count(k) > 0; }
    void erase(int k) { auto it = at.find(k); if (it == at.end()) return; used -= it->second->second; q.erase(it->second); at.erase(it); }
    void put(int k, ll s) {
        erase(k); q.push_front({k, s}); at[k] = q.begin(); used += s;
        while (used > cap) { int victim = q.back().first; erase(victim); }
    }
};

struct Result { vector<ll> truth, drop, hwm; ll reads = 0, dels = 0, expiries = 0, disagreeHwm = 0, disagreeDrop = 0, checked = 0, dropUnder = 0; };

Result run(const vector<Req>& t, const vector<ll>& caps, int nkeys, bool useTtl) {
    int N = t.size(), C = caps.size();
    HistTree H(N); Fenwick F(N);
    vector<Lru> sim; for (ll c : caps) sim.emplace_back(c);
    vector<int> pos(nkeys, -1); vector<ll> sz(nkeys, 0), ver(nkeys, 0);
    priority_queue<tuple<ll, int, ll>, vector<tuple<ll, int, ll>>, greater<tuple<ll, int, ll>>> exp;
    Result R; R.truth.assign(C, 0); R.drop.assign(C, 0); R.hwm.assign(C, 0);

    auto remove = [&](int k) {
        int p = pos[k]; if (p < 0) return;
        H.rangeAdd(0, p, -sz[k]); F.update(p, -sz[k]); pos[k] = -1; sz[k] = 0; ver[k]++;
        for (auto& s : sim) s.erase(k);
    };
    for (int i = 0; i < N; i++) {
        const Req& r = t[i];
        while (!exp.empty() && get<0>(exp.top()) <= r.ts) {
            ll e; int k; ll v; tie(e, k, v) = exp.top(); exp.pop();
            if (ver[k] == v && pos[k] >= 0) { remove(k); R.expiries++; }
        }
        int k = r.key;
        if (r.kind == DEL) { if (pos[k] >= 0) R.dels++; remove(k); continue; }
        ll s = r.size ? r.size : sz[k];
        if (r.kind == READ) {
            R.reads++;
            if (pos[k] >= 0) {
                ll dHwm = H.historicMax(pos[k]), dDrop = F.fromPos(pos[k]);
                for (int c = 0; c < C; c++) {
                    bool tr = sim[c].has(k), a = dHwm <= caps[c], b = dDrop <= caps[c];
                    R.truth[c] += tr; R.hwm[c] += a; R.drop[c] += b;
                    R.disagreeHwm += a != tr; R.disagreeDrop += b != tr; R.checked++; R.dropUnder += tr && !b;
                }
            }
        }
        if (s == 0) continue;                    // nothing known to insert
        int p = pos[k];
        if (p >= 0) {                            // move to top, possibly with a new size
            H.rangeAdd(0, p, s - sz[k]); H.rangeAdd(p + 1, i, s);
            F.update(p, -sz[k]);
        } else H.rangeAdd(0, i, s);
        H.start(i, s); F.update(i, s); pos[k] = i; sz[k] = s;
        for (auto& q : sim) q.put(k, s);
        if (r.kind == WRITE) {                   // TTL belongs to the latest write
            ver[k]++;
            if (useTtl && r.ttl > 0) exp.push({r.ts + r.ttl, k, ver[k]});
        }
    }
    return R;
}

int maxKey(const vector<Req>& t) { int m = 0; for (auto& r : t) m = max(m, r.key); return m + 1; }

// 20 log-spaced capacities from 0.5% to 100% of the peak live (unexpired, undeleted) bytes
vector<ll> grid(const vector<Req>& t, int nkeys, ll maxObj) {
    vector<ll> sz(nkeys, 0), ver(nkeys, 0); ll live = 0, peak = 0;
    priority_queue<tuple<ll, int, ll>, vector<tuple<ll, int, ll>>, greater<tuple<ll, int, ll>>> exp;
    for (auto& r : t) {
        while (!exp.empty() && get<0>(exp.top()) <= r.ts) { ll e; int k; ll v; tie(e, k, v) = exp.top(); exp.pop(); if (ver[k] == v) { live -= sz[k]; sz[k] = 0; } }
        if (r.kind == DEL) { live -= sz[r.key]; sz[r.key] = 0; ver[r.key]++; }
        else if (r.size) { live += r.size - sz[r.key]; sz[r.key] = r.size;
            if (r.kind == WRITE) { ver[r.key]++; if (r.ttl > 0) exp.push({r.ts + r.ttl, r.key, ver[r.key]}); } }
        peak = max(peak, live);
    }
    vector<ll> caps;
    for (int i = 0; i < 20; i++) { ll c = max(maxObj, (ll)(peak * 0.005 * pow(200.0, i / 19.0))); if (caps.empty() || c > caps.back()) caps.push_back(c); }
    return caps;
}

// 20k permanent 100-byte objects read with Zipf(0.8) popularity; `share` of requests are
// brand-new 100-byte objects written once with a 5-second TTL (1000 requests per second).
vector<Req> churn(double share) {
    const int HOT = 20000, N = 1000000; mt19937 g(7); uniform_real_distribution<double> u(0, 1);
    vector<double> w(HOT); for (int i = 0; i < HOT; i++) w[i] = pow(i + 1.0, -0.8);
    discrete_distribution<int> zipf(w.begin(), w.end());
    vector<Req> t; int fresh = HOT;
    for (int i = 0; i < N; i++) {
        if (u(g) < share) t.push_back({i / 1000, fresh++, WRITE, 100, 5});
        else t.push_back({i / 1000, zipf(g), READ, 100, 0});
    }
    return t;
}

void report(const Result& R, const vector<ll>& caps, const string& name) {
    if (!R.reads) { printf("%s reads=0\n", name.c_str()); return; }
    double worstDrop = 0; int at = 0;
    for (size_t c = 0; c < caps.size(); c++) { double d = 100.0 * (R.drop[c] - R.truth[c]) / R.reads; if (fabs(d) > fabs(worstDrop)) { worstDrop = d; at = c; } }
    printf("%s reads=%lld dels=%lld expiries=%lld caps=%zu | worst drop err=%+.4f pts (truth %.3f%%, drop %.3f%%, cap %lld B) | checks=%lld hwm mismatches=%lld\n",
           name.c_str(), R.reads, R.dels, R.expiries, caps.size(), worstDrop, 100.0 * R.truth[at] / R.reads, 100.0 * R.drop[at] / R.reads, caps[at], R.checked, R.disagreeHwm);
}

int main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "--random")) {
        int trials = atoi(argv[2]); mt19937 g(12345);
        ll hw = 0, dr = 0, checks = 0, under = 0;
        for (int n = 0; n < trials; n++) {
            int keys = 2 + g() % 20, len = 50 + g() % 400; ll mx = 1 + g() % 20; ll now = 0;
            vector<Req> t;
            for (int i = 0; i < len; i++) {
                now += g() % 3; int x = g() % 10;
                Kind kd = x < 5 ? READ : x < 8 ? WRITE : DEL;
                ll s = (kd == READ && g() % 2) ? 0 : 1 + g() % mx;
                t.push_back({now, (int)(g() % keys), kd, s, (ll)((g() % 3 == 0) ? 1 + g() % 40 : 0)});
            }
            vector<ll> caps; for (ll c = mx; c <= mx * keys; c++) caps.push_back(c);
            Result R = run(t, caps, keys, true);
            hw += R.disagreeHwm; dr += R.disagreeDrop; checks += R.checked; under += R.dropUnder;
        }
        printf("random traces=%d  (read,capacity) checks=%lld  hwm mismatches=%lld  drop mismatches=%lld (of which drop missed a real hit: %lld)\n", trials, checks, hw, dr, under);
        return 0;
    }
    // synthetic modes: long-lived Zipf-read objects mixed with one-off short-TTL writes
    if (argc >= 2 && !strcmp(argv[1], "--churn")) {
        printf("short-TTL share | worst drop error (pts) | at cap: truth%% vs drop%% | hwm mismatches\n");
        for (double share : {0.0, 0.1, 0.3, 0.5}) {
            vector<Req> t = churn(share); vector<ll> caps = grid(t, maxKey(t), 100);
            Result R = run(t, caps, maxKey(t), true); report(R, caps, "share=" + to_string(share).substr(0, 4));
        }
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "--dump")) {   // export a churn trace + our numbers for cross-checking
        vector<Req> t = churn(atof(argv[2])); int nk = maxKey(t); vector<ll> caps = grid(t, nk, 100);
        for (ll& c : caps) c = c / 100 * 100;
        FILE* o = fopen(argv[3], "w"); if (!o) { perror("open"); return 1; }
        for (auto& r : t) fprintf(o, "%lld,%d,%lld,%lld\n", r.ts, r.key + 1, r.ttl ? r.ts + r.ttl : 4294967295LL, r.size);
        fclose(o);
        Result R = run(t, caps, nk, true);
        for (size_t c = 0; c < caps.size(); c++) printf("%lld %lld %zu %lld %lld %lld\n", caps[c], R.reads, t.size(), R.truth[c], R.drop[c], R.hwm[c]);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "--sample")) {
        const int SEEDS = 40;
        for (double share : {0.0, 0.3, 0.5}) {
            vector<Req> t = churn(share); int nk = maxKey(t); vector<ll> caps = grid(t, nk, 100);
            Result full = run(t, caps, nk, true);
            double corr = 0; for (size_t c = 0; c < caps.size(); c++) corr += 100.0 * (full.drop[c] - full.hwm[c]) / full.reads;
            printf("share=%.1f unsampled: drop overstates hit rate by %.3f pts (average over capacities)\n", share, corr / caps.size());
            for (double rate : {0.1, 0.01}) {
                vector<double> eh, ed;       // per-seed mean signed error across capacities, in points
                for (int seed = 0; seed < SEEDS; seed++) {
                    mt19937_64 g(1000 + seed); vector<char> in(nk); uniform_real_distribution<double> u(0, 1);
                    for (int k = 0; k < nk; k++) in[k] = u(g) < rate;
                    vector<Req> st; for (auto& r : t) if (in[r.key]) st.push_back(r);
                    vector<ll> sc; for (ll c : caps) sc.push_back(llround(c * rate));
                    Result R = run(st, sc, nk, true); if (!R.reads) continue;
                    double h = 0, d = 0;     // each estimator against its OWN unsampled value
                    for (size_t c = 0; c < caps.size(); c++) {
                        h += 100.0 * ((double)R.hwm[c] / R.reads - (double)full.hwm[c] / full.reads);
                        d += 100.0 * ((double)R.drop[c] / R.reads - (double)full.drop[c] / full.reads);
                    }
                    eh.push_back(h / caps.size()); ed.push_back(d / caps.size());
                }
                auto stat = [](vector<double>& v) { double m = 0, q = 0; for (double x : v) m += x; m /= v.size(); for (double x : v) q += (x - m) * (x - m); return make_pair(m, sqrt(q / (v.size() - 1) / v.size())); };
                // paired difference removes the shared which-keys-got-sampled noise
                vector<double> diff; for (size_t i = 0; i < eh.size(); i++) diff.push_back(eh[i] - ed[i]);
                auto H = stat(eh), D = stat(ed), P = stat(diff);
                printf("share=%.1f rate=%.2f | hwm bias %+.3f (se %.3f) | drop bias %+.3f (se %.3f) | paired hwm-drop %+.3f (se %.3f)\n", share, rate, H.first, H.second, D.first, D.second, P.first, P.second);
            }
        }
        return 0;
    }
    FILE* f = fopen(argv[1], "r"); if (!f) { perror("open"); return 1; }
    static char line[4096]; unordered_map<string, int> ids; vector<Req> t; ll maxObj = 1;
    while (fgets(line, sizeof line, f)) {
        vector<char*> c; for (char* p = strtok(line, ",\n"); p; p = strtok(NULL, ",\n")) c.push_back(p);
        if (c.size() != 7) continue;
        int id = ids.emplace(c[1], (int)ids.size()).first->second;
        string op = c[5]; ll ks = atoll(c[2]), vs = atoll(c[3]);
        Kind kd = (op == "get" || op == "gets") ? READ : op == "delete" ? DEL : WRITE;
        ll s = (vs > 0 || kd == WRITE) ? ks + vs : 0;
        maxObj = max(maxObj, s);
        t.push_back({atoll(c[0]), id, kd, s, atoll(c[6])});
    }
    fclose(f);
    vector<ll> caps = grid(t, ids.size(), maxObj);
    Result R = run(t, caps, ids.size(), true);
    if (!R.reads) { printf("%s reads=0\n", argv[1]); return 0; }
    const char* name = strrchr(argv[1], '/'); name = name ? name + 1 : argv[1];
    report(R, caps, name);
}
