#!/bin/sh
# CacheLens tests. Run from the project root:  make test
set -e
CL=./cachelens
T=$(mktemp -d)
fail=0
check() {   # check NAME FILE FORMAT key=expected ...
    name=$1; file=$2; fmt=$3; shift 3; bad=0
    $CL analyze "$file" --format "$fmt" --json "$T/o.json" >/dev/null
    for kv in "$@"; do
        k=${kv%%=*}; v=${kv#*=}
        got=$(python3 -I -c "import json,sys; d=json.load(open('$T/o.json'))['workloads'][0]['stats']; print(d['$k'])")
        if [ "$got" != "$v" ]; then echo "FAIL $name: $k = $got, expected $v"; fail=1; bad=1; fi
    done
    [ $bad -eq 0 ] && echo "ok   $name"
}

echo "== engine and model against brute force (random workloads: deletes, expiry, size changes, NX/XX/KEEPTTL, flush)"
$CL selftest 3000

echo "== trace readers (fixtures)"
check "redis (leading OK line, MGET, SETEX, expiry, unsupported HSET)" tests/fixtures/redis_sample.monitor redis reads=6 liveReads=3 writes=2 deletes=1 expired=1
check "twitter" tests/fixtures/twitter_sample.csv twitter reads=3 liveReads=1 writes=2 deletes=1 expired=1
check "generic csv" tests/fixtures/generic_sample.csv csv reads=2 liveReads=1 writes=1
# memcached: 9 reads, 4 writes (n, prepend, two already-expired), 1 delete; internal lookups dropped; unpadded microseconds
check "memcached (real 1.6.24 lines)" tests/fixtures/memcached_sample.watch memcached reads=9 writes=4 deletes=1

echo "== format detection"
for f in redis_sample.monitor:redis twitter_sample.csv:twitter generic_sample.csv:csv memcached_sample.watch:memcached; do
    file=${f%%:*}; want=${f#*:}
    got=$($CL analyze tests/fixtures/$file | head -3 | grep -o "(\w* format" | tr -d '(' | cut -d' ' -f1)
    if [ "$got" != "$want" ]; then echo "FAIL detect $file: $got"; fail=1; else echo "ok   detect $file -> $got"; fi
done

echo "== brute-force validation on generated workloads (exit status 1 on any mismatch)"
$CL gen normal -o $T/normal.csv --requests 150000 >/dev/null
$CL gen churn  -o $T/churn.csv  --requests 150000 --period 10 >/dev/null
$CL validate $T/normal.csv --points 8 | tail -3
$CL validate $T/churn.csv  --points 8 | tail -3

echo "== options"
$CL compare $T/normal.csv $T/churn.csv --target 85 | tail -4
$CL analyze $T/churn.csv --sizes 2M,4M,8M --target 80 --html $T/r.html --json $T/r.json --csv $T/r.csv >/dev/null
test -s $T/r.html && test -s $T/r.json && test -s $T/r.csv && echo "ok   html/json/csv written"
python3 -I -c "import json; json.load(open('$T/r.json'))" && echo "ok   json parses"

if command -v memcached >/dev/null 2>&1; then
    echo "== real memcached end to end"
    python3 tests/memcached_e2e.py $CL
else
    echo "(skipping the real-memcached test: memcached is not installed)"
fi
rm -rf $T
if [ $fail -ne 0 ]; then echo "SOME TESTS FAILED"; exit 1; fi
echo "ALL TESTS PASSED"
