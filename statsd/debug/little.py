#!/usr/bin/env python3
# Little's-law check: predict loss vs SO_RCVBUF for layout U / c_recv from the stall distribution alone.
# Stall gaps are pooled from all trials with >= 16 KiB requested (smaller buffers hold < 200 us of traffic, so gaps just above the 200 us logging threshold would be undercounted by overflow). Pooling lossy and lossless trials avoids selecting only the quiet ones.
# Prediction per trial = sum over gaps g of max(0, g*rate - C), C = effective_buffer / 959 B per datagram (212992/222 from earlier work, NOT fitted to this data).
# usage: little.py results_scaling out.png
import sys, glob, collections
import matplotlib; matplotlib.use("Agg")
import matplotlib.pyplot as plt
d, RATE, PER = sys.argv[1], 150000, 959.0
gaps, ntr = [], 0
for sz in [2**k for k in range(14, 26)]:
    for f in glob.glob(f"{d}/U.c_recv.{sz}.*.loss.stalls"):
        ntr += 1; gaps += [int(l.split()[1]) for l in open(f)]
print(f"{ntr} trials, {len(gaps)} gaps > 200us, max {max(gaps)/1e6:.2f} ms, gaps >=1ms: {sum(g>=1e6 for g in gaps)}")
obs = collections.defaultdict(list)
for l in open("results_scaling.log"):
    f = l.split()
    if f[0] == "U" and f[1] == "c_recv": obs[int(f[2])].append(int(f[4]))
sizes = sorted(obs)
def pred(sz): C = 2 * sz / PER; return sum(max(0, g * 1e-9 * RATE - C) for g in gaps) / ntr
rows = [(sz, pred(sz), sum(obs[sz]) / 3) for sz in sizes]
for sz, p, o in rows: print(f"{sz:>9} pred={p:9.1f} obs_mean={o:9.1f} obs={obs[sz]}")
ink = "#2a2a2a"
fig, a = plt.subplots(figsize=(7.5, 4.6))
a.scatter([s for s in sizes for _ in obs[s]], [v for s in sizes for v in obs[s]], s=14, color="#257de0", alpha=.45, linewidths=0, zorder=3)
a.plot(sizes, [r[2] for r in rows], color="#257de0", lw=2, marker="o", ms=6, mec="white", label="observed (dots: trials; line: mean of 3)", zorder=4)
a.plot(sizes, [r[1] for r in rows], color="#f47230", lw=2, marker="s", ms=6, mec="white", label="predicted from stall gaps: Σ max(0, gap×150k − buffer/959 B)", zorder=4)
a.set_xscale("log", base=2); a.set_yscale("symlog", linthresh=10)
a.set_xlabel("requested SO_RCVBUF (kernel doubles it)", color=ink); a.set_ylabel("metrics lost per 20 s trial (linear below 10)", color=ink)
a.set_xticks(sizes[::2]); a.set_xticklabels([f"{s/2**20:g} MiB" if s >= 2**20 else f"{s/2**10:g} KiB" for s in sizes[::2]], fontsize=8); a.minorticks_off()
a.set_ylim(bottom=0)
a.grid(axis="y", color="#e6e6e6", zorder=0)
for sp in ("top", "right"): a.spines[sp].set_visible(False)
a.legend(frameon=False, fontsize=8.5, loc="upper right")
a.set_title("Little's-law check, blocking recv, one metric per datagram", fontsize=11, loc="left", color=ink)
fig.tight_layout(); fig.savefig(sys.argv[2], dpi=130)
