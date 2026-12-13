"""Figures + markdown tables from bench/results/*.json.

Run with: uv venv .venv && uv pip install --python .venv/bin/python matplotlib
          .venv/bin/python bench/plot.py
"""
import json, math, os

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RES = os.path.join(ROOT, "bench", "results")
FIG = os.path.join(ROOT, "figures")
os.makedirs(FIG, exist_ok=True)

ACCENT, GRAY, DOT = "#257de0", "#b4b4b4", "#666666"
TEXT, TEXT2, GRID = "#191919", "#666666", "#e6e6e6"
plt.rcParams.update({"font.size": 10, "text.color": TEXT, "axes.labelcolor": TEXT2, "xtick.color": TEXT2,
                     "ytick.color": TEXT, "axes.edgecolor": GRID, "font.family": "DejaVu Sans"})

LABEL = {"native": "native clang -O2", "onepass": "onepass (this)", "onepass-guard": "onepass + guard pages",
         "cranelift": "wasmtime Cranelift", "winch": "wasmtime Winch", "liftoff": "V8 Liftoff",
         "wasm3": "wasm3 (interp)", "onepass-interp": "onepass interp",
         "onepass:none": "no optimizations", "onepass:reglocals": "+ locals in registers",
         "onepass:reglocals+fuse": "+ cmp/branch fusion", "liftoff-1t": "V8 Liftoff (1 thread)",
         "cranelift-1t": "Cranelift (1 thread)", "winch-1t": "Winch (1 thread)", "onepass-proc": "onepass (process delta)", "native-novec": "native -O2, no autovectorization"}


CLABEL = {"onepass": "onepass (1 thread)", "liftoff": "V8 Liftoff (parallel)", "liftoff-1t": "V8 Liftoff (1 thread)",
          "winch": "Winch (parallel)", "winch-1t": "Winch (1 thread)", "cranelift": "Cranelift (parallel)",
          "cranelift-1t": "Cranelift (1 thread)"}


def geomean(xs):
    return math.exp(sum(math.log(x) for x in xs) / len(xs))


def style(ax):
    for s in ("top", "right", "left"):
        ax.spines[s].set_visible(False)
    ax.grid(axis="x", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)
    ax.tick_params(axis="y", length=0)


def hbar(ax, labels, values, highlight, fmt, xlabel, log=False, points=None):
    y = list(range(len(labels)))[::-1]
    cols = [ACCENT if h else GRAY for h in highlight]
    ax.barh(y, values, color=cols, height=0.6, edgecolor="white", linewidth=2)
    if points:
        for yi, ps in zip(y, points):
            ax.scatter(ps, [yi] * len(ps), s=12, color=DOT, zorder=3, linewidths=0, alpha=0.7)
    ax.set_yticks(y)
    ax.set_yticklabels(labels)
    if log:
        ax.set_xscale("log")
    for k, (yi, v) in enumerate(zip(y, values)):
        x = max([v] + (list(points[k]) if points else []))
        ax.text(x * (1.12 if log else 1.0) + (0 if log else max(values) * 0.01), yi, fmt(v),
                va="center", ha="left", color=TEXT, fontsize=9, fontweight="bold" if highlight[k] else "normal")
    if log:
        from matplotlib.ticker import FuncFormatter, LogLocator
        ax.xaxis.set_major_locator(LogLocator(base=10, subs=(1.0, 2.0, 5.0)))
        ax.xaxis.set_minor_locator(LogLocator(base=10, subs=()))
        ax.xaxis.set_major_formatter(FuncFormatter(lambda v, _: f"{v:g}"))
        lo, hi = ax.get_xlim()
        ax.set_xlim(lo, hi * 2.2)
    ax.set_xlabel(xlabel)
    style(ax)


METRIC = "cpu_net_min_s"   # best-of-N CPU time (see bench/run.py on the two core types)


def rel_table(rt, engines, metric=METRIC):
    res = rt["results"]
    names = sorted(res)
    rows = {}
    for n in names:
        nat = res[n]["native"][metric]
        rows[n] = {e: res[n][e][metric] / nat for e in engines if e in res[n]}
    return names, rows


def main():
    out = []
    rt = json.load(open(os.path.join(RES, "runtime.json")))
    m = rt["meta"]
    engines = [e for e in ["native-novec", "onepass", "onepass-guard", "cranelift", "winch", "liftoff", "wasm3", "onepass-interp"]
               if all(e in rt["results"][n] for n in rt["results"])]
    names, rows = rel_table(rt, engines)
    gm = {e: geomean([rows[n][e] for n in names]) for e in engines}

    # ---- figure 1: run time relative to native
    order = sorted(engines, key=lambda e: gm[e])
    fig, ax = plt.subplots(figsize=(8.5, 0.45 * len(order) + 1.6), dpi=160)
    hbar(ax, [LABEL[e] for e in order], [gm[e] for e in order], [e.startswith("onepass") and e != "onepass-interp" for e in order],
         lambda v: f"{v:.2f}x", "CPU time / native clang -O2 CPU time (log scale)",
         log=True, points=[[rows[n][e] for n in names] for e in order])
    ax.axvline(1, color=TEXT2, linewidth=0.8)
    fig.text(0.01, 0.985, f"Run time relative to native, {len(names)} workloads, {m['cpu']}", fontsize=11.5,
             color=TEXT, va="top", fontweight="bold")
    fig.text(0.01, 0.935, "bar = geomean of best-of-N CPU time; dot = one workload; lower is better",
             fontsize=9, color=TEXT2, va="top")
    fig.tight_layout()
    fig.subplots_adjust(top=0.86)
    fig.savefig(os.path.join(FIG, "runtime.png"))

    out.append("### Run time (CPU seconds, best of N, startup-subtracted; x = relative to native)\n")
    hdr = ["workload", "native s"] + [LABEL[e] for e in engines]
    out.append("| " + " | ".join(hdr) + " |")
    out.append("|" + "---|" * len(hdr))
    for n in names:
        r = rt["results"][n]
        out.append("| " + " | ".join([n, f"{r['native'][METRIC]:.2f}"] +
                                    [f"{rows[n][e]:.2f}x" for e in engines]) + " |")
    out.append("| **geomean** | | " + " | ".join(f"**{gm[e]:.2f}x**" for e in engines) + " |")
    out.append(f"\nreps: {m['reps']}; startup medians (s): " +
               ", ".join(f"{k} {v:.3f}" for k, v in sorted(m['startup_wall_median_s'].items())))
    out.append(f"load avg at start/end: {m['load_start'][0]:.1f} / {m['load_end'][0]:.1f}\n")

    # wall-clock geomeans too (for the record)
    _, mrows = rel_table(rt, engines, "cpu_net_median_s")
    out.append("Median-based CPU geomean vs native: " + ", ".join(
        f"{LABEL[e]} {geomean([mrows[n][e] for n in names]):.2f}x" for e in engines) + "\n")
    _, wrows = rel_table(rt, engines, "wall_net_min_s")
    out.append("Wall-clock (best of N) geomean vs native: " + ", ".join(
        f"{LABEL[e]} {geomean([wrows[n][e] for n in names]):.2f}x" for e in engines) + "\n")
    if "coremark" in rt["results"]:
        out.append("CoreMark (20000 iterations) CPU s: " + ", ".join(
            f"{LABEL.get(e, e)} {v[METRIC]:.3f}" for e, v in sorted(rt["results"]["coremark"].items())) + "\n")

    # ---- compile + TTFI
    cpath = os.path.join(RES, "compile.json")
    if os.path.exists(cpath):
        c = json.load(open(cpath))
        kinds = ["onepass", "onepass-proc", "liftoff", "liftoff-1t", "winch", "winch-1t", "cranelift", "cranelift-1t"]
        cm = c["compile"]
        mods = sorted(cm)
        tot_bytes = sum(cm[n]["wasm_bytes"] for n in mods)
        # aggregate throughput: total bytes / total time over all modules
        agg = {k: tot_bytes / 1e6 / (sum(cm[n]["compile_ms_min"][k] for n in mods) / 1e3) for k in kinds}
        for n in mods:
            cm[n]["mbps_min"] = {k: cm[n]["wasm_bytes"] / 1e6 / (cm[n]["compile_ms_min"][k] / 1e3) for k in kinds}
        sq = cm.get("sqlite.wasm") or cm.get("sqlite")
        fig, axs = plt.subplots(1, 2, figsize=(11, 3.8), dpi=160, gridspec_kw={"width_ratios": [1.15, 1]})
        ks = [k for k in kinds if k != "onepass-proc"]
        ks = sorted(ks, key=lambda k: -sq["mbps_min"][k])
        hbar(axs[0], [CLABEL[k] for k in ks], [sq["mbps_min"][k] for k in ks], [k == "onepass" for k in ks],
             lambda v: f"{v:.0f} MB/s" if v >= 10 else f"{v:.1f} MB/s", "MB of .wasm per second, higher is better (log scale)", log=True)
        axs[0].set_title(f"Compile throughput: sqlite.wasm ({sq['wasm_bytes'] / 1e6:.2f} MB), best of {c['meta']['rounds']}",
                        loc="left", fontsize=11)
        t = c["ttfi_sqlite"]
        te = sorted([e for e in ["onepass", "wasm3", "winch", "cranelift", "liftoff", "native"] if e in t],
                    key=lambda e: t[e]["min_ms"])
        hbar(axs[1], [LABEL[e] for e in te], [t[e]["min_ms"] for e in te], [e == "onepass" for e in te],
             lambda v: f"{v:.0f} ms" if v >= 10 else f"{v:.1f} ms", "process launch to exit with an empty main, ms (log scale)", log=True)
        axs[1].set_title(f"Time to first instruction: sqlite.wasm, best of {c['meta']['rounds']}", loc="left", fontsize=11)
        fig.tight_layout()
        fig.savefig(os.path.join(FIG, "compile_ttfi.png"))

        out.append("### Compile time (ms, best of N) and throughput\n")
        hdr = ["module", "KB"] + [LABEL[k] for k in kinds]
        out.append("| " + " | ".join(hdr) + " |")
        out.append("|" + "---|" * len(hdr))
        for n in mods:
            out.append("| " + " | ".join([n, f"{cm[n]['wasm_bytes'] / 1e3:.0f}"] +
                                        [f"{cm[n]['compile_ms_min'][k]:.2f}" for k in kinds]) + " |")
        out.append("| **aggregate MB/s** | " + f"{tot_bytes / 1e3:.0f} | " + " | ".join(f"**{agg[k]:.1f}**" for k in kinds) + " |")
        out.append("\nempty-module process baselines (ms): " + ", ".join(f"{k} {v:.1f}" for k, v in c["meta"]["empty_baseline_ms"].items()))
        out.append("\n### TTFI sqlite.wasm (ms, best / median of %d)\n" % c["meta"]["rounds"])
        out.append(" | ".join(f"{LABEL[e]} {t[e]['min_ms']:.1f} / {t[e]['median_ms']:.1f}" for e in sorted(t, key=lambda e: t[e]['min_ms'])) + "\n")
        out.append("### Generated code size (bytes of machine code for defined functions)\n")
        out.append("| module | wasm code section | onepass | Cranelift | Winch | onepass / Cranelift | Winch / Cranelift |")
        out.append("|---|---|---|---|---|---|---|")
        r1, r2 = [], []
        for n in mods:
            cb = cm[n]["code_bytes"]
            r1.append(cb["onepass"] / cb["cranelift"]); r2.append(cb["winch"] / cb["cranelift"])
            out.append(f"| {n} | {cm[n]['code_section_bytes']} | {cb['onepass']} | {cb['cranelift']} | {cb['winch']} | "
                       f"{r1[-1]:.2f} | {r2[-1]:.2f} |")
        out.append(f"| **geomean** | | | | | **{geomean(r1):.2f}** | **{geomean(r2):.2f}** |\n")

    # ---- ablation
    apath = os.path.join(RES, "ablation.json")
    if os.path.exists(apath):
        ab = json.load(open(apath))
        chain = ["onepass:none", "onepass:reglocals", "onepass:reglocals+fuse", "onepass", "onepass-guard"]
        an = sorted(ab["results"])
        base = {n: ab["results"][n]["onepass:none"][METRIC] for n in an}
        g = {e: geomean([ab["results"][n][e][METRIC] / base[n] for n in an]) for e in chain}
        out.append("### Ablation (CPU time relative to no optimizations, geomean over workloads)\n")
        out.append(" | ".join(f"{LABEL.get(e, e)}: {g[e]:.3f}" for e in chain) + "\n")
        lab = {"onepass": "+ immediates (= default)", "onepass-guard": "default + guard pages"}
        out.append("| workload | " + " | ".join(lab.get(e, LABEL[e]) for e in chain) + " |")
        out.append("|" + "---|" * (len(chain) + 1))
        for n in an:
            out.append(f"| {n} | " + " | ".join(f"{ab['results'][n][e][METRIC]:.3f}" for e in chain) + " |")
        out.append("")
    open(os.path.join(RES, "tables.md"), "w").write("\n".join(out) + "\n")
    print("\n".join(out))


if __name__ == "__main__":
    main()
