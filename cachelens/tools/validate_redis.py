#!/usr/bin/env python3
"""Does a real Redis server agree with the prediction?

For each workload: capture a MONITOR log from an unlimited server, let `cachelens analyze` predict
the hit rate at several maxmemory values from that one log, then run the same requests
against real Redis servers limited to those values and compare.

  python3 tools/validate_redis.py                 # about 11 minutes, uses ports 7200-7399
  python3 tools/validate_redis.py --defaults      # about 6 minutes, Redis expiry and sampling as shipped
Needs ./cachelens and ./replay (make replay) in the project root, and redis-server on the PATH.
"""
import json, re, subprocess, sys, time, pathlib

HERE = pathlib.Path(__file__).resolve().parent.parent
DEFAULTS = "--defaults" in sys.argv[1:]
OUT = HERE / "validation" / ("defaults" if DEFAULTS else "eager-expiry")
SIZES = [6, 8, 10, 12, 15, 18]          # MiB, fixed before looking at any result
SAMPLES = [5] if DEFAULTS else [10, 5]   # Redis maxmemory-samples (5 is the default)
# Without --defaults, expired keys are reclaimed more eagerly than Redis does out of the box.
EXPIRY = [] if DEFAULTS else ["--hz", "100", "--active-expire-effort", "10"]
SECONDS, RATE, WARMUP = 150, 2000, 40


def cli(port, *args):
    return subprocess.check_output(["redis-cli", "-p", str(port), *args], text=True)


def start(port, extra=()):
    subprocess.check_call(
        ["redis-server", "--port", str(port), "--save", "", "--appendonly", "no", "--daemonize", "yes",
         "--dir", str(OUT), "--logfile", str(OUT / f"redis-{port}.log"), *EXPIRY, *extra],
        stdout=subprocess.DEVNULL)
    for _ in range(100):
        try:
            if "PONG" in cli(port, "ping"):
                return
        except subprocess.CalledProcessError:
            pass
        time.sleep(0.1)
    sys.exit(f"redis on port {port} did not start")


def info(port, field):
    return int(re.search(rf"^{field}:(\d+)", cli(port, "info"), re.M).group(1))


def replay(port, workload):
    return subprocess.Popen(
        [str(HERE / "replay"), "--port", str(port), "--workload", workload, "--seconds", str(SECONDS),
         "--rate", str(RATE), "--warmup", str(WARMUP)], stdout=subprocess.PIPE, text=True)


def result(proc):
    text = proc.communicate()[0]
    if proc.returncode:
        sys.exit("replay failed: " + text)
    return {k: v for k, v in re.findall(r"(\w+)=(\S+)", text)}


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    everything = {}
    only = [a.split("=",1)[1] for a in sys.argv[1:] if a.startswith("--only=")]
    for workload in (only or ["shop", "batch"]):
        measured, capture = {}, {}
        for round_no, samples in enumerate(SAMPLES):
            ports = {m: 7300 + i for i, m in enumerate(SIZES)}
            for m, p in ports.items():
                start(p, ["--maxmemory", f"{m}mb", "--maxmemory-policy", "allkeys-lru",
                          "--maxmemory-samples", str(samples)])
            monitor = None
            if round_no == 0:
                start(7200)
                capture["baseline_bytes"] = info(7200, "used_memory")
                log = OUT / f"{workload}.monitor.log"
                monitor = subprocess.Popen(["redis-cli", "-p", "7200", "monitor"], stdout=open(log, "w"))
                time.sleep(0.5)
                capture_run = replay(7200, workload)
            runs = {m: replay(p, workload) for m, p in ports.items()}
            for m, proc in runs.items():
                r = result(proc)
                r["evicted_keys"] = info(ports[m], "evicted_keys")
                measured[f"{m}/{samples}"] = r
            if monitor:
                capture["run"] = result(capture_run)
                time.sleep(1)
                monitor.terminate(); monitor.wait()
                subprocess.run(["redis-cli", "-p", "7200", "shutdown", "nosave"], capture_output=True)
            for p in ports.values():
                subprocess.run(["redis-cli", "-p", str(p), "shutdown", "nosave"], capture_output=True)
            time.sleep(1)

        base = capture["baseline_bytes"] / 1048576
        js = OUT / f"{workload}.cachelens.json"
        text = subprocess.check_output(
            [str(HERE / "cachelens"), "analyze", str(log), "--format", "redis", "--baseline", f"{capture['baseline_bytes']}B",
             "--warmup", str(WARMUP), "--sizes", ",".join(f"{m}M" for m in SIZES), "--target", "80",
             "--json", str(js), "--html", str(OUT / f"{workload}.report.html")], text=True)
        (OUT / f"{workload}.cachelens.txt").write_text(text)
        data = json.loads(js.read_text())["workloads"][0]
        predicted = {round((t["cap"] + capture["baseline_bytes"]) / 1048576): (t["peak"], t["now"]) for t in data["table"]}
        sizer_reads = data["stats"]["reads"]

        print(f"\n=== workload: {workload}   (reads counted: replay {capture['run']['reads']}, sizer {sizer_reads}; "
              f"baseline {base:.2f} MiB)")
        print(" MiB samples | real Redis | predicted  error | naive  error | evicted  lag_ms errors")
        for samples in SAMPLES:
            e1, e2 = [], []
            for m in SIZES:
                r = measured[f"{m}/{samples}"]
                real = float(r["hit_pct"]); a, b = predicted[m]
                e1.append(abs(a - real)); e2.append(abs(b - real))
                print(f" {m:3d} {samples:7d} | {real:9.2f}% | {a:8.2f}% {a-real:+6.2f} | {b:6.2f}% {b-real:+6.2f} |"
                      f" {r['evicted_keys']:7d} {r['max_lag_ms']:>6} {r['errors']:>6}")
            print(f"   mean absolute error, samples={samples}: predicted {sum(e1)/len(e1):.2f} pts (max {max(e1):.2f}),"
                  f" naive {sum(e2)/len(e2):.2f} pts (max {max(e2):.2f})")
        everything[workload] = {"capture": capture, "measured": measured, "predicted": predicted}
    (OUT / "results.json").write_text(json.dumps(everything, indent=1))


if __name__ == "__main__":
    main()
