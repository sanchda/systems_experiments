import re,sys,collections,statistics as st
N=20e6; rows=collections.defaultdict(list); cur=None
for l in open(sys.argv[1]):
    m=re.match(r'RUN \[(.*)\] k=(\d)',l)
    if m: cur={'v':m[1],'k':int(m[2])}; rows[(m[1],int(m[2]))].append(cur); continue
    m=re.search(r'([\d.]+) Mrec/s',l)
    if m and cur is not None: cur['t']=float(m[1]); continue
    f=l.strip().split(',')
    if len(f)>2 and cur is not None and f[0].isdigit(): cur[f[2]]=int(f[0])/N
cols=[('t','Mrec/s'),('ls_refills_from_sys.ls_mabresp_lcl_cache','c2c fills'),('ls_refills_from_sys.ls_mabresp_lcl_l2','l2 fills'),('l2_request_g1.change_to_x','chg_to_x'),('l2_request_g1.rd_blk_x','rd_blk_x')]
print("per record, median of runs")
print("%-8s %2s "%("variant","k")+" ".join("%10s"%c[1] for c in cols))
for (v,k) in sorted(rows,key=lambda x:(x[0],x[1])):
    print("%-8s %2d "%(v or "base",k)+" ".join(("%10.2f"%st.median([r[c] for r in rows[(v,k)] if c in r]) if any(c in r for r in rows[(v,k)]) else "%10s"%"-") for c,_ in cols))
