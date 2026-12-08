"""Usage: compare.py ours.txt theirs.csv
ours.txt: capacity reads total_requests truth_hits drop_hits hwm_hits (from lru_gap --dump)
theirs.csv: cache_size,miss_ratio (from the authors' OlkenPlusPlus)"""
import bisect
import sys

theirs = {}
for line in open(sys.argv[2]):
    if line.strip():
        size, miss = line.strip().split(",")
        theirs[int(size)] = float(miss)
sizes = sorted(theirs)
print(" capacity_B  real_LRU%  authors_code%  this_method%  authors-real")
worst = worst_ours = from_shortcut = 0.0
for line in open(sys.argv[1]):
    cap, reads, total, truth, drop, hwm = map(int, line.split())
    miss = theirs[sizes[bisect.bisect_right(sizes, cap) - 1]]
    authors = 100 * (1 - miss) * total / reads
    real, ours = 100 * truth / reads, 100 * hwm / reads
    worst = max(worst, abs(authors - real))
    worst_ours = max(worst_ours, abs(ours - real))
    from_shortcut = max(from_shortcut, abs(authors - 100 * drop / reads))
    print(f"{cap:11d}  {real:9.3f}  {authors:13.3f}  {ours:12.3f}  {authors - real:+.3f}")
print(f"largest gap from real LRU: authors' code {worst:.3f} points, this method {worst_ours:.3f} points")
print(f"largest gap between authors' code and the current-distance shortcut: {from_shortcut:.5f} points")
