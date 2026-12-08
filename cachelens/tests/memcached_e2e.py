#!/usr/bin/env python3
"""Real memcached end to end: run a known command mix over 4 connections while `watch` records,
then check that cachelens recovers exactly the commands that were sent.
usage: memcached_e2e.py ./cachelens"""
import json, os, random, socket, subprocess, sys, tempfile, threading, time

CL = sys.argv[1]
PORT = 11400 + os.getpid() % 100
tmp = tempfile.mkdtemp()
srv = subprocess.Popen(["memcached", "-u", "root", "-p", str(PORT), "-m", "512", "-t", "4"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
for _ in range(50):
    try: socket.create_connection(("127.0.0.1", PORT)).close(); break
    except OSError: time.sleep(0.1)

watch = socket.create_connection(("127.0.0.1", PORT))
watch.sendall(b"watch fetchers mutations deletions\r\n"); time.sleep(0.2); watch.recv(100)
log = open(os.path.join(tmp, "mc.watch"), "wb")
stop = threading.Event()
def drain():
    watch.settimeout(0.2)
    while True:
        try:
            d = watch.recv(1 << 16)
            if not d: break
            log.write(d)
        except socket.timeout:
            if stop.is_set(): break
th = threading.Thread(target=drain); th.start()

def readline(s, buf):
    while b"\r\n" not in buf[0]: buf[0] += s.recv(65536)
    line, _, buf[0] = buf[0].partition(b"\r\n"); return line
def read_until_end(s, buf):
    while True:
        line = readline(s, buf)
        if line in (b"END",) or line.startswith((b"NOT_", b"CLIENT_", b"ERROR")): return

counts = {"get_keys": 0, "stored": 0, "deleted": 0, "delete_missing": 0, "incr": 0, "touch": 0, "gat": 0, "not_stored": 0}
lock = threading.Lock()
def worker(seed):
    rnd = random.Random(seed); s = socket.create_connection(("127.0.0.1", PORT)); buf = [b""]
    c = dict.fromkeys(counts, 0)
    for _ in range(4000):
        k = f"key{rnd.randint(0, 300)}"; op = rnd.random()
        if op < 0.40:
            n = rnd.randint(1, 3); keys = [f"key{rnd.randint(0, 300)}" for _ in range(n)]
            s.sendall(("get " + " ".join(keys) + "\r\n").encode()); read_until_end(s, buf); c["get_keys"] += n
        elif op < 0.65:
            v = rnd.randint(1, 500); ttl = rnd.choice([0, 0, 0, 2, 5])
            s.sendall(f"set {k} 0 {ttl} {v}\r\n".encode() + b"x" * v + b"\r\n"); readline(s, buf); c["stored"] += 1
        elif op < 0.72:
            s.sendall(f"add {k} 0 0 3\r\nabc\r\n".encode()); r = readline(s, buf); c["stored" if r == b"STORED" else "not_stored"] += 1
        elif op < 0.76:
            s.sendall(f"append {k} 0 0 2\r\nzz\r\n".encode()); r = readline(s, buf); c["stored" if r == b"STORED" else "not_stored"] += 1
        elif op < 0.88:
            s.sendall(f"delete {k}\r\n".encode()); r = readline(s, buf); c["deleted" if r == b"DELETED" else "delete_missing"] += 1
        elif op < 0.92:
            s.sendall(f"incr {k} 1\r\n".encode()); readline(s, buf); c["incr"] += 1
        elif op < 0.96:
            s.sendall(f"touch {k} 30\r\n".encode()); readline(s, buf); c["touch"] += 1
        else:
            s.sendall(f"gat 30 {k}\r\n".encode()); read_until_end(s, buf); c["gat"] += 1
    with lock:
        for a, b in c.items(): counts[a] += b
ws = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
[w.start() for w in ws]; [w.join() for w in ws]
time.sleep(0.5); stop.set(); th.join(); log.close(); srv.terminate()

out = os.path.join(tmp, "out.json")
r = subprocess.run([CL, "analyze", os.path.join(tmp, "mc.watch"), "--json", out], capture_output=True, text=True)
if r.returncode: print(r.stdout, r.stderr); sys.exit(1)
d = json.load(open(out))["workloads"][0]; st = d["stats"]
assert d["format"] == "memcached", d["format"]
# reads: every `get` key, plus the lookups that incr, touch and gat do (they log an item_get with nothing after it),
# plus deletes of a missing key (an item_get, then nothing)
exp_reads = counts["get_keys"] + counts["incr"] + counts["touch"] + counts["gat"] + counts["delete_missing"]
exp_writes = counts["stored"]
print("sent     :", counts)
print("recovered: reads=%d writes=%d deletes=%d (live keys deleted)" % (st["reads"], st["writes"], st["deletes"]))
print("expected : reads=%d writes=%d deletes=%d (DELETED replies)" % (exp_reads, exp_writes, counts["deleted"]))
ok = st["reads"] == exp_reads and st["writes"] == exp_writes
# TTL'd keys that the server already expired but the model still thinks live (or the reverse) may shift a few deletes
dd = abs(st["deletes"] - counts["deleted"])
print("deletes differ by %d (%.2f%%)" % (dd, 100.0 * dd / max(1, counts["deleted"])))
ok = ok and dd <= max(5, 0.02 * counts["deleted"])
print("PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
