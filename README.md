# CacheLens

How much cache memory does this workload need? Give CacheLens a trace and one pass gives you the hit rate of an
LRU cache at **every** size, what deletes and expiry do to that estimate, and the smallest size that reaches your
target hit rate. It runs offline, writes a single-file HTML dashboard, and the numbers are exact for a byte-capacity
LRU cache under the assumptions in [PROOF.md](PROOF.md).

```sh
make                                    # builds ./cachelens (C++17, no dependencies; tested with g++ 13)
make test                               # unit, fixture and brute-force tests (also real memcached if installed)
make demo                               # three example dashboards in examples/

./cachelens analyze capture.log --target 95 --html report.html
./cachelens compare normal.csv heavy-writes.csv --target 90 --html compare.html
./cachelens validate capture.log        # research mode: brute force vs shortcut vs peak distance
```

Open `examples/analyze.html`, `compare.html` and `validate.html` to see the dashboards (they are generated from a
synthetic web-shop workload: `cachelens gen normal|churn`).

## The five features

| # | Feature | Command | Where you see it |
|---|---|---|---|
| 1 | Hit rate at every capacity | `analyze` | table + curve; `--sizes 1G,2G,4G,8G,16G` picks the rows, otherwise round numbers |
| 2 | Deletion and expiry impact | `analyze` | exact (peak distance) vs shortcut (distance now), worst overstatement, share of reads affected, share of written objects never read |
| 3 | Memory recommendation | `analyze --target 95` | smallest size that reaches it, smallest *tested* size on the table, and what the shortcut would have said |
| 4 | Workload comparison | `compare A B --target 90` | both curves, memory needed for each, the difference |
| 5 | Research validation | `validate` | one real LRU cache per capacity replayed beside the one-pass answer; mismatch counts per method; timing |

In the dashboard you can change the target hit rate and the recommendation updates (marked "≈", computed from the
plotted curve; the CLI figure is exact). Every chart has a table view, hover and keyboard (←/→) readout, and dark mode.

## Input formats

| Format | How to capture | Notes |
|---|---|---|
| `redis` | `redis-cli monitor > capture.log` (stop with Ctrl-C) | string keys only; start on an **empty** cache; `--baseline <used_memory of an empty server>` makes sizes read as `maxmemory` |
| `memcached` | `watch fetchers mutations deletions` on a connection, saved to a file | see "Memcached" below |
| `twitter` | [twitter/cache-trace](https://github.com/twitter/cache-trace) CSV, 7 columns, no header | |
| `csv` | any CSV with a header `ts,key,op,size[,ksize,vsize][,ttl]` | `op` = get/set/delete (and aliases); `--ts-unit s\|ms\|us\|ns`, `--ttl-unit` |

The format is detected from the first lines (`--format` overrides; required for stdin, `-`).
Sizes in `--sizes`, `--baseline`, `--overhead` use K/M/G/T = 1024-based; a bare number is MiB.
Nothing in a report contains your keys or values. The capture log itself does, so treat it accordingly.

### Memcached (checked against a real memcached 1.6.24)

The `watch` stream has quirks that a parser written from memory gets wrong, so the reader was built from a real capture:

* the microsecond field is not zero-padded (`ts=…898.21490` is 898.021490 s);
* `set`, `add`, `replace`, `append`, `prepend`, `cas`, `delete`, `incr`, `touch` and `gat` all log an `item_get` for an
  internal lookup. Lookups followed by a store or deletion (same connection or same key, within 5 ms) are dropped;
* **not distinguishable from a read, so counted as one:** `incr`/`decr`, `touch`, `gat`, and a `delete` of a missing key;
* `ttl` is printed as an unsigned 32-bit number (an already-expired write shows ~4.29e9); handled;
* **not logged at all:** `flush_all` and the expiry change made by `touch`/`gat`.

`tests/memcached_e2e.py` runs 16,000 commands over 4 connections against a real server and checks that the reads and
writes recovered are exactly the ones sent. Item size is `key + value + 59` bytes (the 1.6 header, verified against
`stats bytes`); slab-class rounding and per-class LRUs are **not** modelled, so treat memcached sizes as approximate.

## What was checked, and what was not

| Check | Result |
|---|---|
| Random workloads (deletes, expiry, size changes, NX/XX/KEEPTTL, flush) vs one real LRU cache per size, 3,000 workloads, 9.6M comparisons | peak distance wrong: **0**; shortcut wrong: 171,781 |
| New `cachelens` vs the earlier `redis_sizer` on two real Redis 7.0 captures | all 20 table cells and both recommendations identical |
| Twitter-format ingestion vs the earlier `lru_gap` on a synthetic trace with deletes, expiry, adds, incr | same reads, deletes, expiries, brute-force hit rate (20.355%) and shortcut (20.407%) at the same capacity |
| Real Redis 7.0.15 with `maxmemory` limits, default expiry, 5 samples, `batch` workload, run through `cachelens` (`tools/validate_redis.py`) | mean error **0.67 pts** (max 1.46); the shortcut 7.88 pts (max 10.86) |
| Same, `shop` workload | 0.97 pts (max 1.32); the shortcut 0.98 (max 1.32), since this workload barely deletes |
| Real memcached, 16k commands | reads and writes exact; deletes within 0.5% (memcached expires on whole seconds) |

Not checked, and worth knowing before you rely on a number:

* All real-server checks use **synthetic** workloads written for these tests. No production trace has been run through it here.
* Redis is a *sampled* LRU, so the prediction is approximate there (errors above); Redis item sizes come from a model
  that was checked on one load (about 2% low).
* Memcached has slab allocation and per-class LRUs; there is no capacity-limited memcached validation yet.
* The method assumes a refill after a miss keeps the old expiry (PROOF.md, A3). If your application starts a new TTL on
  every refill, no single-pass method is exact (the measured error on one synthetic workload was 0.1–0.5 pts).
* Capacities are rounded up to 16 significant bits (0.0015%), so a prediction can only be a hair pessimistic.
* Novelty of the underlying result is **not established**; see PROOF.md section 6 and 8 (Thompson & Smith is unread).

## Cost

One pass, no sampling, so memory grows with the number of live keys (about 180–280 bytes per key in the engine, plus the
analyzer's per-object bookkeeping). Measured here: about 1.2 µs per event in the engine alone; `analyze` on an
837,000-event trace takes about 3 s including the analysis.
`validate` keeps up to `--max-events` (default 2,000,000) events in memory and runs one brute-force cache per size.

## Layout

```
include/lru_curve.hpp   the engine: peak-distance segment tree (from PROOF.md; one added expire() callback)
include/trace.hpp       readers: redis, memcached, twitter, csv
include/model.hpp       what each event does (A1-A4 of PROOF.md); observers hook in here
include/analysis.hpp    histograms, curves, recommendation, delete/expiry impact, grids
include/bruteforce.hpp  one real LRU cache per capacity; the random self-test
include/report.hpp      text, JSON, HTML output;  assets/dashboard.html is the page, embedded at build time
src/main.cpp            the command line
tests/                  run_tests.sh, memcached_e2e.py, fixtures/
tools/                  replay.cpp, validate_redis.py (real Redis, capacity-limited servers)
research/, results/, PROOF.md, legacy/redis_sizer.cpp   the earlier research code, evidence and the regression baseline
```

`cachelens analyze --json` writes every number (including 700 curve points per workload) for use in your own tooling.
