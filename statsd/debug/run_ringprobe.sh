#!/bin/bash
# Ablations of the multi-producer ring push (todo.md item 1).  Usage: debug/run_ringprobe.sh > results_ringprobe/ablate.log
cd "$(dirname "$0")/.."
for v in "" "-F" "-X" "-G 8" "-G 8 -F" "-P" "-P -F" "-P -G 8"; do
  for k in 1 2 4; do
    C=$(echo 4,5,6,7 | cut -d, -f1-$k)
    for i in 1 2 3 4 5; do echo -n "[$v] "; ./ringprobe -k $k -C $C -W z -c 20000000 $v; done
  done
done
