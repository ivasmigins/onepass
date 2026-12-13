#!/usr/bin/env python3
"""Compile-throughput, time-to-first-instruction (TTFI) and code-size harness.

How compile time is isolated per engine (see README "Methodology"):
  onepass      in-process: `onepass compile --repeat K` times decode+validate and
               compile+instantiate with a monotonic clock around the calls
               (median of K, then median over rounds). Single-threaded.
  liftoff      in-process: node_wasi.mjs with COMPILE_ONLY=1 times
               `new WebAssembly.Module(bytes)` (eager Liftoff, no tier-up). Measured
               with V8's default background compile threads and with --single-threaded.
  cranelift,   out-of-process: wall time of `wasmtime compile -C compiler=X` minus
  winch        the same command on an empty WASI module (process start, engine
               setup and writing the .cwasm are therefore mostly subtracted).
               Measured with default parallel compilation and with
               -C parallel-compilation=n.
  onepass-proc the same out-of-process delta method applied to onepass, as a
               cross-check that the two methods agree.
TTFI: wall time of a full process running sqlite.wasm with `--exit` (main returns
immediately), from a plain .wasm file with all caches disabled.
"""
import argparse, json, os, random, statistics, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
B = os.path.join(ROOT, "build", "bench")
OP = os.path.join(ROOT, "build", "onepass")
NM = os.path.join(ROOT, "third_party", "wasi-sdk", "bin", "llvm-nm")
NODE_FLAGS = ["--liftoff", "--liftoff-only", "--no-wasm-tier-up", "--no-wasm-dynamic-tiering",
              "--no-wasm-lazy-compilation", "--no-warnings"]
MJS = os.path.join(ROOT, "bench", "node_wasi.mjs")
EMPTY = os.path.join(B, "aux", "empty.wasm")
TMP = tempfile.mkdtemp(prefix="onepass-compile-")


def wall(cmd, env=None):
    t0 = time.perf_counter()
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
    dt = time.perf_counter() - t0
    if r.returncode != 0:
        raise RuntimeError(f"failed: {' '.join(cmd)}")
    return dt, r.stdout.decode()


def wt_compile_cmd(compiler, par, wasm):
    c = ["wasmtime", "compile", "-C", f"compiler={compiler}", "-C", "cache=n"]
    if not par:
        c += ["-C", "parallel-compilation=n"]
    return c + ["-o", os.path.join(TMP, "out.cwasm"), wasm]


def sample(kind, wasm):
    """Returns compile time in ms (raw; deltas are taken later for process methods)."""
    if kind == "onepass":
        _, out = wall([OP, "compile", "--repeat", "11", wasm])
        return json.loads(out)["total_ms"]
    if kind == "onepass-proc":
        return wall([OP, "compile", wasm])[0] * 1e3
    if kind in ("liftoff", "liftoff-1t"):
        env = dict(os.environ, COMPILE_ONLY="1")
        fl = NODE_FLAGS + (["--single-threaded"] if kind == "liftoff-1t" else [])
        _, out = wall(["node"] + fl + [MJS, wasm], env=env)
        return json.loads(out)["compile_ms"]
    comp, par = {"cranelift": ("cranelift", True), "cranelift-1t": ("cranelift", False),
                 "winch": ("winch", True), "winch-1t": ("winch", False)}[kind]
    return wall(wt_compile_cmd(comp, par, wasm))[0] * 1e3


PROC_KINDS = {"onepass-proc", "cranelift", "cranelift-1t", "winch", "winch-1t"}


def ttfi_cmd(engine, wasm, native):
    if engine == "native":
        return [native, "--exit"]
    if engine == "onepass":
        return [OP, "run", "--jit", wasm, "--exit"]
    if engine == "onepass-interp":
        return [OP, "run", "--interp", wasm, "--exit"]
    if engine == "wasm3":
        return ["wasm3", wasm, "--exit"]
    if engine in ("cranelift", "winch"):
        return ["wasmtime", "run", "-C", f"compiler={engine}", "-C", "cache=n", wasm, "--exit"]
    if engine == "liftoff":
        return ["node"] + NODE_FLAGS + [MJS, wasm, "--exit"]
    raise ValueError(engine)


def text_bytes_wasmtime(name, compiler):
    """Sum of the sizes of the compiled wasm function symbols in a .cwasm."""
    cw = os.path.join(B, "cwasm", f"{name}.{compiler}.cwasm")
    if not os.path.exists(cw):
        subprocess.run(["wasmtime", "compile", "-C", f"compiler={compiler}", "-o", cw,
                        os.path.join(B, name + ".wasm")], check=True)
    out = subprocess.run([NM, "-S", cw], capture_output=True, text=True, check=True).stdout
    tot = 0
    for line in out.splitlines():
        p = line.split()
        if len(p) == 4 and "::function[" in p[3]:
            tot += int(p[1], 16)
    return tot


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=7)
    ap.add_argument("--out", default=os.path.join(ROOT, "bench", "results", "compile.json"))
    a = ap.parse_args()
    names = sorted(f[:-5] for f in os.listdir(B) if f.endswith(".wasm"))
    kinds = ["onepass", "onepass-proc", "liftoff", "liftoff-1t", "cranelift", "cranelift-1t", "winch", "winch-1t"]
    rng = random.Random(2)
    S = {}
    t0 = time.time()
    for r in range(a.rounds):
        jobs = [(n, k) for n in names + ["_empty"] for k in kinds]
        rng.shuffle(jobs)
        for n, k in jobs:
            w = EMPTY if n == "_empty" else os.path.join(B, n + ".wasm")
            S.setdefault((n, k), []).append(sample(k, w))
        print(f"compile round {r + 1}/{a.rounds} ({time.time() - t0:.0f}s, load {os.getloadavg()[0]:.1f})",
              file=sys.stderr)

    ttfi_engines = ["native", "onepass", "wasm3", "cranelift", "winch", "liftoff", "onepass-interp"]
    T, TE = {}, {}
    sq = (os.path.join(B, "sqlite.wasm"), os.path.join(B, "sqlite.native"))
    em = (EMPTY, os.path.join(B, "aux", "empty.native"))
    for r in range(a.rounds):
        jobs = [(e, k) for e in ttfi_engines for k in (0, 1)]
        rng.shuffle(jobs)
        for e, k in jobs:
            (T if k == 0 else TE).setdefault(e, []).append(wall(ttfi_cmd(e, *(sq if k == 0 else em)))[0] * 1e3)

    res = {}
    base = {k: statistics.median(S[("_empty", k)]) for k in kinds}
    for n in names:
        size = os.path.getsize(os.path.join(B, n + ".wasm"))
        info = json.loads(subprocess.run([OP, "compile", os.path.join(B, n + ".wasm")],
                                         capture_output=True, text=True, check=True).stdout)
        row = {"wasm_bytes": size, "code_section_bytes": info["code_section_bytes"],
               "code_bytes": {"onepass": info["func_code_bytes"], "onepass_total": info["code_bytes"],
                              "cranelift": text_bytes_wasmtime(n, "cranelift"),
                              "winch": text_bytes_wasmtime(n, "winch")},
               "compile_ms": {}, "compile_ms_min": {}, "mb_per_s": {}}
        for k in kinds:
            v = S[(n, k)]
            med = statistics.median(v) - (base[k] if k in PROC_KINDS else 0)
            row["compile_ms"][k] = med
            row["compile_ms_min"][k] = min(v) - (base[k] if k in PROC_KINDS else 0)
            row["mb_per_s"][k] = size / 1e6 / (med / 1e3) if med > 0 else None
        res[n] = row
    meta = {"date": time.strftime("%Y-%m-%d %H:%M"), "rounds": a.rounds,
            "cpu": subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip(),
            "wasmtime": subprocess.run(["wasmtime", "--version"], capture_output=True, text=True).stdout.strip(),
            "node": subprocess.run(["node", "--version"], capture_output=True, text=True).stdout.strip(),
            "wasm3": subprocess.run(["wasm3", "--version"], capture_output=True, text=True).stdout.strip().splitlines()[0],
            "node_flags": " ".join(NODE_FLAGS), "empty_baseline_ms": base,
            "load_end": os.getloadavg()}
    ttfi = {e: {"median_ms": statistics.median(v), "min_ms": min(v), "n": len(v)} for e, v in T.items()}
    ttfi_e = {e: {"median_ms": statistics.median(v), "min_ms": min(v), "n": len(v)} for e, v in TE.items()}
    with open(a.out, "w") as f:
        json.dump({"meta": meta, "compile": res, "ttfi_sqlite": ttfi, "ttfi_empty": ttfi_e}, f, indent=1, sort_keys=True)
    print("wrote", a.out, file=sys.stderr)


if __name__ == "__main__":
    main()
