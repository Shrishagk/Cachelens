// cachelens - cache sizing and workload analysis from one pass over a trace.
// Build: make        Help: ./cachelens help
#include <chrono>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include "report.hpp"
#include "dashboard_html.hpp"

using namespace cl;
using std::string; using std::vector;

namespace {

// ---------- command line ----------
struct Args {
    vector<string> pos;
    std::map<string, string> opt;
    std::set<string> flags;
    bool has(const string& k) const { return opt.count(k) || flags.count(k); }
    string get(const string& k, const string& d = "") const { auto it = opt.find(k); return it == opt.end() ? d : it->second; }
};
const std::set<string> FLAGS = {"fill-on-miss", "no-fill-on-miss", "quiet"};
const std::set<string> VALUES = {"format", "sizes", "target", "baseline", "overhead", "warmup", "ts-unit", "ttl-unit", "html", "json", "csv",
                                 "max-events", "label", "labels", "points", "requests", "keys", "burst-keys", "period", "seed", "out", "zipf"};

bool parseArgs(int argc, char** argv, int from, Args& a, string& err) {
    for (int i = from; i < argc; i++) {
        string t = argv[i];
        if (t == "-o") t = "--out";
        if (t.compare(0, 2, "--") != 0 || t == "--") { a.pos.push_back(t); continue; }
        string name = t.substr(2), val; bool inlineVal = false;
        size_t eq = name.find('=');
        if (eq != string::npos) { val = name.substr(eq + 1); name = name.substr(0, eq); inlineVal = true; }
        if (FLAGS.count(name)) { a.flags.insert(name); continue; }
        if (!VALUES.count(name)) { err = "unknown option --" + name; return false; }
        if (!inlineVal) { if (i + 1 >= argc) { err = "option --" + name + " needs a value"; return false; } val = argv[++i]; }
        a.opt[name] = val;
    }
    return true;
}

struct Options {
    string format = "auto";
    vector<ll> sizes;                 // requested memory sizes (bytes, including baseline)
    double target = -1;
    ll baseline = 0; bool baselineGiven = false;
    ll overhead = -1;                 // -1: format default
    double warmup = 0;
    double tsUnitMs = 1000, ttlUnitMs = 1000;
    int fillOnMiss = -1;              // -1: format default
    ll maxEvents = 0;
    int points = 12;
};

bool readOptions(const Args& a, Options& o, string& err) {
    o.format = a.get("format", "auto");
    if (a.has("sizes")) {
        string v = a.get("sizes"); size_t p = 0;
        while (p <= v.size()) {
            size_t q = v.find(',', p); if (q == string::npos) q = v.size();
            ll b; if (!parseBytes(v.substr(p, q - p), b)) { err = "cannot read size '" + v.substr(p, q - p) + "' (use e.g. 512M, 2G, 64k; a bare number means MiB)"; return false; }
            o.sizes.push_back(b); p = q + 1;
        }
    }
    if (a.has("target")) { o.target = atof(a.get("target").c_str()); if (o.target <= 0 || o.target > 100) { err = "--target must be between 0 and 100 (percent)"; return false; } }
    if (a.has("baseline")) { if (!parseBytes(a.get("baseline"), o.baseline)) { err = "cannot read --baseline"; return false; } o.baselineGiven = true; }
    if (a.has("overhead")) { if (!parseBytes(a.get("overhead"), o.overhead, 1)) { err = "cannot read --overhead"; return false; } }
    o.warmup = atof(a.get("warmup", "0").c_str());
    auto unit = [&](const string& k, const string& d, double& ms) {
        string u = lower(a.get(k, d));
        ms = u == "s" ? 1000 : u == "ms" ? 1 : u == "us" ? 0.001 : u == "ns" ? 0.000001 : -1;
        return ms > 0;
    };
    if (!unit("ts-unit", "s", o.tsUnitMs)) { err = "--ts-unit must be s, ms, us or ns"; return false; }
    if (!unit("ttl-unit", "s", o.ttlUnitMs)) { err = "--ttl-unit must be s, ms, us or ns"; return false; }
    if (a.flags.count("fill-on-miss")) o.fillOnMiss = 1;
    if (a.flags.count("no-fill-on-miss")) o.fillOnMiss = 0;
    o.maxEvents = atoll(a.get("max-events", "0").c_str());
    o.points = std::max(2, atoi(a.get("points", "12").c_str()));
    return true;
}

// ---------- reading a trace ----------
struct Input {
    string format;
    std::map<string, ll> unsupported;
    ll lines = 0, skipped = 0, dropped = 0, events = 0;
    bool truncated = false;
};

bool streamEvents(const string& path, const Options& o, const std::function<void(const Event&)>& fn, Input& info, string& err) {
    string fmt = o.format;
    if (fmt == "auto") {
        if (path == "-") { err = "reading from stdin needs --format (redis, memcached, twitter or csv)"; return false; }
        std::ifstream probe(path);
        if (!probe) { err = "cannot open " + path; return false; }
        string first; fmt = detectFormat(probe, first);
        if (fmt.empty()) { err = "cannot tell the format of " + path + "; pass --format redis|memcached|twitter|csv"; return false; }
    }
    std::ifstream file; std::istream* in = &std::cin;
    if (path != "-") { file.open(path); if (!file) { err = "cannot open " + path; return false; } in = &file; }
    std::unique_ptr<Source> src;
    if (fmt == "redis") src.reset(new RedisSource(*in));
    else if (fmt == "memcached") src.reset(new MemcachedSource(*in));
    else if (fmt == "twitter") src.reset(new TwitterSource(*in));
    else if (fmt == "csv") {
        auto* c = new CsvSource(*in, o.tsUnitMs, o.ttlUnitMs);
        src.reset(c);
        if (!c->init(err)) return false;
    } else { err = "unknown format '" + fmt + "' (redis, memcached, twitter, csv)"; return false; }
    info.format = fmt;
    Event e;
    while (src->next(e)) {
        fn(e);
        if (++info.events >= o.maxEvents && o.maxEvents > 0) { info.truncated = true; break; }
    }
    info.unsupported = src->unsupported; info.lines = src->lines; info.skipped = src->skipped; info.dropped = src->dropped;
    return true;
}

Model::Config configFor(const string& fmt, const Options& o, string& sizeModel) {
    Model::Config c;
    c.warmupMs = std::llround(o.warmup * 1000);
    if (fmt == "redis") {
        c.sizes.redis = true; c.fillOnMiss = false;
        sizeModel = "Redis 7.0 / jemalloc string-key footprint (checked once, about 2% low)";
    } else {
        c.sizes.overhead = o.overhead >= 0 ? o.overhead : fmt == "memcached" ? 59 : 0;
        c.fillOnMiss = fmt != "csv";
        sizeModel = "key + value + " + std::to_string(c.sizes.overhead) + " bytes per item" +
                    (fmt == "memcached" && o.overhead < 0 ? " (memcached 1.6 item header, checked against `stats bytes`; slab rounding not modelled)" : "");
    }
    if (o.fillOnMiss >= 0) c.fillOnMiss = o.fillOnMiss == 1;
    return c;
}

bool analyzeFile(const string& path, const Options& o, const string& label, Workload& w, string& err) {
    Analyzer an; Input info; string sizeModel;
    std::unique_ptr<Model> m;
    auto t0 = std::chrono::steady_clock::now();
    string fmt = o.format;
    // the format must be known before the model is configured, so resolve it once up front
    Options o2 = o;
    if (fmt == "auto") {
        if (path == "-") { err = "reading from stdin needs --format"; return false; }
        std::ifstream probe(path); if (!probe) { err = "cannot open " + path; return false; }
        string first; fmt = detectFormat(probe, first);
        if (fmt.empty()) { err = "cannot tell the format of " + path + "; pass --format redis|memcached|twitter|csv"; return false; }
        o2.format = fmt;
    }
    Model::Config cfg = configFor(fmt, o2, sizeModel);
    m.reset(new Model(cfg, &an));
    if (!streamEvents(path, o2, [&](const Event& e) { m->apply(e); }, info, err)) return false;
    w = finishWorkload(*m, an);
    w.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    w.label = label; w.format = fmt; w.sizeModel = sizeModel; w.baseline = o.baseline;
    w.unsupported = info.unsupported; w.linesRead = info.lines; w.linesSkipped = info.skipped; w.linesDropped = info.dropped;
    if (!w.reads) { err = path + ": no reads found" + (o.warmup > 0 ? " after the warm-up period" : "") + "; nothing to predict"; return false; }
    return true;
}

string baseName(const string& p) { size_t s = p.find_last_of('/'); return s == string::npos ? p : p.substr(s + 1); }

// capacities to tabulate: the user's memory sizes minus baseline, else a round-number grid
vector<ll> chooseGrid(const Options& o, const vector<Workload>& ws) {
    vector<ll> g;
    if (!o.sizes.empty()) {
        for (ll m : o.sizes) {
            if (m - o.baseline < 1) { fprintf(stderr, "warning: size %s is not above the baseline %s; skipped\n", fmtBytes((double)m).c_str(), fmtBytes((double)o.baseline).c_str()); continue; }
            g.push_back(m - o.baseline);
        }
        std::sort(g.begin(), g.end());
        return g;
    }
    ll lo = 0, hi = 0;
    for (auto& w : ws) { lo = lo ? std::min(lo, w.largest) : w.largest; hi = std::max(hi, w.maxDistance()); }
    return niceMemoryGrid(lo, hi, o.baseline);
}

bool writeFile(const string& path, const string& text) {
    std::ofstream f(path, std::ios::binary);
    if (!f) { fprintf(stderr, "cannot write %s\n", path.c_str()); return false; }
    f << text; return true;
}
bool writeHtml(const string& path, const string& json) {
    string page = DASHBOARD_HTML; const string marker = "__CACHELENS_DATA__";
    size_t p = page.find(marker);
    if (p == string::npos) { fprintf(stderr, "internal error: dashboard template has no data marker\n"); return false; }
    page.replace(p, marker.size(), json);
    return writeFile(path, page);
}
bool writeCsv(const string& path, const Report& R) {
    Range pr = plotRange(R.ws); auto caps = curveCaps(pr.lo, pr.hi, 400);
    string s = "workload,capacity_bytes,memory_bytes,hit_rate_pct,shortcut_hit_rate_pct\n";
    char b[256];
    for (auto& w : R.ws) for (ll c : caps) { snprintf(b, sizeof b, ",%lld,%lld,%.5f,%.5f\n", c, c + R.baseline, w.hit(c), w.naive(c)); s += "\"" + w.label + "\"" + b; }
    return writeFile(path, s);
}
void outputs(const Args& a, const Report& R) {
    if (a.has("json")) { if (writeFile(a.get("json"), toJson(R) + "\n")) printf("json written to %s\n", a.get("json").c_str()); }
    if (a.has("csv")) { if (writeCsv(a.get("csv"), R)) printf("curve csv written to %s\n", a.get("csv").c_str()); }
    if (a.has("html")) { if (writeHtml(a.get("html"), toJson(R))) printf("dashboard written to %s\n", a.get("html").c_str()); }
}

// ---------- commands ----------
int cmdAnalyze(const Args& a) {
    if (a.pos.size() != 1) { fprintf(stderr, "usage: cachelens analyze TRACE [options]   (cachelens help)\n"); return 2; }
    Options o; string err;
    if (!readOptions(a, o, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    Workload w;
    if (!analyzeFile(a.pos[0], o, a.get("label", baseName(a.pos[0])), w, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    Report R; R.mode = "analyze"; R.ws.push_back(w); R.baseline = o.baseline;
    R.grid = chooseGrid(o, R.ws);
    if (o.target > 0) { R.target = o.target; R.haveTarget = true; }
    printAnalyze(R);
    if (w.format == "redis" && !o.baselineGiven) printf("\nnote: --baseline not given, so memory = cache bytes only. An empty Redis already uses about 1 MiB; pass its used_memory as --baseline to get maxmemory values.\n");
    printf("\n"); outputs(a, R);
    return 0;
}

int cmdCompare(const Args& a) {
    if (a.pos.size() != 2) { fprintf(stderr, "usage: cachelens compare TRACE_A TRACE_B [options]   (cachelens help)\n"); return 2; }
    Options o; string err;
    if (!readOptions(a, o, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    vector<string> labels = {baseName(a.pos[0]), baseName(a.pos[1])};
    if (a.has("labels")) { string v = a.get("labels"); size_t c = v.find(','); if (c == string::npos) { fprintf(stderr, "error: --labels wants two names separated by a comma\n"); return 2; } labels = {v.substr(0, c), v.substr(c + 1)}; }
    if (labels[0] == labels[1]) labels = {labels[0] + " (A)", labels[1] + " (B)"};
    Report R; R.mode = "compare"; R.baseline = o.baseline;
    for (int i = 0; i < 2; i++) { Workload w; if (!analyzeFile(a.pos[i], o, labels[i], w, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; } R.ws.push_back(w); }
    R.grid = chooseGrid(o, R.ws);
    if (o.target > 0) { R.target = o.target; R.haveTarget = true; }
    printCompare(R); printf("\n"); outputs(a, R);
    return 0;
}

int cmdValidate(const Args& a) {
    if (a.pos.size() != 1) { fprintf(stderr, "usage: cachelens validate TRACE [options]   (cachelens help)\n"); return 2; }
    Options o; string err;
    if (!readOptions(a, o, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    if (o.maxEvents == 0) o.maxEvents = 2000000;
    // load events once: both passes must see exactly the same stream
    vector<Event> ev; Input info; ev.reserve(1 << 16);
    Options o2 = o;
    if (o2.format == "auto") {
        std::ifstream probe(a.pos[0]); if (!probe) { fprintf(stderr, "error: cannot open %s\n", a.pos[0].c_str()); return 1; }
        string first; o2.format = detectFormat(probe, first);
        if (o2.format.empty()) { fprintf(stderr, "error: cannot tell the format; pass --format\n"); return 1; }
    }
    if (!streamEvents(a.pos[0], o2, [&](const Event& e) { ev.push_back(e); }, info, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    string sizeModel; Model::Config cfg = configFor(o2.format, o2, sizeModel);
    // pass 0: the engine alone, for timing: this is the cost of all capacities at once
    Model m0(cfg, nullptr);
    auto t0 = std::chrono::steady_clock::now();
    for (auto& e : ev) m0.apply(e);
    double secOne = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    // pass 1: the same, with the analyzer attached (largest item and distances, for the capacity grid)
    Analyzer an; Model m1(cfg, &an);
    for (auto& e : ev) m1.apply(e);
    Workload w = finishWorkload(m1, an); w.label = baseName(a.pos[0]); w.format = o2.format; w.sizeModel = sizeModel; w.seconds = secOne; w.baseline = o.baseline;
    if (!w.reads) { fprintf(stderr, "error: no reads found; nothing to validate\n"); return 1; }
    vector<ll> caps;
    if (!o.sizes.empty()) { for (ll s : o.sizes) if (s - o.baseline >= 1) caps.push_back(s - o.baseline); std::sort(caps.begin(), caps.end()); }
    else {   // log-spaced between the largest item and the working set
        ll lo = std::max<ll>(w.largest, 1), hi = std::max(w.maxDistance(), lo * 2);
        for (int i = 0; i < o.points; i++) { ll c = (ll)std::llround(lo * std::pow((double)hi / lo, (double)i / (o.points - 1))); if (caps.empty() || c > caps.back()) caps.push_back(c); }
    }
    // pass 2: the same stream through one real LRU cache per capacity
    Validator v(caps, w.largest); Model m2(cfg, &v);
    t0 = std::chrono::steady_clock::now();
    for (auto& e : ev) m2.apply(e);
    double secBoth = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    Report R; R.mode = "validate"; R.baseline = o.baseline; R.ws.push_back(w); R.grid = caps; R.haveVal = true;
    R.val.label = w.label; R.val.caps = v.r; R.val.events = (ll)ev.size(); R.val.liveReads = v.liveReads; R.val.allReads = v.allReads;
    R.val.secOnePass = secOne; R.val.secWithBrute = secBoth; R.val.truncated = info.truncated;
    printValidate(R); printf("\n"); outputs(a, R);
    ll bad = 0; for (auto& c : v.r) if (!c.belowLargest) bad += c.badPeak;
    return bad ? 1 : 0;
}

int cmdSelftest(const Args& a) {
    int n = a.pos.empty() ? 3000 : atoi(a.pos[0].c_str());
    SelfTestResult r = selfTest(n);
    printf("selftest: %d random workloads, %lld comparisons, %lld engine compactions | mismatches vs brute force: peak distance=%lld, shortcut=%lld\n",
           n, r.checks, r.compactions, r.badPeak, r.badNow);
    return r.badPeak ? 1 : 0;
}

// ---------- demo workload generator ----------
// A cache-aside web shop: Zipf product reads, rotating sessions with a TTL, invalidations, updates.
// `churn` is the same request stream (identical reads, same order) plus a batch job: every --period seconds it
// writes --burst-keys temporary 800-byte keys within two seconds; most are deleted a few seconds later, the rest
// expire on a 10 s TTL. Nothing reads them. That is the traffic that breaks the usual distance shortcut.
int cmdGen(const Args& a) {
    if (a.pos.size() != 1 || (a.pos[0] != "normal" && a.pos[0] != "churn") || !a.has("out")) {
        fprintf(stderr, "usage: cachelens gen normal|churn -o FILE.csv [--requests N] [--keys N] [--burst-keys N] [--period SECONDS] [--seed N] [--zipf S]\n"); return 2;
    }
    bool churn = a.pos[0] == "churn";
    ll N = atoll(a.get("requests", "1000000").c_str()); int K = atoi(a.get("keys", "20000").c_str());
    ll burstKeys = atoll(a.get("burst-keys", "6000").c_str()); double period = atof(a.get("period", "30").c_str()), zipf = atof(a.get("zipf", "0.8").c_str());
    unsigned seed = (unsigned)atol(a.get("seed", "7").c_str());
    std::ofstream f(a.get("out")); if (!f) { fprintf(stderr, "cannot write %s\n", a.get("out").c_str()); return 1; }
    f << "ts,key,op,size,ttl\n";
    std::mt19937 g(seed), g2(seed + 1000);                       // g: the shared request stream, g2: the batch job
    std::uniform_real_distribution<double> u(0, 1);
    vector<double> w(K); for (int i = 0; i < K; i++) w[i] = std::pow(i + 1.0, -zipf);
    std::discrete_distribution<int> pick(w.begin(), w.end());
    vector<int> size(K); for (int& s : size) s = 200 + g() % 1000;
    vector<char> live(K, 0);
    const int SESS = 5000; vector<double> sessExp(SESS, -1); vector<char> sessLive(SESS, 0);
    ll tmp = 0, burstLeft = 0; double nextBurst = period, owed = 0; std::deque<std::pair<double, ll>> toDelete;
    char buf[160];
    auto emit = [&](double ts, const string& key, const char* op, int sz, int ttl) {
        snprintf(buf, sizeof buf, "%.3f,%s,%s,%d,%d\n", ts, key.c_str(), op, sz, ttl); f << buf;
    };
    for (ll i = 0; i < N; i++) {
        double ts = i * 0.001;
        if (churn) {
            if (burstLeft == 0 && ts >= nextBurst) { burstLeft = burstKeys; nextBurst += period; }
            if (burstLeft > 0) {                                  // spread the burst over two seconds
                owed += burstKeys / 2000.0;
                while (owed >= 1 && burstLeft > 0) {
                    owed -= 1; --burstLeft; ll id = tmp++;
                    emit(ts, "tmp:" + std::to_string(id), "set", 800, 10);
                    if (u(g2) < 0.8) toDelete.push_back({ts + 3.0 + 2 * u(g2), id});
                }
                if (burstLeft == 0) owed = 0;
            }
            while (!toDelete.empty() && toDelete.front().first <= ts) { emit(ts, "tmp:" + std::to_string(toDelete.front().second), "delete", 0, 0); toDelete.pop_front(); }
        }
        double r = u(g);
        if (r < 0.80) {                                          // product page read
            int k = pick(g); string key = "p:" + std::to_string(k);
            emit(ts, key, "get", size[k], 0);
            if (!live[k]) { emit(ts, key, "set", size[k], 0); live[k] = 1; }
        } else if (r < 0.90) {                                   // session read, refilled with a 30 minute TTL
            int s = g() % SESS; string key = "s:" + std::to_string(s);
            if (sessLive[s] && sessExp[s] <= ts) sessLive[s] = 0;
            emit(ts, key, "get", 300, 0);
            if (!sessLive[s]) { emit(ts, key, "set", 300, 1800); sessLive[s] = 1; sessExp[s] = ts + 1800; }
        } else if (r < 0.92) {                                   // invalidation
            int k = pick(g); if (live[k]) { emit(ts, "p:" + std::to_string(k), "delete", 0, 0); live[k] = 0; }
        } else {                                                 // update
            int k = pick(g); emit(ts, "p:" + std::to_string(k), "set", size[k], 0); live[k] = 1;
        }
    }
    printf("wrote %s (%s workload, %lld requests)\n", a.get("out").c_str(), a.pos[0].c_str(), N);
    return 0;
}

void usage() {
    printf(
"CacheLens %s - how much cache memory does this workload need?\n\n"
"  cachelens analyze TRACE [options]          hit rate at every cache size, delete/expiry impact, memory recommendation\n"
"  cachelens compare TRACE_A TRACE_B [opts]   how the memory requirement changes between two workloads\n"
"  cachelens validate TRACE [options]         research mode: brute-force LRU vs shortcut vs peak distance\n"
"  cachelens gen normal|churn -o FILE.csv     write a demo workload (churn = same reads plus temporary writes)\n"
"  cachelens selftest [N]                     random-workload check against brute force\n\n"
"Trace formats (--format, default: detected):\n"
"  redis       output of `redis-cli monitor`; string keys; start the capture on an empty cache\n"
"  memcached   output of `watch fetchers mutations deletions`\n"
"  twitter     twitter/cache-trace CSV (7 columns, no header)\n"
"  csv         header row with ts,key,op,size[,ksize,vsize][,ttl]; op = get/set/delete\n\n"
"Options:\n"
"  --sizes 1G,2G,4G     memory sizes to tabulate (K/M/G/T = 1024-based; a bare number is MiB). Default: round numbers\n"
"  --target 95          smallest size reaching this hit rate (percent)\n"
"  --baseline 0.9M      memory the server uses when empty; sizes are reported as capacity + baseline\n"
"  --overhead 56        bytes added to every item (csv/twitter: default 0; memcached: 59)\n"
"  --warmup 60          do not count reads in the first N seconds of the log\n"
"  --fill-on-miss       a read that shows a value size makes a missing key live (default on for memcached/twitter)\n"
"  --ts-unit s|ms|us|ns --ttl-unit s|ms    units in csv files (default s)\n"
"  --html FILE          self-contained dashboard      --json FILE   all numbers      --csv FILE   curve points\n"
"  --label NAME / --labels A,B              names in the report\n"
"  --max-events N       stop after N events (validate defaults to 2,000,000)\n"
"  --points N           validate: number of capacities (default 12)\n\n"
"The hit rate is exact for a byte-capacity LRU cache under the assumptions in PROOF.md.\n", VERSION);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) { usage(); return argc < 2 ? 2 : 0; }
    string cmd = argv[1]; Args a; string err;
    if (cmd == "version" || cmd == "--version") { printf("cachelens %s\n", VERSION); return 0; }
    if (!parseArgs(argc, argv, 2, a, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    if (cmd == "analyze") return cmdAnalyze(a);
    if (cmd == "compare") return cmdCompare(a);
    if (cmd == "validate") return cmdValidate(a);
    if (cmd == "gen") return cmdGen(a);
    if (cmd == "selftest") return cmdSelftest(a);
    fprintf(stderr, "error: unknown command '%s' (try: cachelens help)\n", cmd.c_str());
    return 2;
}
