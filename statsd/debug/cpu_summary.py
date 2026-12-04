#!/usr/bin/env python3
# Summarise results_cpu_{S,F,N}.log (from debug/run_cpu.sh): CPU cost per metric, split client/server and user/system.
# usage: cpu_summary.py [--csv]
import sys, collections, statistics as st
def load(fn):
    rows = []
    try: lines = open(fn).read().splitlines()
    except OSError: return rows
    for l in lines:
        f = l.split()
        if len(f) < 24: continue
        scen, cfg, k, recv, rnd = f[0], f[1], int(f[2][1:]), f[3], int(f[4])
        kv = {x.split("=")[0]: x.split("=")[1] for x in f if "=" in x}
        i = f.index("srv:"); j = f.index("cli:")
        keys = ["user_ns", "sys_ns", "cyc_u", "cyc_k", "ins_u", "ins_k", "ctxsw"]
        srv = dict(zip(keys, map(int, f[i + 1:i + 8]))); cli = dict(zip(keys, map(int, f[j + 1:j + 8])))
        sent = int(kv["sent"]); deliv = int(kv["delivered"]) if kv["delivered"] != "NA" else 0
        rows.append(dict(scen=scen, cfg=cfg, k=k, recv=recv, rnd=rnd, sent=sent, deliv=deliv, wall=float(kv["wall_s"]), srv=srv, cli=cli))
    return rows
S, F, N = load("results_cpu_S.log"), load("results_cpu_F.log"), load("results_cpu_N.log")
# null baseline: client-only cost per metric (user, sys ns) for each scenario type and layout, mean over trials
base = {}
for r in N:
    base.setdefault((r["scen"], r["cfg"]), []).append((r["cli"]["user_ns"] / r["sent"], r["cli"]["sys_ns"] / r["sent"]))
base = {k: (st.mean(x[0] for x in v), st.mean(x[1] for x in v)) for k, v in base.items()}
def table(rows, scen):
    print(f"\n=== scenario {scen}: {'saturation (unpaced, ring never full)' if scen == 'S' else 'fixed 150k metrics/s, 20 s, sleeping pacer'} ===")
    print("CPU ns per DELIVERED metric, mean of trials.  cli_* = all client processes summed, srv_* = the server.  'cli-gen' subtracts the load generator's own cost (null transport).")
    print(f"{'layout':6s}{'k':>2s} {'receiver':14s}{'n':>2s} {'deliv%':>7s} {'srv_user':>8s}{'srv_sys':>8s} {'cli_user':>8s}{'cli_sys':>8s} {'total':>7s} | {'cli-gen user':>12s}{'sys':>6s}{'total*':>8s}", end="")
    print(f" {'srv ucores':>10s}{'cli ucores':>11s}" if scen == "F" else "")
    keyf = lambda r: (r["cfg"], r["k"], r["recv"])
    groups = collections.defaultdict(list)
    for r in rows: groups[keyf(r)].append(r)
    for key in sorted(groups):
        v = groups[key]; cfg, k, recv = key
        per = lambda side, c: st.mean(r[side][c] / max(r["deliv"], 1) for r in v)
        su, ss, cu, cs = per("srv", "user_ns"), per("srv", "sys_ns"), per("cli", "user_ns"), per("cli", "sys_ns")
        b = base.get((scen, cfg), (0, 0))
        frac = st.mean(r["deliv"] / r["sent"] for r in v)
        # client cost net of generation: scale baseline (per sent metric) to per delivered metric
        gu, gs = b[0] / frac, b[1] / frac
        net_u, net_s = max(cu - gu, 0), max(cs - gs, 0)
        line = f"{cfg:6s}{k:>2d} {recv:14s}{len(v):>2d} {100*frac:>6.1f}% {su:8.0f}{ss:8.0f} {cu:8.0f}{cs:8.0f} {su+ss+cu+cs:7.0f} | {net_u:12.0f}{net_s:6.0f}{su+ss+net_u+net_s:8.0f}"
        if scen == "F":
            w = st.mean(r["wall"] for r in v)
            line += f" {st.mean((r['srv']['user_ns']+r['srv']['sys_ns'])/1e9/w for r in v)*1e6:10.0f}{st.mean((r['cli']['user_ns']+r['cli']['sys_ns'])/1e9/w for r in v)*1e6:11.0f}"
        print(line)
def cyc_table(rows, scen):
    print(f"\n=== scenario {scen}: CPU CYCLES per delivered metric (hardware counters: cycles:u / cycles:k), mean of trials ===")
    print("Cycles count only instructions the guest actually executed; the time columns above also include time the VM spent in timer/HLT exits.")
    print(f"{'layout':6s}{'k':>2s} {'receiver':14s} {'srv_u':>7s}{'srv_k':>7s} {'cli_u':>7s}{'cli_k':>7s} {'total':>7s}   {'ctxsw/1k metrics srv':>21s}{'cli':>6s}")
    groups = collections.defaultdict(list)
    for r in rows: groups[(r["cfg"], r["k"], r["recv"])].append(r)
    for (cfg, k, recv), v in sorted(groups.items()):
        p = lambda side, c: st.mean(r[side][c] / max(r["deliv"], 1) for r in v)
        a, b, c, d = p("srv", "cyc_u"), p("srv", "cyc_k"), p("cli", "cyc_u"), p("cli", "cyc_k")
        print(f"{cfg:6s}{k:>2d} {recv:14s} {a:7.0f}{b:7.0f} {c:7.0f}{d:7.0f} {a+b+c+d:7.0f}   {1000*p('srv','ctxsw'):21.1f}{1000*p('cli','ctxsw'):6.1f}")
if "--csv" in sys.argv:
    print("scen,layout,k,recv,round,sent,delivered,wall_s,srv_user_ns,srv_sys_ns,cli_user_ns,cli_sys_ns,srv_cyc_u,srv_cyc_k,cli_cyc_u,cli_cyc_k")
    for r in S + F: print(",".join(map(str, [r["scen"], r["cfg"], r["k"], r["recv"], r["rnd"], r["sent"], r["deliv"], r["wall"], r["srv"]["user_ns"], r["srv"]["sys_ns"], r["cli"]["user_ns"], r["cli"]["sys_ns"], r["srv"]["cyc_u"], r["srv"]["cyc_k"], r["cli"]["cyc_u"], r["cli"]["cyc_k"]])))
    sys.exit()
print("null-transport baseline (client alone), ns per metric user/sys:", {f"{a}.{b}": f"{v[0]:.0f}/{v[1]:.0f}" for (a, b), v in sorted(base.items())})
table(S, "S"); table(F, "F"); cyc_table(S, "S"); cyc_table(F, "F")
