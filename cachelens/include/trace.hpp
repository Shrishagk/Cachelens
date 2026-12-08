// trace.hpp - turn a cache log into a stream of Events.
//
// Four readers, all pull-style (`next(Event&)`), all streaming (constant memory):
//   RedisSource      `redis-cli monitor` output                       (checked against Redis 7.0.15)
//   MemcachedSource  `watch fetchers mutations deletions` output      (checked against memcached 1.6.24)
//   TwitterSource    twitter/cache-trace CSV, 7 columns, no header
//   CsvSource        any CSV with a header: ts,key,op,size[,ksize,vsize][,ttl]
//
// Times are milliseconds. Keys are reduced to a 64-bit hash.
#pragma once
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <istream>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace cl {
using ll = long long;
constexpr ll NEVER = -1;                 // "no expiry"; same value the engine uses

enum class Op : uint8_t { Read, Write, Delete, SetTtl, Flush, Tick };   // Tick: only the clock moves
enum : uint8_t { F_NX = 1, F_XX = 2, F_KEEPTTL = 4 };

struct Event {
    ll ts = 0;                           // ms
    uint64_t key = 0;
    Op op = Op::Read;
    uint8_t flags = 0;                   // Write only: F_NX, F_XX, F_KEEPTTL
    uint32_t klen = 0, vlen = 0;         // Write: sizes. Read: vlen > 0 means "value size seen in the log"
    ll expireAt = NEVER;                 // Write / SetTtl: absolute ms, or NEVER
};

// ---------- how many bytes an item occupies ----------
static inline ll jeClass(ll x) {         // jemalloc size class, 64-bit
    if (x <= 8) return 8;
    if (x <= 128) return (x + 15) / 16 * 16;
    int lg = 63 - __builtin_clzll((unsigned long long)(x - 1));
    ll step = 1LL << (lg - 2);
    return (x + step - 1) / step * step;
}
static inline ll sdsBytes(ll len, bool tiny) { return len + (tiny && len < 32 ? 1 : len < 256 ? 3 : len < 65536 ? 5 : 9) + 1; }

struct SizeModel {
    bool redis = false;                  // Redis 7.0 / jemalloc string-key footprint (measured: about 2% low)
    ll overhead = 0;                     // otherwise: key + value + this many bytes per item
    ll operator()(ll klen, ll vlen, bool ttl) const {
        if (!redis) return klen + vlen + overhead;
        ll s = jeClass(24) + jeClass(sdsBytes(klen, true)) + 11;                       // entry, key, hash slot share
        s += vlen <= 44 ? jeClass(16 + vlen + 4) : 16 + jeClass(sdsBytes(vlen, false)); // value object
        if (ttl) s += jeClass(24) + 11;                                                 // expiry table entry
        return s;
    }
};

// ---------- base class ----------
struct Source {
    virtual ~Source() {}
    virtual bool next(Event& e) = 0;
    std::map<std::string, ll> unsupported;      // commands that were read but cannot be modelled
    ll lines = 0, skipped = 0;                  // lines read / lines that were not understood
    ll dropped = 0;                             // lines recognised but deliberately not turned into events
};

static inline uint64_t hashKey(const std::string& s) { return std::hash<std::string>{}(s); }
static inline std::string upper(std::string s) { for (auto& c : s) c = (char)toupper((unsigned char)c); return s; }
static inline std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// ======================================================================================
// Redis MONITOR:  1700000000.123456 [0 127.0.0.1:5000] "set" "k" "v"
// String-key commands only. MONITOR does not show replies, so every key's first write must be in the log.
// ======================================================================================
class RedisSource : public Source {
public:
    explicit RedisSource(std::istream& in) : in_(in) {}
    bool next(Event& e) override {
        while (q_.empty()) {
            if (!std::getline(in_, line_)) return false;
            ++lines;
            ll now; std::string db; std::vector<std::string> a;
            if (!parse(line_, now, db, a)) { ++skipped; continue; }
            command(now, db, a);
        }
        e = q_.front(); q_.pop_front();
        return true;
    }
private:
    std::istream& in_; std::string line_; std::deque<Event> q_;

    static bool parse(const std::string& s, ll& now, std::string& db, std::vector<std::string>& args) {
        size_t lb = s.find(" ["), rb = s.find("] ");
        if (lb == std::string::npos || rb == std::string::npos || s.empty() || !isdigit((unsigned char)s[0])) return false;
        now = llround(atof(s.c_str()) * 1000.0);
        db = s.substr(lb + 2, s.find(' ', lb + 2) - lb - 2);
        args.clear();
        auto hex = [](char c) { return isdigit((unsigned char)c) ? c - '0' : (tolower((unsigned char)c) - 'a' + 10); };
        for (size_t i = rb + 2; i < s.size(); i++) {
            if (s[i] != '"') continue;
            std::string t;
            for (++i; i < s.size() && s[i] != '"'; i++) {
                if (s[i] == '\\' && i + 1 < s.size()) {
                    char c = s[++i];
                    if (c == 'x' && i + 2 < s.size()) { t += char(hex(s[i + 1]) * 16 + hex(s[i + 2])); i += 2; }
                    else t += c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c == 'a' ? '\a' : c == 'b' ? '\b' : c;
                } else t += s[i];
            }
            args.push_back(t);
        }
        return !args.empty();
    }
    void push(ll ts, Op op, uint64_t key, uint32_t klen = 0, uint32_t vlen = 0, ll exp = NEVER, uint8_t flags = 0) {
        Event e; e.ts = ts; e.op = op; e.key = key; e.klen = klen; e.vlen = vlen; e.expireAt = exp; e.flags = flags;
        q_.push_back(e);
    }
    void command(ll now, const std::string& db, std::vector<std::string>& a) {
        std::string c = upper(a[0]);
        auto K = [&](size_t i) { return hashKey(db + '\x1f' + a[i]); };
        auto L = [&](size_t i) { return (uint32_t)a[i].size(); };
        auto num = [&](size_t i) { return atoll(a[i].c_str()); };
        if (c == "GET" && a.size() >= 2) push(now, Op::Read, K(1));
        else if (c == "MGET") { for (size_t i = 1; i < a.size(); i++) push(now, Op::Read, K(i)); }
        else if (c == "GETDEL" && a.size() >= 2) { push(now, Op::Read, K(1)); push(now, Op::Delete, K(1)); }
        else if (c == "SET" && a.size() >= 3) {
            ll expireAt = NEVER; uint8_t fl = 0;
            for (size_t i = 3; i < a.size(); i++) {
                std::string o = upper(a[i]);
                if (o == "NX") fl |= F_NX; else if (o == "XX") fl |= F_XX; else if (o == "KEEPTTL") fl |= F_KEEPTTL;
                else if (i + 1 < a.size()) {
                    if (o == "EX") expireAt = now + 1000 * num(++i); else if (o == "PX") expireAt = now + num(++i);
                    else if (o == "EXAT") expireAt = 1000 * num(++i); else if (o == "PXAT") expireAt = num(++i);
                }
            }
            push(now, Op::Write, K(1), L(1), L(2), expireAt, fl);
        }
        else if ((c == "SETEX" || c == "PSETEX") && a.size() >= 4)
            push(now, Op::Write, K(1), L(1), L(3), now + num(2) * (c == "SETEX" ? 1000 : 1));
        else if (c == "SETNX" && a.size() >= 3) push(now, Op::Write, K(1), L(1), L(2), NEVER, F_NX);
        else if (c == "MSET") { for (size_t i = 1; i + 1 < a.size(); i += 2) push(now, Op::Write, K(i), L(i), L(i + 1)); }
        else if (c == "DEL" || c == "UNLINK") { for (size_t i = 1; i < a.size(); i++) push(now, Op::Delete, K(i)); }
        else if ((c == "EXPIRE" || c == "PEXPIRE" || c == "EXPIREAT" || c == "PEXPIREAT" || c == "PERSIST") && a.size() >= 2) {
            ll at = NEVER;
            if (c != "PERSIST") {
                if (a.size() < 3) return;
                ll v = num(2); at = c == "EXPIRE" ? now + 1000 * v : c == "PEXPIRE" ? now + v : c == "EXPIREAT" ? 1000 * v : v;
            }
            push(now, Op::SetTtl, K(1), 0, 0, at);
        }
        else if (c == "FLUSHALL") push(now, Op::Flush, 0);
        else if (c != "PING" && c != "SELECT" && c != "CONFIG" && c != "INFO" && c != "AUTH" && c != "CLIENT" &&
                 c != "HELLO" && c != "MONITOR" && c != "COMMAND" && c != "DBSIZE") ++unsupported[c];
        else ++dropped;
        if (q_.empty()) push(now, Op::Tick, 0);          // no event, but the clock still moves (expiries, warm-up)
    }
};

// ======================================================================================
// twitter/cache-trace:  timestamp,anonymized key,key size,value size,client id,operation,TTL
// ======================================================================================
static inline std::vector<std::string> splitCsv(const std::string& line) {
    std::vector<std::string> out; std::string cur; bool quoted = false;
    for (size_t i = 0; i < line.size(); i++) {
        char ch = line[i];
        if (quoted) {
            if (ch == '"') { if (i + 1 < line.size() && line[i + 1] == '"') { cur += '"'; i++; } else quoted = false; }
            else cur += ch;
        } else if (ch == '"') quoted = true;
        else if (ch == ',') { out.push_back(cur); cur.clear(); }
        else if (ch != '\r' && ch != '\n') cur += ch;
    }
    out.push_back(cur);
    return out;
}

class TwitterSource : public Source {
public:
    explicit TwitterSource(std::istream& in) : in_(in) {}
    bool next(Event& e) override {
        std::string line;
        while (std::getline(in_, line)) {
            ++lines;
            auto c = splitCsv(line);
            if (c.size() != 7 || c[0].empty() || !isdigit((unsigned char)c[0][0])) { ++skipped; continue; }
            std::string op = lower(c[5]);
            e = Event(); e.ts = atoll(c[0].c_str()) * 1000; e.key = hashKey(c[1]);
            e.klen = (uint32_t)atoll(c[2].c_str()); e.vlen = (uint32_t)atoll(c[3].c_str());
            ll ttl = atoll(c[6].c_str());
            if (op == "get" || op == "gets") e.op = Op::Read;
            else if (op == "delete") e.op = Op::Delete;
            else { e.op = Op::Write; e.expireAt = ttl > 0 ? e.ts + ttl * 1000 : NEVER; }
            return true;
        }
        return false;
    }
private:
    std::istream& in_;
};

// ======================================================================================
// Generic CSV with a header row. Recognised column names (case-insensitive):
//   time:  ts, timestamp, time        key: key, object, id, obj_id
//   op:    op, operation, cmd, command, type
//   size:  size, bytes, obj_size, object_size     (total bytes of the object; or give ksize + vsize)
//   ksize / key_size, vsize / value_size / val_size, ttl / ttl_s / expiry_s  (seconds, 0 or empty = none)
// op values: get/read/gets -> read;  delete/del/remove/unlink -> delete;
//            set/add/replace/put/write/update/insert/cas/append/prepend/incr/decr/setex -> write
// ======================================================================================
class CsvSource : public Source {
public:
    CsvSource(std::istream& in, double tsUnitMs, double ttlUnitMs, const std::string& headerLine = "")
        : in_(in), tsMs_(tsUnitMs), ttlMs_(ttlUnitMs) { header_ = headerLine; }
    // returns false (with a message) if the header does not identify ts, key, op and a size
    bool init(std::string& err) {
        std::string h = header_;
        if (h.empty()) while (std::getline(in_, h)) { ++lines; if (!h.empty() && h[0] != '#') break; }
        auto cols = splitCsv(h);
        for (size_t i = 0; i < cols.size(); i++) {
            std::string n = lower(cols[i]);
            auto is = [&](std::initializer_list<const char*> names) { for (auto s : names) if (n == s) return true; return false; };
            if (is({"ts", "timestamp", "time"})) cTs_ = (int)i;
            else if (is({"key", "object", "id", "obj_id", "object_id"})) cKey_ = (int)i;
            else if (is({"op", "operation", "cmd", "command", "type"})) cOp_ = (int)i;
            else if (is({"size", "bytes", "obj_size", "object_size"})) cSize_ = (int)i;
            else if (is({"ksize", "key_size"})) cK_ = (int)i;
            else if (is({"vsize", "value_size", "val_size"})) cV_ = (int)i;
            else if (is({"ttl", "ttl_s", "expiry_s", "ttl_seconds"})) cTtl_ = (int)i;
        }
        if (cTs_ < 0 || cKey_ < 0 || cOp_ < 0 || (cSize_ < 0 && cV_ < 0)) {
            err = "CSV header must name a time column (ts), key, op and size (or ksize+vsize); got: " + h;
            return false;
        }
        return true;
    }
    bool next(Event& e) override {
        std::string line;
        while (std::getline(in_, line)) {
            ++lines;
            if (line.empty()) continue;
            auto c = splitCsv(line);
            auto at = [&](int i) -> const std::string& { static const std::string empty; return i >= 0 && i < (int)c.size() ? c[i] : empty; };
            if (c.size() <= (size_t)std::max({cTs_, cKey_, cOp_})) { ++skipped; continue; }
            std::string op = lower(at(cOp_));
            e = Event(); e.key = hashKey(at(cKey_));
            e.ts = llround(atof(at(cTs_).c_str()) * tsMs_);
            if (op == "get" || op == "read" || op == "gets") e.op = Op::Read;
            else if (op == "delete" || op == "del" || op == "remove" || op == "unlink") e.op = Op::Delete;
            else if (op == "set" || op == "add" || op == "replace" || op == "put" || op == "write" || op == "update" || op == "insert" ||
                     op == "cas" || op == "append" || op == "prepend" || op == "incr" || op == "decr" || op == "setex") e.op = Op::Write;
            else { ++unsupported[op]; continue; }
            ll ks = cK_ >= 0 ? atoll(at(cK_).c_str()) : 0, vs = 0;
            if (cV_ >= 0) vs = atoll(at(cV_).c_str());
            else if (cSize_ >= 0) vs = atoll(at(cSize_).c_str());
            e.klen = (uint32_t)ks; e.vlen = (uint32_t)vs;
            if (e.op == Op::Write) {
                double ttl = atof(at(cTtl_).c_str());
                e.expireAt = ttl > 0 ? e.ts + llround(ttl * ttlMs_) : NEVER;
            }
            return true;
        }
        return false;
    }
private:
    std::istream& in_; double tsMs_, ttlMs_; std::string header_;
    int cTs_ = -1, cKey_ = -1, cOp_ = -1, cSize_ = -1, cK_ = -1, cV_ = -1, cTtl_ = -1;
};

// ======================================================================================
// memcached `watch fetchers mutations deletions`, e.g.
//   ts=1796142898.21490 gid=6 type=item_get key=foo status=found clsid=1 cfd=28 size=5
//   ts=1796142897.919870 gid=3 type=item_store key=foo status=stored cmd=set ttl=0 clsid=1 cfd=28 size=5
//   ts=1796142898.473505 gid=20 type=deleted key=foo cmd=delete clsid=1 size=7
// Facts checked against a real memcached 1.6.24 (see tests/):
//  * the microsecond field is NOT zero padded: "898.21490" is 898.021490 s;
//  * set/add/replace/append/prepend/cas/delete/incr/touch/gat all log an `item_get` for their internal lookup,
//    on the same connection (cfd), a few microseconds before the store or deletion. Those are dropped;
//  * an internal lookup that finds nothing to store or delete (delete of a missing key, incr/decr, touch,
//    gat) looks exactly like a read and is counted as one;
//  * `ttl` is printed as an unsigned 32-bit number: an already-expired write (negative exptime) shows as ~4.29e9;
//  * flush_all and touch/gat expiry changes are not logged at all.
// ======================================================================================
class MemcachedSource : public Source {
public:
    explicit MemcachedSource(std::istream& in) : in_(in) {}
    bool next(Event& e) override {
        for (;;) {
            while (!q_.empty() && !q_.front().undecided) {
                Entry en = q_.front(); q_.pop_front();
                if (en.hasEv && !en.drop) { e = en.ev; return true; }
                if (en.drop) ++dropped;
            }
            if (eof_) { if (q_.empty()) return false; force(); continue; }
            if (q_.size() > 4096) { force(); continue; }
            readLine();
        }
    }
private:
    struct Entry { Event ev; bool hasEv = false, undecided = false, drop = false, isGet = false; int cfd = -1; ll tsUs = 0; };
    std::istream& in_; std::deque<Entry> q_; bool eof_ = false;
    std::unordered_map<int, Entry*> pending_;          // connection -> its latest undecided item_get
    std::unordered_map<uint64_t, Entry*> pendKey_;     // key -> latest undecided item_get (`deleted` lines carry no connection id)
    static constexpr ll WINDOW_US = 5000;

    void unpend(Entry* p) {
        auto a = pending_.find(p->cfd); if (a != pending_.end() && a->second == p) pending_.erase(a);
        auto b = pendKey_.find(p->ev.key); if (b != pendKey_.end() && b->second == p) pendKey_.erase(b);
    }
    void force() {
        Entry& f = q_.front();
        f.undecided = false;
        unpend(&f);
    }
    static std::string field(const std::string& s, const char* name) {
        size_t n = strlen(name);
        for (size_t p = 0; (p = s.find(name, p)) != std::string::npos; p += n) {
            if ((p == 0 || s[p - 1] == ' ') && p + n < s.size() && s[p + n] == '=') {
                size_t b = p + n + 1, e = s.find(' ', b);
                return s.substr(b, e == std::string::npos ? std::string::npos : e - b);
            }
        }
        return "";
    }
    static std::string uridecode(const std::string& s) {
        std::string o; auto hex = [](char c) { return isdigit((unsigned char)c) ? c - '0' : (tolower((unsigned char)c) - 'a' + 10); };
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) { o += char(hex(s[i + 1]) * 16 + hex(s[i + 2])); i += 2; }
            else o += s[i];
        }
        return o;
    }
    void readLine() {
        std::string line;
        if (!std::getline(in_, line)) { eof_ = true; return; }
        ++lines;
        if (line.compare(0, 3, "ts=") != 0) { ++skipped; return; }
        std::string type = field(line, "type"), key = uridecode(field(line, "key"));
        std::string ts = field(line, "ts");
        size_t dot = ts.find('.');
        if (type.empty() || ts.empty()) { ++skipped; return; }
        ll sec = atoll(ts.c_str()), usec = dot == std::string::npos ? 0 : atoll(ts.c_str() + dot + 1);   // usec is an integer, not a decimal fraction
        Entry en; en.tsUs = sec * 1000000 + usec; en.cfd = atoi(field(line, "cfd").c_str());
        en.ev.ts = sec * 1000 + usec / 1000; en.ev.key = hashKey(key); en.ev.klen = (uint32_t)key.size();
        ll size = atoll(field(line, "size").c_str());
        bool resolves = false;
        if (type == "item_get") {
            en.isGet = en.hasEv = en.undecided = true;
            en.ev.op = Op::Read; en.ev.vlen = field(line, "status") == "found" ? (uint32_t)size : 0;
        } else if (type == "item_store") {
            resolves = true;
            if (field(line, "status") == "stored") {
                std::string cmd = field(line, "cmd"); ll ttl = atoll(field(line, "ttl").c_str());
                if (ttl >= (1LL << 31)) ttl -= (1LL << 32);   // the log prints (expiry - now) as unsigned 32 bit: "already expired" arrives as ~4.29e9
                en.hasEv = true; en.ev.op = Op::Write; en.ev.vlen = (uint32_t)size;
                en.ev.expireAt = ttl > 0 ? en.ev.ts + ttl * 1000 : ttl < 0 ? en.ev.ts : NEVER;
                if (cmd == "append" || cmd == "prepend" || cmd == "incr" || cmd == "decr") en.ev.flags = F_KEEPTTL;   // these keep the item's expiry
            }
        } else if (type == "deleted") {
            resolves = true; en.hasEv = true; en.ev.op = Op::Delete;
        } else { ++dropped; return; }                  // evictions, connection events, ...
        if (type == "deleted") {                       // no cfd on these lines: pair with the latest lookup of the same key
            auto it = pendKey_.find(en.ev.key);
            if (it != pendKey_.end()) {
                Entry* p = it->second;
                if (p->undecided && en.tsUs >= p->tsUs && en.tsUs - p->tsUs <= WINDOW_US) p->drop = true;
                p->undecided = false; unpend(p);
            }
        } else {
            auto it = pending_.find(en.cfd);
            if (it != pending_.end()) {
                Entry* p = it->second;
                p->undecided = false; unpend(p);
                if (resolves && p->ev.key == en.ev.key && en.tsUs >= p->tsUs && en.tsUs - p->tsUs <= WINDOW_US) p->drop = true;
            }
        }
        q_.push_back(en);
        if (en.isGet) { pending_[en.cfd] = &q_.back(); pendKey_[en.ev.key] = &q_.back(); }
        while (!q_.empty() && q_.front().undecided && en.tsUs - q_.front().tsUs > WINDOW_US) force();
    }
};

// ---------- format detection ----------
// Looks at the first lines only. `redis-cli monitor` starts with a line that just says OK, so non-matching lines are skipped.
static inline std::string detectFormat(std::istream& in, std::string& firstLine) {
    std::string l; int seen = 0;
    while (seen < 200 && std::getline(in, l)) {
        if (l.empty() || l[0] == '#') continue;
        ++seen;
        if (firstLine.empty()) firstLine = l;
        if (l.compare(0, 3, "ts=") == 0) return "memcached";
        size_t sp = l.find(' ');
        if (isdigit((unsigned char)l[0]) && l.find(" [") != std::string::npos && sp != std::string::npos && l.find('.') < sp) return "redis";
        if (l.find(',') != std::string::npos) {
            auto c = splitCsv(l);
            if (c.size() == 7 && !c[0].empty() && isdigit((unsigned char)c[0][0])) return "twitter";
            if (seen == 1 && !c[0].empty() && isalpha((unsigned char)c[0][0])) return "csv";
        }
    }
    return "";
}
}  // namespace cl
