// model.hpp - what each event does to the cache, in one place.
//
// The model is the "world" of PROOF.md section 2: byte-capacity LRU where every use moves the item to the
// front, deletes and expiry free memory at once, and the stream of events does not depend on the capacity.
// Observers see what happens; the analyzer builds hit-rate curves from it and the validator replays the same
// callbacks into one brute-force LRU cache per capacity.
#pragma once
#include <functional>
#include <unordered_map>
#include <utility>
#include "lru_curve.hpp"
#include "trace.hpp"

namespace cl {

class Model {
public:
    enum class Put { Insert, Replace, Hit, Touch, Fill };   // how an item became the most recently used
    enum class Why { Delete, Expire, Replace, Flush };      // how an item stopped being live

    struct Observer {
        virtual ~Observer() {}
        // A read arrived. live == false: the key is not live, so it misses at every capacity.
        // peak/now are the two distances (only meaningful when live). counted == false during warm-up.
        virtual void read(bool counted, bool live, ll peak, ll now) { (void)counted; (void)live; (void)peak; (void)now; }
        virtual void hit(uint64_t key) { (void)key; }                           // the read was of a live key
        virtual void put(uint64_t key, ll size, Put how) { (void)key; (void)size; (void)how; }
        virtual void remove(uint64_t key, ll size, Why why) { (void)key; (void)size; (void)why; }
        virtual void clear() {}
    };

    struct Config {
        SizeModel sizes;
        bool fillOnMiss = false;       // a read that carries a value size, for a key not live, makes it live
        ll warmupMs = 0;               // reads in the first warmupMs are not counted
        size_t minSlots = 1024;        // engine slots; tests use a tiny value to force compaction
    };

    explicit Model(const Config& c, Observer* o = nullptr) : cfg(c), obs(o), curve(c.minSlots) {}

    void apply(const Event& e) {
        ++events;
        if (start < 0) start = e.ts;
        if (e.ts > clock) clock = e.ts;                    // logs from several threads may step back a little
        expired += curve.expire(clock, [&](uint64_t k, ll size) {
            lens_.erase(k);
            if (obs) obs->remove(k, size, Why::Expire);
        });
        switch (e.op) {
        case Op::Tick: break;
        case Op::Read: read(e); break;
        case Op::Write: write(e); break;
        case Op::Delete: {
            ll size = 0, exp = NEVER;
            if (curve.lookup(e.key, size, exp)) ++deletes;
            drop(e.key, Why::Delete);
            break;
        }
        case Op::SetTtl: setTtl(e); break;
        case Op::Flush:
            if (obs) obs->clear();
            curve.clear(); lens_.clear(); ++flushes;
            break;
        }
        maxLiveBytes = std::max(maxLiveBytes, curve.liveBytes());
        maxLiveItems = std::max(maxLiveItems, curve.live());
    }

    Config cfg;
    Observer* obs;
    LruCurve curve;
    ll events = 0, reads = 0, liveReads = 0, writes = 0, deletes = 0, expired = 0, flushes = 0, skipped = 0;
    ll largest = 0, maxLiveBytes = 0, start = -1, clock = 0;
    size_t maxLiveItems = 0;

private:
    std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> lens_;   // Redis only: key and value length, to re-cost an item when its TTL changes

    void drop(uint64_t key, Why why) {
        ll size = 0, exp = NEVER;
        if (curve.lookup(key, size, exp) && obs) obs->remove(key, size, why);
        curve.erase(key);
        lens_.erase(key);
    }
    void install(uint64_t key, ll klen, ll vlen, ll size, ll expireAt, Put how) {
        largest = std::max(largest, size);
        if (cfg.sizes.redis) lens_[key] = {(uint32_t)klen, (uint32_t)vlen};
        curve.touch(key, size, expireAt);
        if (obs) obs->put(key, size, how);
    }
    void read(const Event& e) {
        bool counted = clock - start >= cfg.warmupMs;
        if (counted) ++reads;
        LruCurve::Distance d;
        if (!curve.distance(e.key, d)) {                   // not live: misses at every capacity
            if (obs) obs->read(counted, false, 0, 0);
            if (cfg.fillOnMiss && e.vlen > 0) {
                ll size = cfg.sizes(e.klen, e.vlen, false);
                if (size > 0) install(e.key, e.klen, e.vlen, size, NEVER, Put::Fill);
            }
            return;
        }
        if (counted) ++liveReads;
        if (obs) { obs->read(counted, true, d.peak, d.now); obs->hit(e.key); }
        ll size = 0, exp = NEVER; curve.lookup(e.key, size, exp);
        if (e.vlen > 0) size = cfg.sizes(e.klen, e.vlen, exp != NEVER);   // the log shows the value size: trust it
        largest = std::max(largest, size);
        curve.touch(e.key, size, exp);                     // present again at every capacity (cache-aside refill, same expiry)
        if (obs) obs->put(e.key, size, Put::Hit);
    }
    void write(const Event& e) {
        ll oldSize, oldExp; bool exists = curve.lookup(e.key, oldSize, oldExp);
        if ((e.flags & F_NX) && exists) {                  // SET NX on a live key: nothing is written, but the key is used
            curve.touch(e.key, oldSize, oldExp);
            if (obs) obs->put(e.key, oldSize, Put::Touch);
            return;
        }
        if ((e.flags & F_XX) && !exists) return;
        ll expireAt = e.expireAt;
        if ((e.flags & F_KEEPTTL) && exists) expireAt = oldExp;
        ++writes;
        if (expireAt != NEVER && expireAt <= clock) { drop(e.key, Why::Replace); return; }   // written already expired
        ll size = cfg.sizes(e.klen, e.vlen, expireAt != NEVER);
        if (size <= 0) { ++skipped; return; }
        if (exists && obs) obs->remove(e.key, oldSize, Why::Replace);
        install(e.key, e.klen, e.vlen, size, expireAt, exists ? Put::Replace : Put::Insert);
    }
    void setTtl(const Event& e) {                          // EXPIRE / PERSIST: needs a live key, uses it, may change its cost
        ll size = 0, exp = NEVER;
        if (!curve.lookup(e.key, size, exp)) return;
        if (e.expireAt != NEVER && e.expireAt <= clock) { drop(e.key, Why::Delete); return; }
        auto it = lens_.find(e.key);
        ll ns = it != lens_.end() ? cfg.sizes(it->second.first, it->second.second, e.expireAt != NEVER) : size;
        largest = std::max(largest, ns);
        curve.touch(e.key, ns, e.expireAt);
        if (obs) obs->put(e.key, ns, Put::Touch);
    }
};

}  // namespace cl
