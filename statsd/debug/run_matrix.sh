#!/bin/bash
# Realistic-deployment matrix. Needs root (sets net.core.rmem_max to 25 MiB for the big-buffer configs, restores it on exit).
# configs: U = one metric/datagram, default rcvbuf (old tests); B = packed 1432-byte datagrams (DogStatsD client default for UDP), default rcvbuf;
#          D = packed + 25 MiB rcvbuf (Datadog high-throughput doc: rmem_max and dogstatsd_so_rcvbuf = 26214400); X = unpacked + 25 MiB.
# usage: run_matrix.sh [rounds]
cd "$(dirname "$0")/.."; out=results_matrix; mkdir -p $out
OLD=$(cat /proc/sys/net/core/rmem_max); trap 'echo $OLD > /proc/sys/net/core/rmem_max' EXIT
BIG=26214400
MODES=${MODES:-"c_recv c_epoll_et go_readfrom go_unpinned rust_tokio c_nb_spin"}
for r in $(seq ${1:-6}); do for cfg in U B D X; do for m in $MODES; do
  f=$out/$cfg.$m.$r
  case $cfg in U) b=""; rb=0;; B) b="-b 1432"; rb=0;; D) b="-b 1432"; rb=$BIG;; X) b=""; rb=$BIG;; esac
  [ $rb = 0 ] && echo $OLD > /proc/sys/net/core/rmem_max || echo $BIG > /proc/sys/net/core/rmem_max
  sflag=""; [ $rb != 0 ] && sflag="-s $rb"
  case $m in
    c_recv) cmd="./server -C 3 -i 300 -m -W r $sflag -Q $f.loss";;
    c_epoll_et) cmd="./server -C 3 -i 300 -m -W E $sflag -Q $f.loss";;
    c_nb_spin) cmd="./server -C 3 -i 300 -m -P $sflag -Q $f.loss";;
    go_readfrom) cmd="env RCVBUF=$rb taskset -c 3 readers/go_reader";;
    go_unpinned) cmd="env RCVBUF=$rb taskset -c 0,2-7 readers/go_reader";;
    rust_mt) cmd="env MT=1 RCVBUF=$rb taskset -c 0,2-7 readers/rust_mt_reader";;
    rust_tokio) cmd="env RCVBUF=$rb taskset -c 3 readers/rust_reader";;
  esac
  [ $rb = 0 ] && cmd=${cmd/RCVBUF=0/RCVBUF=}
  $cmd > $f.srv 2>/dev/null & sp=$!; sleep 0.4
  ./client -C 1 -r 150000 -n 3000000 $b -Q > $f.cli; wait $sp 2>/dev/null
  l=$(grep -o 'lost_inferred=[0-9]*' $f.srv | cut -d= -f2)
  case $m in c_*) s=$(awk '$2>=1000000' $f.loss.stalls 2>/dev/null | wc -l);; *) s=$(grep -o 'stalls_ge_1ms=[0-9]*' $f.srv | cut -d= -f2);; esac
  echo "$cfg $m $r lost=${l:-NA} stalls_ge_1ms=${s:-NA} sent_dg=$(grep -o ' dgrams=[0-9]*' $f.cli | head -1)"
done; done; done
