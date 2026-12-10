#!/usr/bin/env python3
"""make_figures.py - report figures for the concurrent BVH project.

Reads the raw CSVs produced by scripts/run_bvh_experiments.sh from
concurrent_bvh/data/ and writes one PDF (+ PNG preview) per figure to
concurrent_bvh/figures/.

Run with the project venv:
    .venv/bin/python scripts/make_figures.py

Figure map (filename -> experiment -> claim it supports):
  fig1_linear_speedup   exp 1   BVH vs linear scan: speedup + prim tests/ray
  fig2_refit_scaling    exp 2   parallel refit (barrier/atomic) vs sequential;
                                rebuild cost reference lines
  fig3_render_scaling   exp 3   render-thread scalability (speedup/efficiency)
  fig4_degradation      exp 4   refit-only tree quality degrades with frame
                                age; frozen (never-rebuilt) tree does not
  fig5_ksweep           exp 4/5 rebuild-period K sweep: async beats sync on
                                mean AND tail at every K
  fig6_strategies       exp 4/5 K=1 headline: per-frame time series, tail
                                latency, traversal quality, update/render split
  fig7_model            grounding: Koenigsegg mesh workload, same three modes
  fig8_reclaim          exp 6   versioning overhead: publish ops, delayed
                                readers, destruction cost vs size

CSV column layouts (see src/benchmark.cpp emit sites):
  refit.csv              mesh,faces,nodes,variant,workers,rep,us
  linear.csv             mesh,faces,nodes,method,rep,rays,time_us,prim_tests,node_visits,hits
  scale.csv              mesh,faces,nodes,workers,rep,rays,us,node_visits,prim_tests,hits
  animate*.csv           mode,size,frame,version_id,topology_age,update_us,render_us,
                         release_us,rays,node_visits,prim_tests,hits,verify_checked,verify_failures
  reclaim_publish.csv    op,mesh,faces,rep,ns
  reclaim_destroy.csv    name,faces,nodes,bytes,rep,us,rss_before_kb,rss_after_kb
  reclaim_readers_dD.csv role,reader,tick,version_id,work_us,release_us,rss_kb,retained
"""

import os
import numpy as np
import pandas as pd
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA = os.path.join(ROOT, "concurrent_bvh", "data")
FIGS = os.path.join(ROOT, "concurrent_bvh", "figures")

# Okabe-Ito palette (color-blind safe; consistent per strategy everywhere).
C_REFIT = "#E69F00"  # orange
C_SYNC = "#0072B2"   # blue
C_ASYNC = "#009E73"  # green
C_SEQ = "#777777"    # gray
C_REBUILD = "#D55E00"  # vermillion

MESHES = ["snowden_bust", "koenigsegg", "soup_64k", "soup_256k"]
MODES = ["refit", "sync", "async"]
MODE_COLOR = {"refit": C_REFIT, "sync": C_SYNC, "async": C_ASYNC}
SIZES = ["small", "medium", "large"]

ANIMATE_COLS = [
    "mode", "size", "frame", "version_id", "topology_age", "update_us",
    "render_us", "release_us", "rays", "node_visits", "prim_tests", "hits",
    "v_checked", "v_fail",
]

plt.rcParams.update({
    "font.size": 8.5,
    "axes.linewidth": 0.8,
    "axes.grid": True,
    "grid.alpha": 0.3,
    "grid.linewidth": 0.5,
    "legend.frameon": False,
    "legend.fontsize": 7.5,
    "xtick.labelsize": 8,
    "ytick.labelsize": 8,
    "savefig.bbox": "tight",
    "savefig.pad_inches": 0.02,
})


def load_animate(name):
    df = pd.read_csv(os.path.join(DATA, f"{name}.csv"),
                     header=None, names=ANIMATE_COLS)
    df["total_us"] = df.update_us + df.render_us + df.release_us
    df["nv_ray"] = df.node_visits / df.rays
    return df


def save(fig, name):
    os.makedirs(FIGS, exist_ok=True)
    fig.savefig(os.path.join(FIGS, f"{name}.pdf"))
    fig.savefig(os.path.join(FIGS, f"{name}.png"), dpi=200)
    plt.close(fig)
    print(f"wrote figures/{name}.pdf + .png")


def ms(x):
    return x / 1000.0


# ---------------------------------------------------------------- fig 1
def fig_linear_speedup():
    ln = pd.read_csv(os.path.join(DATA, "linear.csv"), header=None,
                     names=["mesh", "faces", "nodes", "method", "rep",
                            "rays", "us", "pt", "nv", "hits"])
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.0, 2.4))
    x = np.arange(len(MESHES))
    speedup, pt_ratio = [], []
    for mesh in MESHES:
        sub = ln[ln.mesh == mesh]
        l = sub[sub.method == "linear"].us.mean()
        b = sub[sub.method == "bvh"].us.mean()
        speedup.append(l / b)
        pt_ratio.append(sub[sub.method == "linear"].pt.mean()
                        / sub[sub.method == "bvh"].pt.mean())
    ax1.bar(x, speedup, color=C_SYNC, width=0.6)
    ax1.set_yscale("log")
    ax1.set_ylim(top=max(speedup) * 4)
    ax1.set_xticks(x, [m.replace("_", "\n") for m in MESHES])
    ax1.set_ylabel("speedup (linear scan time / BVH time)")
    for i, v in enumerate(speedup):
        ax1.text(i, v * 1.3, f"{v:.0f}x", ha="center", fontsize=7.5)
    ax2.bar(x, pt_ratio, color=C_REFIT, width=0.6)
    ax2.set_yscale("log")
    ax2.set_ylim(top=max(pt_ratio) * 4)
    ax2.set_xticks(x, [m.replace("_", "\n") for m in MESHES])
    ax2.set_ylabel("prim tests per ray (linear / BVH)")
    for i, v in enumerate(pt_ratio):
        ax2.text(i, v * 1.3, f"{v:.0f}x", ha="center", fontsize=7.5)
    fig.tight_layout(w_pad=1.5)
    save(fig, "fig1_linear_speedup")


# ---------------------------------------------------------------- fig 2
def fig_refit_scaling():
    rf = pd.read_csv(os.path.join(DATA, "refit.csv"), header=None,
                     names=["mesh", "faces", "nodes", "variant", "workers",
                            "rep", "us"])
    med = rf.groupby(["mesh", "variant", "workers"])["us"].median()
    fig, axes = plt.subplots(2, 2, figsize=(7.0, 4.6))
    handles, labels = [], []
    for ax, mesh in zip(axes.flat, MESHES):
        faces = rf[rf.mesh == mesh].faces.iloc[0]
        ax.set_title(f"{mesh} ({faces:,} faces)", fontsize=8.5)
        # sequential + rebuild references (single number per mesh)
        for variant, color, ls in [("sequential", C_SEQ, "--"),
                                   ("rebuild", C_REBUILD, ":")]:
            v = med.loc[(mesh, variant, 0)]
            ax.axhline(v, color=color, ls=ls, lw=1.2)
            if mesh == MESHES[0]:
                handles.append(plt.Line2D([], [], color=color, ls=ls,
                                          lw=1.2))
                labels.append(variant)
        for variant, color in [("barrier", C_SYNC), ("atomic", C_ASYNC)]:
            s = med.loc[mesh, variant].dropna().sort_index()
            ax.plot(s.index, s.values, "-o", color=color, ms=3, lw=1.2)
            if mesh == MESHES[0]:
                handles.append(plt.Line2D([], [], color=color, marker="o",
                                          lw=1.2))
                labels.append(variant)
        ax.set_xscale("log", base=2)
        ax.set_yscale("log")
        ax.set_xticks([1, 2, 4, 8, 16, 32])
        ax.tick_params(axis="x", labelbottom=True)
        ax.set_xlabel("workers")
        ax.set_ylabel("median refit time (us)")
    fig.legend(handles, labels, loc="upper center", ncol=4,
               bbox_to_anchor=(0.5, 1.0))
    fig.tight_layout(rect=(0, 0, 1, 0.93))
    save(fig, "fig2_refit_scaling")


# ---------------------------------------------------------------- fig 3
def fig_render_scaling():
    sc = pd.read_csv(os.path.join(DATA, "scale.csv"), header=None,
                     names=["mesh", "faces", "nodes", "workers", "rep",
                            "rays", "us", "nv", "pt", "hits"])
    mean = sc.groupby(["mesh", "workers"])["us"].mean().unstack("workers")
    workers = sorted(mean.columns)
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.0, 2.6))
    # Okabe-Ito subset + distinct markers: curves coincide at low worker
    # counts, so color alone is not enough to tell the meshes apart.
    mesh_style = {
        "snowden_bust": dict(color="#0072B2", marker="o"),
        "koenigsegg": dict(color="#D55E00", marker="s"),
        "soup_64k": dict(color="#009E73", marker="^"),
        "soup_256k": dict(color="#CC79A7", marker="D"),
    }
    for mesh in MESHES:
        st = mesh_style[mesh]
        sp = mean.loc[mesh, 1] / mean.loc[mesh]
        ax1.plot(workers, sp, "-{marker}".format(**st), color=st["color"],
                 ms=3.5, lw=1.2, label=mesh)
        ax2.plot(workers, sp / np.array(workers),
                 "-{marker}".format(**st), color=st["color"], ms=3.5,
                 lw=1.2)
    ax1.plot(workers, workers, "--", color="k", lw=0.8, alpha=0.5)
    ax1.text(28, 15, "ideal", fontsize=7.5, ha="right")
    ax1.set_xscale("log", base=2)
    ax1.set_xticks(workers)
    ax1.set_ylim(top=35)
    ax1.set_xlabel("render workers")
    ax1.set_ylabel("speedup vs 1 worker")
    ax2.set_xscale("log", base=2)
    ax2.set_xticks(workers)
    ax2.set_ylim(top=1.25)
    ax2.set_xlabel("render workers")
    ax2.set_ylabel("efficiency (speedup / workers)")
    ax2.axhline(1.0, color="k", lw=0.8, alpha=0.5)
    handles, labels = ax1.get_legend_handles_labels()
    fig.legend(handles, labels, loc="upper center", ncol=4,
               bbox_to_anchor=(0.5, 1.0))
    fig.tight_layout(rect=(0, 0, 1, 0.91))
    save(fig, "fig3_render_scaling")


# ---------------------------------------------------------------- fig 4
def fig_degradation():
    dd = load_animate("animate_degrade")
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.0, 2.6))
    style = {("refit", "medium"): dict(color=C_REFIT, ls="--"),
             ("refit", "large"): dict(color=C_REFIT, ls="-"),
             ("sync", "medium"): dict(color=C_SYNC, ls="--"),
             ("sync", "large"): dict(color=C_SYNC, ls="-")}
    # growth of node visits/ray over the run, folded into the legend
    growth = {}
    for (mode, size) in style:
        sub = dd[(dd["mode"] == mode) & (dd["size"] == size)].sort_values(
            "frame")
        growth[(mode, size)] = (sub.nv_ray.tail(10).mean()
                                / sub.nv_ray.head(10).mean())
    for (mode, size), st in style.items():
        sub = dd[(dd["mode"] == mode) & (dd["size"] == size)].sort_values(
            "frame")
        ax1.plot(sub.frame, sub.nv_ray, lw=1.1, **st)
        ax2.plot(sub.frame, sub.render_us / 1000.0, lw=1.1, **st)
    handles, labels = [], []
    for (mode, size), st in style.items():
        handles.append(plt.Line2D([], [], **st))
        if mode == "refit":
            labels.append(f"{mode} {size} (x{growth[(mode, size)]:.2f})")
        else:
            labels.append(f"{mode} {size} (never rebuilt)")
    for ax in (ax1, ax2):
        ax.set_xlabel("frame")
    ax1.set_ylabel("node visits / ray")
    ax2.set_ylabel("render time (ms)")
    fig.legend(handles, labels, loc="lower center", ncol=4,
               bbox_to_anchor=(0.5, 0.0))
    fig.tight_layout(rect=(0, 0.08, 1, 1), w_pad=1.5)
    save(fig, "fig4_degradation")


# ---------------------------------------------------------------- fig 5
def fig_ksweep():
    rows = []
    for k in [1, 2, 4, 8, 16, 32]:
        df = load_animate(f"animate_ksweep_k{k}")
        df["K"] = k
        rows.append(df)
    ks = pd.concat(rows)
    ks["K"] = pd.to_numeric(ks["K"])
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.0, 2.6))
    for mode in ["sync", "async"]:
        sub = ks[ks["mode"] == mode]
        g = sub.groupby("K")["total_us"]
        ax1.plot(g.mean().index, ms(g.mean()), "-o", color=MODE_COLOR[mode],
                 ms=3.5, lw=1.2, label=mode)
        ax2.plot(g.quantile(0.95).index, ms(g.quantile(0.95)), "-o",
                 color=MODE_COLOR[mode], ms=3.5, lw=1.2, label=mode)
    for ax, ylab in [(ax1, "mean frame time (ms)"),
                     (ax2, "p95 frame time (ms)")]:
        ax.set_xscale("log", base=2)
        ax.set_xticks([1, 2, 4, 8, 16, 32])
        ax.margins(y=0.15)
        ax.set_xlabel("rebuild period K (frames)")
        ax.set_ylabel(ylab)
        ax.legend()
    fig.tight_layout(w_pad=1.5)
    save(fig, "fig5_ksweep")


# ---------------------------------------------------------------- fig 6
def fig_strategies():
    df = load_animate("animate_k1")
    fig, axes = plt.subplots(2, 2, figsize=(7.0, 4.8))
    ax = axes[0, 0]
    for mode in MODES:
        sub = df[(df["mode"] == mode) & (df["size"] == "large")].sort_values(
            "frame")
        ax.plot(sub.frame, ms(sub.total_us), lw=0.8, alpha=0.75,
                color=MODE_COLOR[mode], label=mode)
    ax.set_xlabel("frame")
    ax.set_ylabel("frame time (ms)")
    ax.legend()

    ax = axes[0, 1]
    quantiles = [("p50", 0.50), ("p95", 0.95), ("p99", 0.99)]
    w = 0.25
    for j, mode in enumerate(MODES):
        sub = df[(df["mode"] == mode) & (df["size"] == "large")]
        vals = [sub.total_us.quantile(q) for _, q in quantiles]
        ax.bar(np.arange(3) + (j - 1) * w, ms(np.array(vals)), width=w,
               color=MODE_COLOR[mode], label=mode)
    ax.set_xticks(np.arange(3), [q for q, _ in quantiles])
    ax.set_ylabel("frame time (ms)")
    ax.legend(loc="lower center", bbox_to_anchor=(0.5, 1.0), ncol=3)

    ax = axes[1, 0]
    for mode in MODES:
        sub = df[(df["mode"] == mode) & (df["size"] == "large")].sort_values(
            "frame")
        ax.plot(sub.frame, sub.nv_ray, lw=1.0, color=MODE_COLOR[mode],
                label=mode)
    ax.set_xlabel("frame")
    ax.set_ylabel("node visits / ray")
    ax.legend()

    ax = axes[1, 1]
    for j, size in enumerate(SIZES):
        for i, mode in enumerate(MODES):
            sub = df[(df["mode"] == mode) & (df["size"] == size)]
            upd = sub.update_us.mean() / 1000.0
            rend = sub.render_us.mean() / 1000.0
            ax.bar(j + (i - 1) * 0.25, upd, width=0.22,
                   color=MODE_COLOR[mode], alpha=0.45)
            ax.bar(j + (i - 1) * 0.25, rend, width=0.22,
                   bottom=upd, color=MODE_COLOR[mode], alpha=1.0)
    ax.set_xticks(np.arange(3), SIZES)
    ax.set_ylabel("mean frame time (ms)")
    handles = [Patch(color=MODE_COLOR[m]) for m in MODES]
    ax.legend(handles, MODES, loc="upper left")
    ax.text(0.99, 0.05, "darker: render, lighter: update",
            transform=ax.transAxes, ha="right", va="bottom", fontsize=7)
    fig.tight_layout()
    save(fig, "fig6_strategies")


# ---------------------------------------------------------------- fig 7
def fig_model():
    am = load_animate("animate_model")
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.0, 2.6))
    w = 0.25
    for i, mode in enumerate(MODES):
        means, p95s = [], []
        for size in SIZES:
            sub = am[(am["mode"] == mode) & (am["size"] == size)]
            means.append(sub.total_us.mean() / 1000.0)
            p95s.append(sub.total_us.quantile(0.95) / 1000.0)
        bars = ax1.bar(np.arange(3) + (i - 1) * w, means, width=w,
                       color=MODE_COLOR[mode], label=mode)
        ax1.plot(np.arange(3) + (i - 1) * w, p95s, "_", color="k", ms=10,
                 mew=1.2)
    ax1.set_xticks(np.arange(3), SIZES)
    ax1.set_ylabel("mean frame time (ms)")
    ax1.set_ylim(top=10)
    ax1.legend(loc="lower center", bbox_to_anchor=(0.5, 1.0), ncol=3)
    ax1.text(0.5, 0.03, "bar: mean  tick: p95", transform=ax1.transAxes,
             ha="center", va="bottom", fontsize=7)

    data = [am[(am["mode"] == m) & (am["size"] == "large")].nv_ray.values
            for m in MODES]
    bp = ax2.boxplot(data, tick_labels=MODES, patch_artist=True, widths=0.5,
                     showfliers=False, medianprops=dict(color="k", lw=1.0))
    for patch, m in zip(bp["boxes"], MODES):
        patch.set_facecolor(MODE_COLOR[m])
        patch.set_alpha(0.8)
    ax2.set_ylabel("node visits / ray (large)")
    ax2.margins(y=0.12)
    fig.tight_layout(w_pad=1.5)
    save(fig, "fig7_model")


# ---------------------------------------------------------------- fig 8
def fig_reclaim():
    fig, (ax1, ax2, ax3) = plt.subplots(1, 3, figsize=(7.0, 2.6))

    # (a) publish-path operation costs
    rp = pd.read_csv(os.path.join(DATA, "reclaim_publish.csv"), header=None,
                     names=["op", "mesh", "faces", "rep", "ns"])
    ops = ["acquire", "publish_swap", "publish_destroy"]
    p50 = [rp[rp.op == o].ns.quantile(0.5) for o in ops]
    p99 = [rp[rp.op == o].ns.quantile(0.99) for o in ops]
    y = np.arange(3)
    ax1.barh(y - 0.18, p50, height=0.34, color=C_SYNC, label="p50")
    ax1.barh(y + 0.18, p99, height=0.34, color=C_REFIT, label="p99")
    ax1.set_xscale("log")
    ax1.set_xlim(left=0.005)
    ax1.set_yticks(y, ["acquire", "publish\n(swap)", "publish\n(+destroy)"])
    ax1.set_xlabel("cost (ns)")
    ax1.legend(loc="lower right")

    # (b) delayed readers: where does destruction land?
    Ds = [0, 1, 4, 16]
    pub_mean, pub_p99, rel_mean, rel_p99 = [], [], [], []
    for d in Ds:
        rr = pd.read_csv(os.path.join(DATA, f"reclaim_readers_d{d}.csv"),
                         header=None,
                         names=["role", "reader", "tick", "vid", "work_us",
                                "release_us", "rss", "retained"])
        pub = rr[rr.role == "publish"]
        rel = rr[rr.role == "read"]
        pub_mean.append(pub.work_us.mean())
        pub_p99.append(pub.work_us.quantile(0.99))
        rel_mean.append(max(rel.release_us.mean(), 0.05))
        rel_p99.append(max(rel.release_us.quantile(0.99), 0.05))
    x = np.arange(4)
    ax2.bar(x - 0.3, pub_mean, width=0.28, color=C_SYNC, alpha=0.5,
            label="publish mean")
    ax2.bar(x - 0.3, pub_p99, width=0.28, color=C_SYNC,
            label="publish p99")
    ax2.bar(x + 0.05, rel_mean, width=0.28, color=C_REFIT, alpha=0.5,
            label="release mean")
    ax2.bar(x + 0.05, rel_p99, width=0.28, color=C_REFIT, label="release p99")
    ax2.set_yscale("log")
    ax2.set_xticks(x, Ds)
    ax2.set_xlabel("reader delay D (ticks)")
    ax2.set_ylabel("cost (us)")
    ax2.legend(fontsize=6.5, ncol=2, loc="lower center",
               bbox_to_anchor=(0.5, 1.0))

    # (c) MeshVersion destruction vs size (allocator-dependent)
    rd = pd.read_csv(os.path.join(DATA, "reclaim_destroy.csv"), header=None,
                     names=["name", "faces", "nodes", "bytes", "rep", "us",
                            "rss0", "rss1"])
    # per-mesh label offsets so annotations never sit on their own marker
    offsets = {"soup_4k": (5, 4), "koenigsegg": (5, 4),
               "snowden_bust": (5, -9), "soup_64k": (0, 10),
               "soup_256k": (-5, 4)}
    ha = {"soup_256k": "right"}
    for i, name in enumerate(rd.name.unique()):
        sub = rd[rd.name == name]
        ax3.scatter(sub.faces, sub.us, s=12, alpha=0.65,
                    color=plt.cm.viridis(i / 4.0))
        m = sub.us.mean()
        ax3.scatter([sub.faces.iloc[0]], [m], marker="*", s=70,
                    color=plt.cm.viridis(i / 4.0), edgecolors="k",
                    linewidths=0.5, zorder=5)
        ax3.annotate(name, (sub.faces.iloc[0], m), fontsize=6.5,
                     xytext=offsets.get(name, (5, 4)), ha=ha.get(name, "left"),
                     textcoords="offset points")
    ax3.set_xscale("log")
    ax3.set_yscale("log")
    ax3.set_xlim(right=rd.faces.max() * 4)
    ax3.set_xlabel("faces per version")
    ax3.set_ylabel("destruction time (us)")
    fig.tight_layout(w_pad=1.2)
    save(fig, "fig8_reclaim")


if __name__ == "__main__":
    fig_linear_speedup()
    fig_refit_scaling()
    fig_render_scaling()
    fig_degradation()
    fig_ksweep()
    fig_strategies()
    fig_model()
    fig_reclaim()
    print(f"all figures written to {FIGS}")