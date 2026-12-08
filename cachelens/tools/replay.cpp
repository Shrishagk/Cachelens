// replay: a small cache-aside "web shop" backend that drives a real Redis server.
// The request stream depends only on the workload name and seed, never on the server's
// answers, so every server (whatever its maxmemory) receives the same logical requests.
//   shop  : product page reads, short-lived sessions (TTL), logouts and invalidations (DEL)
//   batch : product page reads, plus a report job that writes temporary keys and DELs them
#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <random>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>
using std::string; using std::vector; using ll = long long;

struct Redis {                                           // minimal RESP client
    int fd; string buf; ll errors = 0;
    explicit Redis(int port) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(fd, (sockaddr*)&a, sizeof a) != 0) { perror("connect"); exit(1); }
        int on = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    }
    void fill() { char tmp[8192]; ssize_t n = recv(fd, tmp, sizeof tmp, 0); if (n <= 0) { perror("recv"); exit(1); } buf.append(tmp, n); }
    bool call(const vector<string>& args) {              // false only for a nil reply
        string out = "*" + std::to_string(args.size()) + "\r\n";
        for (auto& s : args) out += "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
        for (size_t off = 0; off < out.size();) { ssize_t n = send(fd, out.data() + off, out.size() - off, 0); if (n <= 0) { perror("send"); exit(1); } off += n; }
        size_t end; while ((end = buf.find("\r\n")) == string::npos) fill();
        char type = buf[0]; ll len = atoll(buf.c_str() + 1);
        buf.erase(0, end + 2);
        if (type == '-') errors++;
        if (type != '$') return true;
        if (len < 0) return false;
        while (buf.size() < (size_t)len + 2) fill();
        buf.erase(0, len + 2);
        return true;
    }
};

enum Kind { READ, WRITE, DEL };
struct Op { ll t; Kind kind; string key; int size; ll ttl; bool refillable; };

static vector<Op> build(const string& name, int seconds, int rate, unsigned seed) {
    const int PRODUCTS = 20000;
    std::mt19937 g(seed);
    vector<double> w(PRODUCTS); for (int i = 0; i < PRODUCTS; i++) w[i] = std::pow(i + 1.0, -0.8);
    std::discrete_distribution<int> zipf(w.begin(), w.end());
    vector<int> size(PRODUCTS); for (int& s : size) s = 200 + g() % 1000;
    vector<Op> ops; ll n = (ll)seconds * rate, sessions = 0;
    auto product = [&](int k) { return "product:" + std::to_string(k); };
    auto session = [&]() { ll back = g() % std::min<ll>(sessions, 6000); return "session:" + std::to_string(sessions - 1 - back); };
    for (ll i = 0; i < n; i++) {
        ll t = i * 1000 / rate;
        if (i < PRODUCTS) { ops.push_back({t, WRITE, product(i), size[i], 0, true}); continue; }
        int k = zipf(g), dice = g() % 100;
        if (name == "batch" || dice < 70) ops.push_back({t, READ, product(k), size[k], 0, true});
        else if (dice < 82) { ops.push_back({t, WRITE, "session:" + std::to_string(sessions), (int)(300 + g() % 600), 15000, false}); sessions++; }
        else if (dice < 92 && sessions) ops.push_back({t, READ, session(), 0, 0, false});
        else if (dice < 96 && sessions) ops.push_back({t, DEL, session(), 0, 0, false});
        else if (dice < 99) ops.push_back({t, DEL, product(k), 0, 0, true});
        else { size[k] = 200 + g() % 1000; ops.push_back({t, WRITE, product(k), size[k], 0, true}); }
    }
    if (name == "batch") {                               // every 10 s: 6000 temp rows over 2 s, deleted 1 s later
        int job = 0;
        for (ll at = (ll)PRODUCTS * 1000 / rate + 5000; at + 4000 < seconds * 1000LL; at += 10000, job++) {
            for (int i = 0; i < 6000; i++) ops.push_back({at + i / 3, WRITE, "tmp:" + std::to_string(job) + ":" + std::to_string(i), 1000, 0, false});
            for (int i = 0; i < 6000; i++) ops.push_back({at + 3000 + i / 6, DEL, "tmp:" + std::to_string(job) + ":" + std::to_string(i), 0, 0, false});
        }
        std::stable_sort(ops.begin(), ops.end(), [](const Op& a, const Op& b) { return a.t < b.t; });
    }
    return ops;
}

int main(int argc, char** argv) {
    int port = 6379, seconds = 150, rate = 2000, warmup = 40; unsigned seed = 1; string name = "shop";
    for (int i = 1; i + 1 < argc; i += 2) {
        string f = argv[i]; const char* v = argv[i + 1];
        if (f == "--port") port = atoi(v); else if (f == "--workload") name = v; else if (f == "--seconds") seconds = atoi(v);
        else if (f == "--rate") rate = atoi(v); else if (f == "--warmup") warmup = atoi(v); else if (f == "--seed") seed = atoi(v);
        else { fprintf(stderr, "unknown option %s\n", f.c_str()); return 2; }
    }
    vector<Op> ops = build(name, seconds, rate, seed);
    struct State { int size; ll expireAt; };             // what the "database" says is current
    std::unordered_map<string, State> db;
    Redis r(port); ll reads = 0, hits = 0, maxLag = 0;
    auto start = std::chrono::steady_clock::now();
    auto put = [&](const string& key, int size, ll ttlMs) {
        if (ttlMs > 0) r.call({"SET", key, string(size, 'x'), "PX", std::to_string(ttlMs)});
        else r.call({"SET", key, string(size, 'x')});
    };
    for (const Op& o : ops) {
        std::this_thread::sleep_until(start + std::chrono::milliseconds(o.t));
        maxLag = std::max<ll>(maxLag, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() - o.t);
        auto it = db.find(o.key);
        if (it != db.end() && it->second.expireAt && it->second.expireAt <= o.t) { db.erase(it); it = db.end(); }
        bool live = it != db.end();
        if (o.kind == WRITE) { db[o.key] = {o.size, o.ttl ? o.t + o.ttl : 0}; put(o.key, o.size, o.ttl); }
        else if (o.kind == DEL) { db.erase(o.key); r.call({"DEL", o.key}); }
        else {
            bool got = r.call({"GET", o.key});
            bool counted = o.t >= warmup * 1000LL;
            reads += counted; hits += counted && got && live;
            if (live && !got) put(o.key, it->second.size, it->second.expireAt ? it->second.expireAt - o.t : 0);   // refill
            else if (!live && o.refillable) { db[o.key] = {o.size, 0}; put(o.key, o.size, 0); }                   // load from database
        }
    }
    printf("RESULT workload=%s reads=%lld hits=%lld hit_pct=%.4f max_lag_ms=%lld errors=%lld\n", name.c_str(), reads, hits, 100.0 * hits / reads, maxLag, r.errors);
}
