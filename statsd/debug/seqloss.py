#!/usr/bin/env python3
# Analyse server -Q output: one row per run of missing sequence numbers.
# usage: seqloss.py loss.txt [rate_per_s]
import sys, statistics as st
rows=[tuple(map(int,l.split())) for l in open(sys.argv[1])]
rate=float(sys.argv[2]) if len(sys.argv)>2 else 250000
if not rows: print("no loss"); sys.exit()
n=[r[2] for r in rows]
print(f"loss runs={len(rows)} lost={sum(n)}")
b={"1":0,"2-3":0,"4-15":0,"16-99":0,"100-499":0,"500+":0}
for x in n:
    k="1" if x==1 else "2-3" if x<4 else "4-15" if x<16 else "16-99" if x<100 else "100-499" if x<500 else "500+"
    b[k]+=1
print("run length (datagrams) histogram:",b)
print("run length median=%d max=%d  (lost-ordered share of top 5 runs: %.0f%%)"%(st.median(n),max(n),100*sum(sorted(n)[-5:])/sum(n)))
# gap in the receive stream around the loss: time between last good recv and next good recv
g=[(r[4]-r[3])/1e6 for r in rows]
print("recv gap across loss run, ms: median=%.2f max=%.2f"%(st.median(g),max(g)))
# gap between sends bracketing the loss (client side): was the client itself pausing?
sg=[(r[6]-r[5])/1e6 for r in rows]
print("send-time gap across loss run, ms: median=%.2f max=%.2f  (expected ~%.3f per datagram x (n+1))"%(st.median(sg),max(sg),1e3/rate))
# spacing between consecutive runs (by send time), ms
rows_s=sorted(rows,key=lambda r:r[5])
d=[(b[5]-a[5])/1e6 for a,b in zip(rows_s,rows_s[1:])]
if d:
    print("spacing between loss runs, ms: min=%.1f p25=%.1f median=%.1f p75=%.1f max=%.1f"%(min(d),*st.quantiles(d,n=4)[::2][:1],st.median(d),st.quantiles(d,n=4)[2],max(d)) if len(d)>3 else d)
    from collections import Counter
    # periodicity check: spacing modulo candidate periods (1,2,4,10 ms; 250 Hz tick=4ms)
    for per in (1,2,4,10):
        ph=[((r[5]/1e6)%per)/per for r in rows_s]
        # concentration of phase: mean resultant length
        import math
        c=sum(math.cos(2*math.pi*p) for p in ph)/len(ph); s=sum(math.sin(2*math.pi*p) for p in ph)/len(ph)
        print(f"  phase concentration at {per} ms period: R={math.hypot(c,s):.2f} (0=uniform, 1=locked)")
# loss-run lengths vs gap prediction
print("lost_n vs gap*rate-222 prediction (first 8):")
for r in rows[:8]: print("  n=%d  gap_ms=%.2f  predicted=%d"%(r[2],(r[4]-r[3])/1e6,max(0,(r[4]-r[3])/1e9*rate-222)))

# ---- join with receive stalls (server.stalls file: t_end_ns gap_ns), if present
import os, bisect
sf=sys.argv[1]+".stalls"
if os.path.exists(sf):
    S=sorted(tuple(map(int,l.split())) for l in open(sf))
    S=S[1:-1] if len(S)>2 else S   # drop startup / idle-exit artefacts
    ends=[s[0] for s in S]
    big=[s for s in S if s[1]>=1_000_000]
    print(f"receive stalls >0.2ms: {len(S)}   >=1ms: {len(big)}   max={max((s[1] for s in S),default=0)/1e6:.2f} ms")
    hit=0; matched=set()
    for r in rows:
        i=bisect.bisect_right(ends,r[3]); j=bisect.bisect_left(ends,r[3]-3_000_000)
        c=[S[k] for k in range(j,i)]
        if c:
            hit+=1; m=max(c,key=lambda s:s[1]); matched.add(m)
    print(f"loss runs preceded (within 3ms) by a receive stall: {hit}/{len(rows)}")
    for r in rows[:10]:
        i=bisect.bisect_right(ends,r[3]); j=bisect.bisect_left(ends,r[3]-3_000_000)
        c=[S[k] for k in range(j,i)]
        m=max(c,key=lambda s:s[1])[1]/1e6 if c else 0
        print(f"  lost n={r[2]:5d}  stall={m:6.2f} ms  predicted lost ~ {max(0,m/1e3*rate-222):.0f}")
    nl=[s for s in big if s not in matched]
    print(f"stalls >=1ms with NO loss: {len(nl)}  (expected if stall*rate < ~222 pkts i.e. < {222/rate*1e3:.2f} ms)")
    if S:
        import collections
        h=collections.Counter()
        for s in S:
            g=s[1]/1e6; h["0.2-0.5" if g<.5 else "0.5-1" if g<1 else "1-2" if g<2 else "2-4" if g<4 else "4-8" if g<8 else "8+"]+=1
        print("stall length histogram (ms):",dict(h))
        d=[(b[0]-a[0])/1e6 for a,b in zip(S,S[1:]) if a[1]>=1_000_000 and b[1]>=1_000_000]

    # classify: client pause (send gap ~ recv gap) vs server stall (send gap small, packet waited in queue)
    cl=[s for s in S if s[2]>0.7*s[1]]; sv=[s for s in S if s[2]<=0.7*s[1]]
    print(f"stalls by cause: client-side pause={len(cl)}  server-side (receiver not reading)={len(sv)}")
    sb=[s for s in sv if s[1]>=1_000_000]
    print(f"  server-side >=1ms: {len(sb)}; of those, loss followed: {sum(1 for s in sb if s in matched)}")
