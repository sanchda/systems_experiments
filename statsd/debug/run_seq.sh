#!/bin/bash
# Interleaved placement study with sequence-number loss tracking.
# usage: run_seq.sh outdir rounds dur rate "label:servercpu:clientcpu" ...
# Per trial writes: srv, cli, loss (+.stalls), irq/softirq deltas for the server CPU.
cd "$(dirname "$0")/.."
O=$1 R=$2 D=$3 RATE=$4; shift 4; mkdir -p $O
snap() { # cpu -> irq_total timer sched rcu net_rx tasklet+hrtimer
  awk -v c=$(( $1 + 2 )) 'NR>1 && $c ~ /^[0-9]+$/ {s+=$c} END{printf "%d ", s}' /proc/interrupts
  awk -v c=$(( $1 + 2 )) 'NR>1{v[$1]=$c} END{printf "%d %d %d %d %d", v["TIMER:"], v["SCHED:"], v["RCU:"], v["NET_RX:"], v["TASKLET:"]+v["HRTIMER:"]}' /proc/softirqs
}
for r in $(seq $R); do for cfg in "$@"; do
  IFS=: read L SC CC <<<"$cfg"; f=$O/$L.$r
  n=$(awk -v r=$RATE -v d=$D 'BEGIN{printf "%d", r*d}')
  a=$(snap $SC)
  ./server -C $SC -i 300 -m -Q $f.loss > $f.srv 2>/dev/null & sp=$!
  sleep 0.3
  ./client -C $CC -r $RATE -n $n -Q > $f.cli
  wait $sp 2>/dev/null
  b=$(snap $SC)
  echo "$a $b" | awk '{n=NF/2; printf "d_irq=%d d_timer=%d d_sched=%d d_rcu=%d d_netrx=%d d_tasklet_hrt=%d\n", $(n+1)-$1,$(n+2)-$2,$(n+3)-$3,$(n+4)-$4,$(n+5)-$5,$(n+6)-$6}' > $f.irq
  echo "r$r $L $(grep -o 'seq.*' $f.srv) $(grep -o 't0_runq_wait_ms=[0-9.]*' $f.srv) $(cat $f.irq)"
done; done
