#!/bin/bash
# Per-CPU rings vs one shared ring, real ring_push (ringpercpu.c).  Usage: debug/run_percpu.sh > results_ringprobe/percpu.log
cd "$(dirname "$0")/.."
ALL=0,1,2,4,5,6,7   # everything except the consumer's CPU 3
for r in 1 2 3 4 5; do
  for k in 1 2 4; do C=$(echo 4,5,6,7 | cut -d, -f1-$k)
    echo -n "[pinned shared] "; ./ringpercpu -k $k -n 1 -C $C
    echo -n "[pinned percpu8] "; ./ringpercpu -k $k -n 8 -C $C
  done
  echo -n "[pinned percpu64 k=4] "; ./ringpercpu -k 4 -n 64 -C 4,5,6,7 -s 4
  echo -n "[pinned percpu256 k=4] "; ./ringpercpu -k 4 -n 256 -C 4,5,6,7 -s 2
  echo -n "[migrate/1000 shared k=4] "; ./ringpercpu -k 4 -n 1 -C $ALL -M 1000
  echo -n "[migrate/1000 percpu8 k=4] "; ./ringpercpu -k 4 -n 8 -C $ALL -M 1000
  echo -n "[migrate/10 percpu8 k=4] "; ./ringpercpu -k 4 -n 8 -C $ALL -M 10 -c 2000000
  echo -n "[migrate/1 percpu8 k=4] "; ./ringpercpu -k 4 -n 8 -C $ALL -M 1 -c 500000
  echo -n "[sleep shared k=4] "; ./ringpercpu -k 4 -n 1 -C 4,5,6,7 -W r
  echo -n "[sleep percpu8 k=4] "; ./ringpercpu -k 4 -n 8 -C 4,5,6,7 -W r
  echo -n "[sleep percpu8 k=1] "; ./ringpercpu -k 1 -n 8 -C 4 -W r
done
