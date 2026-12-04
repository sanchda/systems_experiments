#!/usr/bin/env python3
# Summarise results_ring{_v1,}_{A,B,C,E,F}.log.  usage: ring_summary.py [prefix]   prefix = results_ring (default, current protocol) or results_ring_v1
import re, sys, collections, statistics as st
P = sys.argv[1] if len(sys.argv) > 1 else 'results_ring'
def rows(fn):
    try: lines = open(fn).read().splitlines()
    except OSError: return
    for l in lines:
        f = l.split()
        if not f: continue
        yield f, dict(x.split("=", 1) for x in f if "=" in x)
def num(v):
    try: return float(v)
    except (TypeError, ValueError): return None
print("== A: 150k metrics/s, 20 s.  per cell: trials with loss / metrics lost / stalls>=1ms / lat p50,p99 (median over trials, us) / lat max (max, us) / receiver CPU s (mean)")
A = collections.defaultdict(list)
for f, kv in rows(P + "_A.log"): A[(f[1], f[2])].append(kv)
for cfg in "UB":
    for (c, m), v in sorted(A.items(), key=lambda x: x[0]):
        if c != cfg: continue
        n = len(v); lossy = sum(1 for k in v if (num(k["lost"]) or 0) > 0); lost = sum(num(k["lost"]) or 0 for k in v)
        stalls = sum(num(k["stalls_ge_1ms"]) or 0 for k in v)
        def med(key):
            xs = [num(k[key]) for k in v if num(k[key]) is not None]; return st.median(xs) if xs else None
        mx = [num(k["lat_max_us"]) for k in v if num(k["lat_max_us"]) is not None]
        cpu = st.mean(num(k["srv_cpu_s"]) for k in v)
        fmt = lambda x: "NA" if x is None else f"{x:.0f}"
        print(f"{cfg} {m:18s} n={n} loss_trials={lossy} lost={lost:.0f} stalls={stalls:.0f} p50={fmt(med('lat_p50_us'))} p99={fmt(med('lat_p99_us'))} max={fmt(max(mx) if mx else None)} srv_cpu={cpu:.1f}")
print("\n== B: ring size scaling, drop-on-full client, futex wait. cell = mean metrics lost per trial (client-reported drops in brackets)")
B = collections.defaultdict(list)
for f, kv in rows(P + "_B.log"): B[(f[1], int(f[3]))].append(kv)
for cfg in "UB":
    print(cfg, " ".join(f"{sz//1024}K:{st.mean(num(k['lost']) for k in v):.0f}({st.mean(num(k['cli_dropped']) for k in v):.0f})" for (c, sz), v in sorted(B.items(), key=lambda x: x[0][1]) if c == cfg))
print("\n== C: unpaced, 6M metrics.  cell = mean delivered metrics/s (millions) | delivered fraction | receiver CPU s | client CPU s")
C = collections.defaultdict(list)
for f, kv in rows(P + "_C.log"): C[(f[1], f[2])].append(kv)
for cfg in "UB":
    for (c, m), v in sorted(C.items(), key=lambda x: x[0]):
        if c != cfg: continue
        rate = st.mean(num(k["srv_metric_per_s"]) for k in v) / 1e6
        frac = st.mean(num(k["delivered"]) / num(k["sent"]) for k in v)
        print(f"{cfg} {m:14s} n={len(v)} {rate:6.2f} M/s  delivered={frac:.4f}  srv_cpu={st.mean(num(k['srv_cpu_s']) for k in v):.2f}  cli_cpu={st.mean(num(k['cli_cpu_s']) for k in v):.2f}")

print("\n== E: many producers, unpaced, 6M metrics.  cell = mean delivered metrics/s (millions) | mean delivered fraction | receiver CPU s")
E = collections.defaultdict(list)
for f, kv in rows(P + "_E.log"): E[(f[1], f[2], f[3])].append(kv)
for (cfg, k, m), v in sorted(E.items()):
    ok = [x for x in v if num(x.get("sent"))]
    if not ok: continue
    print(f"{cfg} {k} {m:14s} n={len(ok)} {st.mean(num(x['srv_metric_per_s']) for x in ok)/1e6:6.2f} M/s delivered={st.mean(num(x['delivered'])/num(x['sent']) for x in ok):.4f} srv_cpu={st.mean(num(x['srv_cpu_s']) for x in ok):.2f}")
print("\n== F: 4 producers, 150k metrics/s in total, 20 s.  trials with loss / lost / reordered / stalls>=1ms / lat p50,p99 median / lat max")
F = collections.defaultdict(list)
for f, kv in rows(P + "_F.log"): F[(f[1], f[3])].append(kv)
for (cfg, m), v in sorted(F.items()):
    print(f"{cfg} {m:14s} n={len(v)} loss_trials={sum(1 for x in v if (num(x['lost']) or 0) > 0)} lost={sum(num(x['lost']) or 0 for x in v):.0f} reordered={sum(num(x['reordered']) or 0 for x in v):.0f} stalls={sum(num(x['stalls_ge_1ms']) or 0 for x in v):.0f} p50={st.median(num(x['lat_p50_us']) for x in v):.0f} p99={st.median(num(x['lat_p99_us']) for x in v):.0f} max={max(num(x['lat_max_us']) for x in v):.0f} cpu={st.mean(num(x['srv_cpu_s']) for x in v):.1f}")
