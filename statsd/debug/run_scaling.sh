#!/bin/bash
# Socket receive-buffer scaling: loss vs SO_RCVBUF in powers of two. Needs root (raises net.core.rmem_max to 64 MiB, restored on exit).
# cfgs: U = one metric per datagram; B = metrics packed into 1432-byte datagrams. Rate 150k metrics/s, 20 s, client CPU 1, receivers pinned to CPU 3
# (rust_mt: CPUs 0,2-7, multi-thread runtime). Each trial also records user+sys CPU seconds of the receiver and the client (/usr/bin/time).
# Output line: cfg recv size round lost stalls_ge_1ms srv_cpu_s cli_cpu_s rcvbuf_eff(C server only)
# usage: run_scaling.sh [rounds]
cd "$(dirname "$0")/.."; out=results_scaling; mkdir -p $out
OLD=$(cat /proc/sys/net/core/rmem_max); trap 'echo $OLD > /proc/sys/net/core/rmem_max' EXIT
echo 67108864 > /proc/sys/net/core/rmem_max
SIZES=${SIZES:-"2048 4096 8192 16384 32768 65536 131072 262144 524288 1048576 2097152 4194304 8388608 16777216 33554432"}
RECVS=${RECVS:-"c_recv go_readfrom rust_mt"}
T="/usr/bin/time -f %U+%S"
for r in $(seq ${1:-3}); do for cfg in U B; do for m in $RECVS; do for sz in $SIZES; do
  f=$out/$cfg.$m.$sz.$r; b=""; [ $cfg = B ] && b="-b 1432"
  case $m in
    c_recv) cmd="$T -o $f.srvcpu ./server -C 3 -i 300 -m -W r -s $sz -Q $f.loss";;
    go_readfrom) cmd="$T -o $f.srvcpu env RCVBUF=$sz taskset -c 3 readers/go_reader";;
    rust_mt) cmd="$T -o $f.srvcpu env MT=1 RCVBUF=$sz taskset -c 0,2-7 readers/rust_mt_reader";;
  esac
  $cmd > $f.srv 2>/dev/null & sp=$!; sleep 0.4
  $T -o $f.clicpu ./client -C 1 -r 150000 -n 3000000 $b -Q > $f.cli; wait $sp 2>/dev/null
  l=$(grep -o 'lost_inferred=[0-9]*' $f.srv | cut -d= -f2)
  case $m in c_*) s=$(awk '$2>=1000000' $f.loss.stalls 2>/dev/null | wc -l);; *) s=$(grep -o 'stalls_ge_1ms=[0-9]*' $f.srv | cut -d= -f2);; esac
  cpu() { tail -1 $1 | awk -F+ '{print $1+$2}'; }
  echo "$cfg $m $sz $r ${l:-NA} ${s:-NA} $(cpu $f.srvcpu) $(cpu $f.clicpu) $(grep -o 'rcvbuf_eff=[0-9]*' $f.srv | cut -d= -f2)"
done; done; done; done
