import re,sys,collections
d=collections.defaultdict(list)
for l in open(sys.argv[1]):
    m=re.match(r'\[(.*?)\] k=(\d+).*?([\d.]+) Mrec/s',l)
    if m: d[(m[1],int(m[2]))].append(float(m[3]))
vs=[]
for (v,k) in d:
    if v not in vs: vs.append(v)
print("%-12s"%"variant", *["k=%d (min/med/max)"%k for k in (1,2,4)], sep="  ")
for v in vs:
    row=[]
    for k in (1,2,4):
        x=sorted(d[(v,k)]); row.append("%5.1f %5.1f %5.1f"%(x[0],x[len(x)//2],x[-1]) if x else "-")
    print("%-12s"%(v or "base"),*row,sep="  ")
