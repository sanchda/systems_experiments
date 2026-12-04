#!/bin/bash
# How often does the ring server take the futex slow path, and what does a bounded spin before sleeping (-H us) cost?
# 150k metrics/s, 10 s trials, layouts U and B, ring 16 MiB, receiver CPU 3, client CPU 1. -H 0 spins 0 us (every empty ring goes to sleep).
# Output: layout H_us round produced sleeps doorbells stalls_ge_1ms lat_p99_us lat_max_us srv_cpu_s.  usage: run_ring_spin.sh [rounds]  (as the user who owns /dev/shm/st.ring, or no such file)
cd "$(dirname "$0")/.."; out=results_ring_spin; mkdir -p $out
fld() { grep -o "$2=[0-9.]*" $1 | head -1 | cut -d= -f2; }
for r in $(seq ${1:-2}); do for cfg in U B; do for h in 0 2 10 50 200; do
  f=$out/$cfg.$h.$r; b=""; [ $cfg = B ] && b="-b 1432"; rm -f /dev/shm/st.ring
  /usr/bin/time -f %U+%S -o $f.srvcpu ./server -C 3 -i 300 -m -W h -H $h -s 16777216 -I ring:/dev/shm/st.ring -Q $f.loss > $f.srv 2>$f.err & sp=$!; sleep 0.5
  ./client -C 1 $b -I ring:/dev/shm/st.ring -r 150000 -n 1500000 -Q > $f.cli; wait $sp 2>/dev/null
  echo "$cfg $h $r produced=$(fld $f.srv dgrams) sleeps=$(fld $f.srv ring_sleeps) doorbells=$(fld $f.srv ring_doorbells) stalls_ge_1ms=$(awk '$2>=1000000' $f.loss.stalls | wc -l) lat_p99_us=$(fld $f.srv lat_p99_us) lat_max_us=$(fld $f.srv lat_max_us) srv_cpu_s=$(tail -1 $f.srvcpu | awk -F+ '{print $1+$2}') lost=$(fld $f.srv lost_inferred)"
done; done; done
