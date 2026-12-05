#!/bin/bash
# Live producers (separate processes), consumer tuning: populate / larger visit / prefetch next ring.  Usage: debug/run_live_consumer.sh > results_ringprobe/live_consumer.log
cd "$(dirname "$0")/.."
CPUS=4,5,6,7,0,1,2; cl() { echo $CPUS | cut -d, -f1-$1; }
for r in 1 2 3 4 5; do for k in 4 6; do
  for v in "" "-P" "-P -v 1024" "-P -v 1024 -Q"; do
    echo -n "[percpu8 $v] "; ./ringpercpu -k $k -C $(cl $k) -n 8 -a c $v
  done
  for v in "" "-P" "-P -v 1024"; do
    echo -n "[shared+blk64 $v] "; ./ringpercpu -k $k -C $(cl $k) -B 64 $v
  done
done; done
echo finished
