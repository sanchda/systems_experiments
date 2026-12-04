#!/usr/bin/env python3
# Loss vs buffer bytes: UDP socket buffer (E5, c_recv) against the ring (results_ring_B.log), both layouts. usage: plot_ring.py out.png
import sys, collections, statistics as st
import matplotlib; matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import FuncFormatter
udp = collections.defaultdict(list); ring = collections.defaultdict(list)
for l in open("results_scaling.log"):
    f = l.split()
    if f[1] == "c_recv" and f[4] != "NA": udp[(f[0], 2 * int(f[2]))].append(int(f[4]))  # effective buffer = 2 x request
for l in open("results_ring_B.log"):
    f = l.split(); kv = dict(x.split("=") for x in f if "=" in x)
    ring[(f[1], int(f[3]))].append(float(kv["lost"]))
ink = "#2a2a2a"
fig, a = plt.subplots(figsize=(8, 4.8))
for (src, col, nm) in ((udp, "#257de0", "UDP socket buffer (blocking recv)"), (ring, "#f47230", "shared-file ring (futex wait)")):
    for cfg, ls, mk in (("U", "-", "o"), ("B", (0, (5, 2)), "s")):
        pts = sorted((k[1], st.mean(v)) for k, v in src.items() if k[0] == cfg)
        a.plot([p[0] for p in pts], [p[1] for p in pts], color=col, lw=2, ls=ls, marker=mk, ms=5, mec="white", label=f"{nm}, {'one metric per message' if cfg == 'U' else 'packed 1432 B'}")
a.set_xscale("log", base=2); a.set_yscale("symlog", linthresh=10); a.set_ylim(bottom=0); a.set_xlim(2**11.5, 2**23)
xt = [2**k for k in range(12, 24, 2)]; a.set_xticks(xt); a.set_xticklabels([f"{x/2**20:g} MiB" if x >= 2**20 else f"{x/2**10:g} KiB" for x in xt], fontsize=8); a.minorticks_off()
a.set_xlabel("effective buffer size in bytes (UDP: twice the requested SO_RCVBUF)", color=ink); a.set_ylabel("metrics lost per 20 s trial (3M sent; linear below 10)", color=ink)
a.grid(axis="y", color="#e6e6e6"); 
for sp in ("top", "right"): a.spines[sp].set_visible(False)
a.legend(frameon=False, fontsize=8); a.set_title("Bytes of buffer needed before loss reaches zero, 150k metrics/s", fontsize=11, loc="left", color=ink)
fig.tight_layout(); fig.savefig(sys.argv[1], dpi=130)
