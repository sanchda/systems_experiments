#!/usr/bin/env python3
# Plot results_scaling.log: metrics lost per 3M-metric trial vs requested SO_RCVBUF. usage: plot_scaling.py results_scaling.log out.png
import sys, collections
import matplotlib; matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import FixedLocator, FuncFormatter
d = collections.defaultdict(list)
for l in open(sys.argv[1]):
    f = l.split()
    if len(f) >= 8 and f[4] != "NA": d[(f[0], f[1], int(f[2]))].append(int(f[4]))
S = {"c_recv": ("blocking recv (C)", "#257de0", "o"), "go_readfrom": ("Go ReadFrom", "#f47230", "s"), "rust_mt": ("tokio multi-thread", "#00b894", "^")}
T = {"U": "One metric per datagram (150k datagrams/s)", "B": "Packed 1432-byte datagrams (~5.5k datagrams/s)"}
ink, grid = "#2a2a2a", "#e6e6e6"
fig, ax = plt.subplots(1, 2, figsize=(12, 4.8), sharey=True)
def fmt(x, _):
    return f"{x/2**20:g} MiB" if x >= 2**20 else f"{x/2**10:g} KiB"
for a, cfg in zip(ax, "UB"):
    sizes = sorted({k[2] for k in d if k[0] == cfg})
    for m, (lab, col, mk) in S.items():
        for sz in sizes:
            v = d[(cfg, m, sz)]
            a.scatter([sz] * len(v), v, s=14, color=col, alpha=.45, marker=mk, linewidths=0, zorder=3)
        a.plot(sizes, [sum(d[(cfg, m, s)]) / len(d[(cfg, m, s)]) for s in sizes], color=col, lw=2, marker=mk, ms=6, mec="white", mew=1, label=lab, zorder=4)
    a.axvline(212992 / 2, color="#888", lw=1, ls=(0, (4, 3)), zorder=1)  # request whose doubled value equals the default 212992 buffer
    a.set_xscale("log", base=2); a.set_yscale("symlog", linthresh=10)
    a.set_xticks(sizes[::2]); a.xaxis.set_major_formatter(FuncFormatter(fmt)); a.minorticks_off()
    a.set_title(T[cfg], fontsize=11, color=ink, loc="left")
    a.set_xlabel("requested SO_RCVBUF (kernel doubles it)", color=ink)
    a.grid(axis="y", color=grid, lw=1, zorder=0); a.tick_params(colors=ink, labelsize=8)
    for sp in ("top", "right"): a.spines[sp].set_visible(False)
    for sp in ("left", "bottom"): a.spines[sp].set_color("#999")
ax[0].set_ylabel("metrics lost per 20 s trial (of 3,000,000)\n(linear below 10, log above; 0 sits on the axis)", color=ink)
ax[0].yaxis.set_major_locator(FixedLocator([0, 10, 100, 1000, 10000, 100000])); ax[0].yaxis.set_major_formatter(FuncFormatter(lambda y, _: f"{int(y):,}"))
ax[0].legend(frameon=False, fontsize=9, loc="upper right")
for a in ax: a.text(212992 / 2 * 1.05, 20, "dashed: request that gives\nthe default 208 KiB buffer", fontsize=7.5, color="#666", va="bottom")
fig.suptitle("Loss falls with receive-buffer size; 3 trials per point (dots), lines are means", fontsize=12, color=ink, x=0.01, ha="left")
fig.tight_layout(); fig.savefig(sys.argv[2], dpi=130)
