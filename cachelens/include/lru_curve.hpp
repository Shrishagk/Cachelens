// LruCurve: one pass over a cache workload gives, for every read of a live key, the
// smallest byte-capacity LRU cache that would have served it - with deletes, TTL
// expiry and size changes. The segment tree below IS the algorithm.
//
// Leaves are ordered by last use. A leaf holds
//   add  = bytes at or above that item in recency order right now
//   peak = the highest value "add" has reached since the item was last used
// Internal nodes hold the same pair as a pending (lazy) update.
// Memory is proportional to the number of live items (dead slots are compacted).
#pragma once
#include <algorithm>
#include <cstdint>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

class LruCurve {
public:
    using ll = long long;
    struct Distance { ll peak; ll now; };   // peak = correct answer, now = naive answer
    static constexpr ll NEVER = -1;

    explicit LruCurve(size_t minSlots = 1024) : minSlots_(minSlots) { resize(minSlots_); }

    // Ask before touching the key. Returns false if the key is not live.
    bool distance(uint64_t key, Distance& d) {
        auto it = items_.find(key);
        if (it == items_.end()) return false;
        int leaf = n_ + it->second.pos;
        pushPath(leaf);
        d = {peak_[leaf], add_[leaf]};
        return true;
    }

    // The key becomes most recently used, with this size and expiry time.
    void touch(uint64_t key, ll size, ll expireAt) {
        if (next_ == n_) compact();
        auto it = items_.find(key);
        if (it != items_.end()) {
            Item& x = it->second;
            rangeAdd(0, x.pos, size - x.size);   // older items: x changed size
            rangeAdd(x.pos + 1, next_, size);    // newer items: x is now above them
            alive_[x.pos] = 0;
            bytes_ -= x.size;
            if (x.expireAt != NEVER) timers_.erase({x.expireAt, key});
        } else {
            rangeAdd(0, next_, size);
        }
        int leaf = n_ + next_;
        pushPath(leaf);
        add_[leaf] = peak_[leaf] = size;         // fresh history
        alive_[next_] = 1;
        slotKey_[next_] = key;
        items_[key] = {next_, size, expireAt};
        bytes_ += size;
        if (expireAt != NEVER) timers_.insert({expireAt, key});
        ++next_;
    }

    // Delete: older items lose these bytes from "now", but their past peaks stay.
    void erase(uint64_t key) {
        auto it = items_.find(key);
        if (it == items_.end()) return;
        Item x = it->second;
        rangeAdd(0, x.pos, -x.size);
        alive_[x.pos] = 0;
        bytes_ -= x.size;
        if (x.expireAt != NEVER) timers_.erase({x.expireAt, key});
        items_.erase(it);
    }

    // Remove everything whose expiry time has arrived. Returns how many.
    size_t expire(ll now) {
        return expire(now, [](uint64_t, ll) {});
    }
    // Same, and tell the caller which key (and how many bytes) went away, in expiry order.
    template <class F> size_t expire(ll now, F&& onExpire) {
        size_t count = 0;
        while (!timers_.empty() && timers_.begin()->first <= now) {
            uint64_t key = timers_.begin()->second;
            ll size = items_[key].size;
            erase(key);
            onExpire(key, size);
            ++count;
        }
        return count;
    }

    void clear() { items_.clear(); timers_.clear(); bytes_ = 0; resize(minSlots_); }
    bool lookup(uint64_t key, ll& size, ll& expireAt) const {
        auto it = items_.find(key);
        if (it == items_.end()) return false;
        size = it->second.size; expireAt = it->second.expireAt;
        return true;
    }
    size_t live() const { return items_.size(); }
    ll liveBytes() const { return bytes_; }
    size_t slots() const { return n_; }
    size_t compactions() const { return compactions_; }

private:
    struct Item { int pos; ll size; ll expireAt; };

    void resize(size_t want) {
        n_ = 1;
        while ((size_t)n_ < want) n_ *= 2;
        add_.assign(2 * (size_t)n_, 0);
        peak_.assign(2 * (size_t)n_, 0);
        alive_.assign(n_, 0);
        slotKey_.assign(n_, 0);
        next_ = 0;
    }
    // apply "history p, then total change a" on top of node v
    void apply(int v, ll a, ll p) { peak_[v] = std::max(peak_[v], add_[v] + p); add_[v] += a; }
    void pushPath(int leaf) {
        for (int h = 31 - __builtin_clz(n_); h > 0; --h) {
            int v = leaf >> h;
            apply(2 * v, add_[v], peak_[v]);
            apply(2 * v + 1, add_[v], peak_[v]);
            add_[v] = peak_[v] = 0;
        }
    }
    void rangeAdd(int l, int r, ll d) {          // slots [l, r)
        if (l >= r || d == 0) return;
        l += n_; r += n_;
        pushPath(l); pushPath(r - 1);            // older pending updates must stay below
        ll p = std::max(d, 0LL);
        for (; l < r; l /= 2, r /= 2) {
            if (l & 1) apply(l++, d, p);
            if (r & 1) apply(--r, d, p);
        }
    }
    // Rebuild with live slots only; amortised O(log live) per operation.
    void compact() {
        struct Kept { uint64_t key; ll now, peak; };
        std::vector<Kept> kept;
        kept.reserve(items_.size());
        for (int i = 0; i < next_; ++i)
            if (alive_[i]) { pushPath(n_ + i); kept.push_back({slotKey_[i], add_[n_ + i], peak_[n_ + i]}); }
        resize(std::max(minSlots_, 2 * kept.size() + 2));
        for (const Kept& k : kept) {
            add_[n_ + next_] = k.now; peak_[n_ + next_] = k.peak;
            alive_[next_] = 1; slotKey_[next_] = k.key;
            items_[k.key].pos = next_++;
        }
        ++compactions_;
    }

    size_t minSlots_, compactions_ = 0;
    ll bytes_ = 0;
    int n_ = 0, next_ = 0;
    std::vector<ll> add_, peak_;
    std::vector<char> alive_;
    std::vector<uint64_t> slotKey_;
    std::unordered_map<uint64_t, Item> items_;
    std::set<std::pair<ll, uint64_t>> timers_;
};
