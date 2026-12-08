# LRU hit-rate curves with deletes and expiry: proof, evidence, novelty

Status on 2026-12-01.

## Verdict

| Question | Answer |
|---|---|
| Does the method work? | **Yes, under the four assumptions in section 2.** It has a proof and passes three kinds of check. |
| Is it genuinely new? | **Not established.** Part of the idea is old. For the narrow claim in section 6, I found no earlier publication, but the closest old work is still unread. |
| How big is it? | A short note or workshop paper. On the real trace samples the gain is tiny. |

## 1. The claim

A cache holds at most `C` bytes and evicts the least recently used item. Items can be
deleted, can expire and can change size. For each item `x`, keep its **peak distance**:

> the largest value that "bytes of live items at or above `x` in recency order" has
> reached since `x` was last used.

Then, for **every** `C` at once, `x` is in the cache exactly when it is live and its peak
distance is at most `C`. So one pass over a workload gives the hit rate of all cache
sizes, and a segment tree keeps all peak distances in amortised O(log n) time per event.

The shortcut takes the bytes at or above `x` **now**, as if a deleted item had never
existed. That is wrong: freeing space does not bring back what was already evicted.

**Four-request counterexample** (every item has size 1, cache size 2):
write A, write B, write C (expires at time 3), read A at time 5.

* Real cache: writing C evicts A. C later expires. Reading A is a **miss**.
* Current distance: C is gone, so only B and A remain: distance 2, predicts a **hit**.
* Peak distance: it reached 3 when C was written, so it predicts a **miss**.

## 2. Assumptions

| | Assumption | If it fails |
|---|---|---|
| A1 | Byte-capacity LRU: every use (hit, refill or write) moves the item to the front with its current size, then items leave from the back until the total is at most `C`. | Sampled LRU (Redis) is only approximated: see 5.4. LFU and others are not covered. |
| A2 | Delete or expiry frees the item at once and brings nothing back. | A system that frees expired items only when they are next touched behaves differently. |
| A3 | Which events happen, and each item's size and expiry after them, do not depend on `C`. A refill after a miss keeps the old expiry time. | If a refill starts a **new** TTL, no single-pass distance can be exact: see 3.5 and 5.6. |
| A4 | `C` is at least the size of the largest item. | A real cache rejects the oversized item; this model does not. |

## 3. Proof

### 3.1 Definitions

`L(t)` is the list of live items after event `t`, most recently used first. Live means
written and not since deleted or expired. `s(x) > 0` is the size of `x`. `A_t(x)` is the total
size of the items in `L(t)` from the front down to and including `x`. If `x` was last used
at event `u`, its peak distance is `P_t(x) = max { A_τ(x) : u ≤ τ ≤ t }`.
Let `S_C(t) = { x in L(t) : P_t(x) ≤ C }`.

### 3.2 Lemma: `S_C(t)` is a prefix of `L(t)`

Take live `x` and `y`, with `y` used less recently than `x`. Let `u` be the last use of
`x`. From `u` to `t` both stay live, neither order nor size of the two changes, and `y` is
below `x`. So `A_τ(y) ≥ A_τ(x) + s(y)` for every such `τ`. The window of `y` contains the
window of `x`, so `P_t(y) ≥ P_t(x) + s(y) > P_t(x)`. Hence if `y` is in `S_C`, every
more recent `x` is too. ∎

### 3.3 Theorem: the cache of size `C` after event `t` holds exactly `S_C(t)`, in the order of `L(t)`

By induction over events. Both sides start empty. Assume it holds before an event; `L`,
`A`, `P`, `S` are the values before it and `L'`, `A'`, `P'`, `S'` after it.

**Remove `z`** (delete or expiry). By A2 the cache loses `z` only. For any other `x`,
`A'(x) ≤ A(x)`, because at most `s(z)` was taken from above it. Since `A(x) ≤ P(x)`, the
maximum does not change: `P'(x) = P(x)`. So `S' = S − {z}`, matching the cache. Removing
an item that is not live changes nothing.

**Use `z` with size `s`** (hit, refill or write; `s ≤ C` by A4). Then `L'` is `z` followed
by `L − {z}`. By the lemma and induction, the cache is a prefix `S` of `L`, so `S − {z}`
is a prefix of `L − {z}`. Therefore the list before eviction, `z` followed by `S − {z}`,
is a prefix of `L'`. Eviction keeps its longest prefix of total size at most `C`. For `x`
in that list, the total down to `x` is exactly `A'(x)`. So the new cache is `z` together
with every `x` in `S − {z}` having `A'(x) ≤ C`.

On the other side, `P'(z) = s ≤ C`, so `z` is in `S'`. For `x ≠ z`,
`P'(x) = max(P(x), A'(x))`, so `x` is in `S'` exactly when `x` is in `S` and `A'(x) ≤ C`.
The two sets are equal. Order is the order of `L'` on both sides. ∎

Several events at the same instant are applied one after another.

### 3.4 Consequences

1. A read at capacity `C` hits **iff** the item is live and its peak distance is at most
   `C`. A histogram of peak distances is therefore the hit-rate curve.
2. Peak distance is never smaller than current distance. So under A1–A4 the shortcut can
   only **overstate** the hit rate.

### 3.5 Why A3 cannot be dropped

Items of size 1. Write A with TTL 4 at time 1 (expires at 5), write B at 2 and C at 3
with long TTLs, read A at 4 and at 5. A refill starts a new TTL.

* Cache of size 3: A is a hit at 4, expires at 5, so the read at 5 **misses**.
* Cache of size 2: A misses at 4 and is refilled until 8, so the read at 5 **hits**.

A smaller cache hits where a larger one misses, so "hit iff some number ≤ C" is
impossible. Chu (2025, Table 4.2) published an example of this kind.

### 3.6 The data structure

Leaves are items in order of last use. Each leaf stores `(add, peak) = (A(x), P(x))`.

| Event | Update |
|---|---|
| remove `z` | add `−s(z)` to all older leaves |
| use `z`, new item | add `s` to all leaves; append `z` with `(s, s)` |
| use `z`, existing item of old size `o` | add `s − o` to older leaves, `s` to newer leaves; append `z` with `(s, s)` |

A pending update on an internal node is a pair `(a, p)`: the total of a sequence of
additions, and the highest running total in that sequence (at least 0). One addition `d`
is `(d, max(d, 0))`. Applying a later pair `(a, p)` on top of `(add, peak)` gives
`(add + a, max(peak, add + p))`. This composition is associative, and the code pushes
older pairs down before applying a newer one, so each leaf sees the updates in order.

Dead slots are removed by rebuilding when the leaves run out. At least half the slots are
free after a rebuild, so the cost is amortised O(log n) per use. Space is O(m), where `m`
is the largest number of items live at once. Expiry times sit in an ordered set, O(log n)
per change.

The whole structure is `lru_curve.hpp`. The tree is not beside the algorithm: it holds the
only copy of the distances.

## 4. Minimum requirements for "it works and it is new"

| ID | Requirement | State |
|---|---|---|
| R1 | A precise claim with its assumptions | Done (sections 1, 2) |
| R2 | A proof | Written (section 3). **Not yet checked by another person** |
| R3 | No mismatch against a brute-force reference, random and real traces | Done (5.1, 5.2) |
| R4 | A counterexample to the shortcut, reproduced on published code | Done (5.3) |
| R5 | Measured time and memory | Done (5.5) |
| R6 | Comparison with a real system | Done, synthetic workloads only (5.4) |
| N1 | Exact statement of what is claimed new and what is not | Done (section 6) |
| N2 | Table of the closest work and how it differs | Done (section 7) |
| N3 | Closest unread work read in full | **Not done** |
| N4 | All papers citing the two closest works checked | **Not done** (only web searches) |
| N5 | An outside expert, and the authors affected, consulted | **Not done** |
| N6 | Peer review | **Not done** |

Novelty cannot be proved by searching. N1–N6 are what makes a claim of novelty credible,
and N3–N6 need you.

## 5. Evidence

Here "truth" means a direct simulation of one LRU cache per size, except in 5.4.

### 5.1 Random workloads

| Check | Comparisons | Peak distance wrong | Current distance wrong |
|---|---|---|---|
| `lru_gap --random 5000` | 44,267,767 | **0** | 877,759, all overstating hits |
| `redis_sizer --selftest 3000` (68,671 tree rebuilds) | 28,246,571 | **0** | 257,931 |

### 5.2 Twitter cache-trace samples

`github.com/twitter/cache-trace`, `samples/2020Mar`, commit `1c50367`, up to 20 cache
sizes per trace. 53 of 54 files contain reads.

* Peak distance: **0 mismatches in 489,890,338 comparisons**.
* Only 24 of the 53 have any delete or expiry.
* The shortcut's worst error is **+0.17 points** (cluster005); 52 of 53 stay below 0.01.

So on these samples the correction hardly matters. Per trace: `results/twitter_samples.txt`.

A synthetic stress test (permanent items plus a share of 5-second one-off writes):

| Short-TTL share of requests | 0% | 10% | 30% | 50% |
|---|---|---|---|---|
| Shortcut's worst error, points | 0 | 0.06 | 0.46 | 1.35 |

### 5.3 Published code

The `OlkenPlusPlus` class of the TTLs Matter authors (EuroSys 2024), commit `f076b4e`,
unmodified. One third-party min-heap type could not be downloaded here and was replaced by
a small stand-in (`research/olkenpp/MinHeapStandIn.cs`).

* On the four-request counterexample it reports a miss ratio of **0.75** at size 2. An LRU
  cache that frees expired items gives **1.0**.
* On the 50% stress workload its output equals the current-distance shortcut. Largest gap
  from the simulated cache: **1.35 points**. Peak distance: 0.

The paper calls Olken++ exact. The authors may intend a different cache model; they have
not been asked. Reproduce with `research/reproduce_olkenpp.sh`; output in
`results/olkenpp.txt`.

### 5.4 A real Redis 7.0.15 server

One `MONITOR` log from an unlimited server gives the prediction. The same requests then run
against servers limited to 6, 8, 10, 12, 15 and 18 MiB (sizes fixed beforehand),
`allkeys-lru`, 150 s at 2,000 requests/s, first 40 s not counted. Errors are in points of
hit rate, mean (largest). Both workloads are synthetic and were written for this test.
`shop` has reads, expiring sessions and deletes. `batch` adds a job that writes 6,000
temporary keys and deletes them seconds later.

| Redis settings | Workload | Peak distance | Current distance |
|---|---|---|---|
| eager expiry*, 10 samples | shop | 0.31 (0.44) | 0.31 (0.44) |
| eager expiry*, 5 samples | shop | 0.46 (0.63) | 0.46 (0.63) |
| eager expiry*, 10 samples | batch | **0.33 (0.62)** | 7.90 (10.51) |
| eager expiry*, 5 samples | batch | **0.60 (1.22)** | 7.91 (10.70) |
| **Redis defaults**, 5 samples | shop | 0.97 (1.22) | 0.98 (1.22) |
| **Redis defaults**, 5 samples | batch | **0.62 (1.23)** | 7.96 (10.84) |

\* `--hz 100 --active-expire-effort 10`, which reclaims expired keys sooner than Redis does
by default and so is closer to A2.

* `batch` separates the two methods clearly. `shop` does not separate them at all.
* With default settings the `shop` error is about twice as large. The likely reason, not
  isolated here, is that expired keys occupy memory longer.
* The memory model was checked on one load: about 2% below Redis's own figure. It was not
  adjusted to improve these results.
* Full tables: `results/`.

### 5.5 Cost

`research/bench.cpp`, one run each, one thread, Intel Xeon 2.3 GHz virtual machine,
g++ 13 `-O2`. Time per request and extra memory per live key.

| Live keys | This method: every size, one pass | Simulating 20 sizes | Simulating 1 size |
|---|---|---|---|
| 9,400 | 0.33 µs, 277 B | 2.5 µs, 998 B | 0.06 µs, 120 B |
| 94,000 | 0.63 µs, 211 B | 6.6 µs, 979 B | 0.25 µs, 97 B |
| 950,000 | 1.22 µs, 194 B | 10.1 µs, 971 B | 0.35 µs, 92 B |
| 3,900,000 | 1.74 µs, 179 B | not run | not run |

Per request it is about 2.5 to 5.5 times slower than simulating one size and 8 to 10 times
faster than simulating 20, while covering every size. `redis_sizer` processed
the captured logs at 690,000–800,000 commands/s using 13 MiB. There is no sampling, so
memory grows with the number of live keys.

### 5.6 Breaking A3

`research/ttl_refill.cpp`, one synthetic workload, 8 cache sizes. Error of the predicted
hit rate, mean (largest), in points.

| TTL | Refill keeps the expiry | Refill starts a new TTL |
|---|---|---|
| 30 s | 0 (0) | 0.20 (0.52) |
| 120 s | 0 (0) | 0.15 (0.30) |
| 600 s | 0 (0) | 0.10 (0.47) |

This is a measurement, not a bound.

### 5.7 Sampling (preliminary, not a claim)

Sampling a fraction of the keys is the usual way to save memory. In 40 trials at 1%
sampling, peak distance picked up an extra bias of −0.16 to −0.27 points relative to the
shortcut on the 30% and 50% stress workloads, as large as or larger than the error being
fixed.
Ordinary sampling error was far larger in the same test (about −6 points, with only some
200 long-lived keys sampled). This is an open question that needs larger traces.
Output: `results/sampling.txt`.

## 6. What is claimed new, and what is not

**Not new**

* Handling deletions in stack simulation. It is an old topic, and for equal-size items the
  idea of leaving a hole where the deleted item was is known. Equal sizes are not claimed.
* **Approximate** curves with deletes and variable sizes (Enhanced AET).
* A segment tree that tracks historic maxima. It is a standard technique.
* The fact that TTL reset on refill breaks inclusion (Chu 2025).

**Claimed, provisionally**

1. For byte-capacity LRU with delete, expiry and size changes under A1–A4, the peak byte
   distance characterises every cache size **exactly**, with the proof above and a one-pass
   O(log n) implementation.
2. The published Olken++ code is not exact for that model when items expire.

"Provisionally" means: not found in the sources below. The search was limited.

**Biggest risk.** Thompson and Smith studied stack algorithms with block deletion in
1987–1989. If their rule already is a maximum distance that carries over to variable
sizes, claim 1 is much weaker or gone. Their report is a scanned file that I could not
read.

## 7. Closest work

Most of these were read through a web tool that returns a summary of a page, not the page
itself. **Read the originals before citing them.**

| Work | What it covers | Difference from claim 1 | How far it was checked |
|---|---|---|---|
| [Thompson & Smith, Berkeley report, 1987](https://www2.eecs.berkeley.edu/Pubs/TechRpts/1987/6215.html) | Stack algorithms with write-back and block deletion | **Unknown** | Abstract only |
| [Kelly & Reeves, 2000](https://web.eecs.umich.edu/~tpkelly/papers/WCW5_Kelly_Reeves_published.pdf) | One pass, variable sizes | Says expiry is not supported | Text, via web tool |
| [Pan et al., Enhanced AET](https://pacman.cs.tsinghua.edu.cn/npc2018/papers/Lightweight.pdf), [AETLib](https://github.com/pancheng111/aetlib) | Variable sizes, update, delete | Approximate model | Summaries of early manuscript and library notes; journal version (2021) to be read |
| [Sultan et al., TTLs Matter, 2024](https://www.eecg.toronto.edu/~stumm/Papers/Sultan-EuroSys24.pdf) | Olken++ with TTL | Removes expired items (current distance) | Paper by summary; code directly |
| [Sultan, PhD thesis, 2024](https://www.eecg.toronto.edu/~stumm/Theses/Sultan-PhD24.pdf) | Same line of work | No maximum distance seen | Parts, by automated summary |
| [Shakiba et al., Kosmo, 2024](https://www.usenix.org/system/files/fast24-shakiba.pdf) | Many policies, TTL | Sampled; leaves expired items out | Automated summary |
| [Chu, MASc thesis, 2025](https://www.eecg.utoronto.ca/~stumm/Theses/Chu-MASc25.pdf) | Shows LRU with TTL reset is not a stack algorithm | Outside A3; consistent with 3.5 | Most of it, by automated summary |
| [Increment-and-Freeze, 2023](https://etwest.github.io/assets/papers/2023_Increment_and_Freeze.pdf) | Fast exact LRU curves | Does not model deletes | Summary |
| [US patent 12411777](https://patents.google.com/patent/US12411777) | TTL-aware counters | No holes or maximum distance seen | Most of it |
| [US patent 12204452](https://image-ppubs.uspto.gov/dirsearch-public/print/downloadPdf/12204452) | Variable-sized blocks | Unknown | Scanned, unread |

## 8. What is left for you, in order

1. Get Thompson and Smith, "Efficient (stack) algorithms for analysis of write-back and
   sector memories" (ACM TOCS, 1989) and Thompson's 1987 dissertation. Look for how a
   deletion changes stack depth. This decides claim 1.
2. Read the journal version of Enhanced AET (ACM Transactions on Storage, 2021).
3. Use "cited by" on both TTLs Matter and the Thompson–Smith paper.
4. Ask a faculty member to check section 3.
5. Send the TTLs Matter authors the four-request example and ask which cache model they
   intend.
6. Before writing a paper: measure on real traces that are heavy in deletes and expiry.
   Without that, a reviewer can fairly say the correction does not matter in practice.

## 9. Reproduce

```sh
make && make test                 # 5.1
./lru_gap --churn                 # 5.2 stress table
./lru_gap --sample                # 5.7
./lru_gap path/to/cluster005      # 5.2, one trace file
sh research/reproduce_olkenpp.sh  # 5.3  (needs git and the .NET 8 SDK)
make validate                     # 5.4  (needs redis-server, about 11 minutes)
python3 validate.py --defaults    # 5.4  default settings, about 6 minutes
make bench ttl_refill && ./ttl_refill && ./bench 100000 curve     # 5.5, 5.6
```
