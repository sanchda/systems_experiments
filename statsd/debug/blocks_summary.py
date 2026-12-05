import re,sys,collections
def rows(f):
    for l in open(f):
        m=re.match(r'\[(.*?)\] (\w+) k=(\d+) rings=(\d+).*?([\d.]+) Mrec/s\s+rec/batch=([\d.]+)\s+rec/claim=([\d.]+)\s+pad=([\d.]+)%',l)
        if m: yield m[1],int(m[3]),float(m[5]),float(m[6]),float(m[7]),float(m[8]),l
def tab(f,keyorder=None):
    d=collections.OrderedDict()
    for v,k,t,b,c,p,l in rows(f): d.setdefault((v,k),[]).append((t,b,c,p))
    return d
def med(x): x=sorted(x); return x[len(x)//2]
which=sys.argv[1]; f=f"results_ringprobe/blocks_{which}.log"
if which in "AB":
    d=tab(f); ks=sorted({k for _,k in d}); vs=list(dict.fromkeys(v for v,_ in d))
    print("median [min-max] M records/s, 5 interleaved runs; separate producer processes")
    print("%-16s"%"variant"+"".join("%-26s"%("k=%d"%k) for k in ks)+"  rec/claim  pad%")
    for v in vs:
        row="%-16s"%v
        for k in ks:
            t=sorted(x[0] for x in d[(v,k)]); row+="%-26s"%("%.1f [%.1f-%.1f]"%(med(t),t[0],t[-1]))
        any_=d[(v,ks[0])]; row+="  %8.1f  %5.1f"%(med([x[2] for x in any_]),med([x[3] for x in any_]))
        print(row)
else:
    lat=collections.defaultdict(list)
    for l in open(f):
        m=re.match(r'\[(.*?)\].*?([\d.]+) Mrec/s.*?lat_us p50=([\d.]+) p99=([\d.]+) max=([\d.]+)',l)
        if m: lat[m[1]].append(tuple(map(float,m.groups()[2:5])))
    print("paced 4 x 37.5k rec/s (150k total), latency send->receipt, medians of 3 runs (us)")
    for k,v in lat.items(): print("%-22s p50=%7.1f p99=%8.1f max=%9.1f"%(k,med([x[0] for x in v]),med([x[1] for x in v]),med([x[2] for x in v])))
