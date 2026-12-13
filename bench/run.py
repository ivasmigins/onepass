#!/usr/bin/env python3
"""Run-time benchmark harness.

Every (workload, engine) pair is one fresh process. Rounds are interleaved and
shuffled so slow drifts in machine load hit all engines alike. For each run we
record wall time (perf_counter around fork/exec/wait) and child CPU time
(user+sys from wait4 rusage). Per-engine process startup is measured on an
empty WASI program and reported separately; the summary gives both the raw
median and the startup-subtracted median.

The M5 Pro has two kinds of fast cores (6 "Super" + 12 "Performance") and macOS
cannot pin a process, so samples are bimodal; the minimum over rounds is the
best-core time, and is what the README reports next to the median.

Usage: /usr/bin/python3 bench/run.py [--reps N] [--engines a,b] [--workloads a,b]
"""
import argparse, json, os, platform, random, statistics, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
B = os.path.join(ROOT, "build", "bench")
OP = os.path.join(ROOT, "build", "onepass")
NODE_FLAGS = ["--liftoff", "--liftoff-only", "--no-wasm-tier-up",
              "--no-wasm-dynamic-tiering", "--no-wasm-lazy-compilation", "--no-warnings"]
ARGS = {"coremark": ["0x0", "0x0", "0x66", "20000"]}
# fewer repetitions for the two interpreters (they are 10-60x slower)
DEFAULT_REPS = {"onepass-interp": 3, "wasm3": 3}


def cwasm(name, wasm, compiler):
    d = os.path.join(B, "cwasm")
    os.makedirs(d, exist_ok=True)
    out = os.path.join(d, f"{name}.{compiler}.cwasm")
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(wasm):
        subprocess.run(["wasmtime", "compile", "-C", f"compiler={compiler}", "-o", out, wasm], check=True)
    return out


def command(engine, name, wasm, native, args):
    if engine == "native":
        return [native] + args
    if engine == "native-novec":
        return [os.path.join(os.path.dirname(native), "novec", os.path.basename(native))] + args
    if engine == "onepass":
        return [OP, "run", "--jit", wasm] + args
    if engine == "onepass-guard":
        return [OP, "run", "--jit", "--guard", wasm] + args
    if engine.startswith("onepass:"):  # ablation: onepass:<opt flags>, e.g. onepass:none, onepass:fuse+imm
        return [OP, "run", "--jit", "--opt=" + engine.split(":", 1)[1], wasm] + args
    if engine == "onepass-interp":
        return [OP, "run", "--interp", wasm] + args
    if engine == "wasm3":
        return ["wasm3", wasm] + args
    if engine in ("cranelift", "winch"):
        return ["wasmtime", "run", "-C", f"compiler={engine}", "--allow-precompiled",
                cwasm(name, wasm, engine)] + args
    if engine == "liftoff":
        return ["node"] + NODE_FLAGS + [os.path.join(ROOT, "bench", "node_wasi.mjs"), wasm] + args
    raise ValueError(engine)


def run_once(cmd):
    t0 = time.perf_counter()
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    _, status, ru = os.wait4(p.pid, 0)
    wall = time.perf_counter() - t0
    p.returncode = os.waitstatus_to_exitcode(status) if hasattr(os, "waitstatus_to_exitcode") else (status >> 8)
    return wall, ru.ru_utime + ru.ru_stime, p.returncode


def versions():
    def out(c):
        try:
            return subprocess.run(c, capture_output=True, text=True).stdout.strip().splitlines()[0]
        except Exception as e:  # noqa
            return f"unavailable ({e})"
    return {
        "cpu": out(["sysctl", "-n", "machdep.cpu.brand_string"]),
        "os": platform.platform(),
        "wasmtime": out(["wasmtime", "--version"]),
        "wasm3": out(["wasm3", "--version"]),
        "node": out(["node", "--version"]),
        "native_cc": out(["clang", "--version"]),
        "node_flags": " ".join(NODE_FLAGS),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--engines", default="native,native-novec,onepass,onepass-guard,cranelift,winch,liftoff,wasm3,onepass-interp")
    ap.add_argument("--workloads", default="")
    ap.add_argument("--out", default=os.path.join(ROOT, "bench", "results", "runtime.json"))
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    engines = a.engines.split(",")
    names = sorted(f[:-5] for f in os.listdir(B) if f.endswith(".wasm"))
    if a.workloads:
        names = [n for n in names if n in a.workloads.split(",")]
    items = {n: (os.path.join(B, n + ".wasm"), os.path.join(B, n + ".native"), ARGS.get(n, [])) for n in names}
    items["_startup"] = (os.path.join(B, "aux", "empty.wasm"), os.path.join(B, "aux", "empty.native"), [])
    for e in ("cranelift", "winch"):
        if e in engines:
            for n, (w, _, _) in items.items():
                cwasm(n, w, e)

    reps = {e: min(a.reps, DEFAULT_REPS.get(e, a.reps)) for e in engines}
    rng = random.Random(a.seed)
    raw_dir = os.path.join(ROOT, "bench", "results", "raw")
    os.makedirs(raw_dir, exist_ok=True)
    raw_path = os.path.join(raw_dir, time.strftime("runtime-%Y%m%d-%H%M%S.jsonl"))
    samples = {}
    load0 = os.getloadavg()
    t_start = time.time()
    with open(raw_path, "w") as raw:
        for r in range(a.reps):
            jobs = [(n, e) for n in items for e in engines if r < reps[e]]
            # startup samples are cheap: take 5 per round
            jobs += [("_startup", e) for e in engines for _ in range(4)]
            rng.shuffle(jobs)
            for n, e in jobs:
                w, nat, args = items[n]
                wall, cpu, rc = run_once(command(e, n, w, nat, args))
                rec = {"round": r, "workload": n, "engine": e, "wall_s": wall, "cpu_s": cpu, "rc": rc,
                       "load1": os.getloadavg()[0]}
                raw.write(json.dumps(rec) + "\n"); raw.flush()
                samples.setdefault((n, e), []).append(rec)
                if rc != 0:
                    print(f"!! {n} {e} exit {rc}", file=sys.stderr)
            print(f"round {r + 1}/{a.reps} done ({time.time() - t_start:.0f}s, load {os.getloadavg()[0]:.1f})",
                  file=sys.stderr)

    startup = {e: statistics.median(s["wall_s"] for s in samples[("_startup", e)]) for e in engines}
    startup_cpu = {e: statistics.median(s["cpu_s"] for s in samples[("_startup", e)]) for e in engines}
    res = {}
    for (n, e), ss in samples.items():
        if n == "_startup":
            continue
        walls = [s["wall_s"] for s in ss]
        cpus = [s["cpu_s"] for s in ss]
        res.setdefault(n, {})[e] = {
            "n": len(ss), "ok": all(s["rc"] == 0 for s in ss),
            "wall_median_s": statistics.median(walls), "wall_min_s": min(walls),
            "cpu_median_s": statistics.median(cpus), "cpu_min_s": min(cpus),
            "wall_net_median_s": statistics.median(walls) - startup[e],
            "cpu_net_median_s": statistics.median(cpus) - startup_cpu[e],
            "cpu_net_min_s": min(cpus) - startup_cpu[e],
            "wall_net_min_s": min(walls) - startup[e],
        }
    out = {"meta": {**versions(), "reps": reps, "date": time.strftime("%Y-%m-%d %H:%M"),
                    "load_start": load0, "load_end": os.getloadavg(), "raw": os.path.relpath(raw_path, ROOT),
                    "startup_wall_median_s": startup, "startup_cpu_median_s": startup_cpu},
           "results": res}
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    with open(a.out, "w") as f:
        json.dump(out, f, indent=1, sort_keys=True)
    print("wrote", a.out, file=sys.stderr)


if __name__ == "__main__":
    main()
