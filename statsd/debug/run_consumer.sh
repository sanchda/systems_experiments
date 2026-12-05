#!/bin/bash
# Consumer-only drain cost.  Usage: debug/run_consumer.sh > results_ringprobe/consumer.log   (ns per record, drain only)
cd "$(dirname "$0")/.."
B=./consumer_bench
for r in 1 2 3; do
  # A: rings x order x batch x who filled the data (same process: consumer's page tables already populated)
  for f in s o c; do
    for b in 64 1024; do echo -n "[A f=$f n=1 b=$b] "; $B -n 1 -b $b -f $f -i -t 5; done
    for n in 2 4 8; do for o in rr seq; do for b in 64 1024; do
      echo -n "[A f=$f n=$n o=$o b=$b] "; $B -n $n -o $o -b $b -f $f -i -t 5
    done; done; done
  done
  # B: page faults in the consumer's own mapping (filled by another process) vs pre-populated
  for n in 1 4; do for x in "-x" "-x -P"; do echo -n "[B n=$n $x] "; $B -n $n -f o -i -t 5 $x; done; done
  # C: software prefetch distance (records ahead)
  for p in 0 8 32 128; do echo -n "[C n=4 p=$p] "; $B -n 4 -f o -i -t 5 -x -P -p $p; done
  # D: dataset size (100k records = 4 MB fits in an L3; 1.5M = 60 MB does not)
  for n in 1 4; do echo -n "[D c=100000 n=$n] "; $B -n $n -c 100000 -f o -i -t 5 -x -P; done
done
echo finished
