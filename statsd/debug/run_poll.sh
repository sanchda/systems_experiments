#!/bin/bash
# Blocking server (vCPU halts when idle) vs busy-poll server (-P), interleaved. 150k/s, 20 s, server CPU 3, client CPU 1.
cd "$(dirname "$0")/.."; out=results_poll; mkdir -p $out
for r in $(seq ${1:-10}); do for m in block poll; do
  f=$out/$m.$r; flag=""; [ $m = poll ] && flag=-P
  ./server -C 3 -i 300 -m $flag -Q $f.loss > $f.srv 2>/dev/null & sp=$!; sleep 0.3
  ./client -C 1 -r 150000 -n 3000000 -Q > $f.cli; wait $sp 2>/dev/null
  echo "$m.$r $(grep -o 'lost_inferred=[0-9]*' $f.srv) $(grep -o 'loss_runs=[0-9]*' $f.srv) stalls>=1ms=$(awk '$2>=1000000' $f.loss.stalls | wc -l)"
done; done
