import re,collections,sys
d=collections.OrderedDict()
for l in open("results_ringprobe/consumer.log"):
    m=re.match(r'\[(.*?)\].*?min ([\d.]+) ns/rec.*?median ([\d.]+) ns/rec',l)
    if m: d.setdefault(m[1],[]).append((float(m[2]),float(m[3])))
def med(x): x=sorted(x); return x[len(x)//2]
print("%-28s %8s %8s   (ns per record, median of 3 invocations of the per-process min / median-of-5)"%("config","min","median"))
for k,v in d.items(): print("%-28s %8.2f %8.2f"%(k,med([a for a,_ in v]),med([b for _,b in v])))
