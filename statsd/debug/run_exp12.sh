#!/bin/bash
# Exp 1: baseline vs this-session's claude process kept off CPUs 1,3 (interleaved).  Exp 2: CPU hog on the server's CPU.
# Server CPU 3, client CPU 1, 150k/s, 20 s.  claude affinity is always restored.
cd "$(dirname "$0")/.."
CP=$(pgrep -fo 'claude -p'); [ -z "$CP" ] && CP=$(pgrep -o claude)
trap 'taskset -a -p -c 0-3 $CP >/dev/null; kill $HOG 2>/dev/null' EXIT
trial() { # file
  ./server -C 3 -i 300 -m -Q $1.loss > $1.srv 2>/dev/null & sp=$!; sleep 0.3
  ./client -C 1 -r 150000 -n 3000000 -Q > $1.cli; wait $sp 2>/dev/null
  echo "$(basename $1) $(grep -o 'lost_inferred=[0-9]*' $1.srv) $(grep -o 'loss_runs=[0-9]*' $1.srv) $(grep -o 't0_runq_wait_ms=[0-9.]*' $1.srv)"
}
mkdir -p results_exp1 results_exp2
echo "### EXP1"; for r in $(seq 20); do for m in base excl; do
  if [ $m = excl ]; then taskset -a -p -c 0,2 $CP >/dev/null; else taskset -a -p -c 0-3 $CP >/dev/null; fi
  trial results_exp1/$m.$r
done; done
echo "### EXP2"; taskset -a -p -c 0,2 $CP >/dev/null
for r in $(seq 6); do for m in none nice0 nice19; do
  HOG=
  case $m in nice0) taskset -c 3 nice -n 0 bash -c 'while :; do :; done' & HOG=$!;; nice19) taskset -c 3 nice -n 19 bash -c 'while :; do :; done' & HOG=$!;; esac
  trial results_exp2/$m.$r
  [ -n "$HOG" ] && { kill $HOG; wait $HOG 2>/dev/null; }
done; done
echo "### DONE"
