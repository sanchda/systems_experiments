#!/bin/bash
# Benchmark of the shared-file ring transport against the socket transports. Needs root (raises net.core.rmem_max to 64 MiB, restored on exit).
#  A  parity: 150k metrics/s, 20 s, layouts U (one metric per message) and B (packed to 1432 B), ring 16 MiB (UDP default buffer 212992 or 25 MiB)
#  B  ring-size scaling with drop-on-full client (-N): loss vs ring bytes, layouts U and B, futex wait
#  C  throughput: client unpaced, 3M metrics, no -Q tagging; delivered metrics/s and CPU, layouts U and B
#  E  many producers, unpaced: 1, 2 and 4 client threads (CPUs 4-7), ring vs UDP, delivered metrics/s and CPU
#  F  many producers, paced: 150k metrics/s in total from 4 client threads (CPUs 4-7), loss / stalls / latency
# usage: run_ring.sh <part: A|B|C|E|F> [rounds]
cd "$(dirname "$0")/.."; part=${1:?A|B|C}; rounds=${2:-3}; out=results_ring; mkdir -p $out
OLD=$(cat /proc/sys/net/core/rmem_max); trap 'echo $OLD > /proc/sys/net/core/rmem_max; rm -f /dev/shm/st.ring /var/tmp/st.ring' EXIT
echo 67108864 > /proc/sys/net/core/rmem_max
T="/usr/bin/time -f %U+%S"
cpu() { tail -1 $1 | awk -F+ '{print $1+$2}'; }
BIG=26214400
# start_server <name> <file-prefix> <tagflag> <size>   sets $cmd for the receiver
srv_cmd() { # m f sz Q
  local m=$1 f=$2 sz=$3 Q=$4
  case $m in
    udp_recv) echo "./server -C 3 -i 300 -m -W r $Q";;
    udp_recv_25M) echo "./server -C 3 -i 300 -m -W r -s $BIG $Q";;
    udp_epoll_et_25M) echo "./server -C 3 -i 300 -m -W E -s $BIG $Q";;
    udp_spin_25M) echo "./server -C 3 -i 300 -m -P -s $BIG $Q";;
    go_25M) echo "env RCVBUF=$BIG taskset -c 3 readers/go_reader";;
    rust_mt_25M) echo "env MT=1 RCVBUF=$BIG taskset -c 0,2-7 readers/rust_mt_reader";;
    ring_futex) echo "./server -C 3 -i 300 -m -W r -s $sz -I ring:/dev/shm/st.ring $Q";;
    ring_hybrid) echo "./server -C 3 -i 300 -m -W h -s $sz -I ring:/dev/shm/st.ring $Q";;
    ring_spin) echo "./server -C 3 -i 300 -m -W z -s $sz -I ring:/dev/shm/st.ring $Q";;
    ring_futex_disk) echo "./server -C 3 -i 300 -m -W r -s $sz -I ring:/var/tmp/st.ring $Q";;
  esac
}
cli_args() { # m
  case $1 in ring_futex_disk) echo "-I ring:/var/tmp/st.ring";; ring_*) echo "-I ring:/dev/shm/st.ring";; esac
}
# trial <tag> <mode> <layout> <ringsize> <client extra> <Q on/off>
trial() {
  local tag=$1 m=$2 cfg=$3 sz=$4 extra=$5 q=$6 f=$out/$1; local b=""; [ $cfg = B ] && b="-b 1432"
  local Q=""; [ $q = 1 ] && Q="-Q $f.loss"
  rm -f /dev/shm/st.ring /var/tmp/st.ring # a ring file left by another user makes the root server's create fail (fs.protected_regular)
  local cmd; cmd=$(srv_cmd $m $f $sz "$Q")
  $T -o $f.srvcpu $cmd > $f.srv 2>$f.err & local sp=$!; sleep 0.5
  $T -o $f.clicpu ./client -C ${CC:-1} $b $(cli_args $m) $extra $( [ $q = 1 ] && echo -Q ) > $f.cli; wait $sp 2>/dev/null
}
fld() { grep -o "$2=[0-9.]*" $1 | head -1 | cut -d= -f2; }
if [ $part = A ]; then
  for r in $(seq $rounds); do for cfg in U B; do for m in udp_recv udp_recv_25M udp_epoll_et_25M udp_spin_25M go_25M rust_mt_25M ring_futex ring_hybrid ring_spin ring_futex_disk; do
    tag=A.$cfg.$m.$r; trial $tag $m $cfg 16777216 "-r 150000 -n 3000000" 1; f=$out/$tag
    case $m in go_*|rust_*) l=$(fld $f.srv lost_inferred); s=$(fld $f.srv stalls_ge_1ms); p50=NA; p99=NA; mx=NA;;
      *) l=$(fld $f.srv lost_inferred); s=$(awk '$2>=1000000' $f.loss.stalls 2>/dev/null | wc -l); p50=$(fld $f.srv lat_p50_us); p99=$(fld $f.srv lat_p99_us); mx=$(fld $f.srv lat_max_us);; esac
    echo "A $cfg $m $r lost=${l:-NA} stalls_ge_1ms=${s:-NA} lat_p50_us=${p50:-NA} lat_p99_us=${p99:-NA} lat_max_us=${mx:-NA} srv_cpu_s=$(cpu $f.srvcpu) cli_cpu_s=$(cpu $f.clicpu)"
  done; done; done
elif [ $part = B ]; then
  for r in $(seq $rounds); do for cfg in U B; do for sz in 4096 8192 16384 32768 65536 131072 262144; do
    tag=B.$cfg.ring_futex.$sz.$r; trial $tag ring_futex $cfg $sz "-r 150000 -n 3000000 -N" 1; f=$out/$tag
    echo "B $cfg ring_futex $sz $r lost=$(fld $f.srv lost_inferred) cli_dropped=$(fld $f.cli eagain_metrics) ring_dropped=$(fld $f.srv ring_dropped) stalls_ge_1ms=$(awk '$2>=1000000' $f.loss.stalls 2>/dev/null | wc -l)"
  done; done; done
elif [ $part = C ]; then
  for r in $(seq $rounds); do for cfg in U B; do for m in udp_recv udp_recv_25M udp_spin_25M ring_futex ring_hybrid ring_spin; do
    tag=C.$cfg.$m.$r; trial $tag $m $cfg 16777216 "-n 6000000" 0; f=$out/$tag
    echo "C $cfg $m $r client_metric_per_s=$(fld $f.cli metric_per_s) delivered=$(fld $f.srv metrics) sent=$(fld $f.cli metrics) srv_metric_per_s=$(fld $f.srv metric_per_s) srv_cpu_s=$(cpu $f.srvcpu) cli_cpu_s=$(cpu $f.clicpu) client_eagain=$(fld $f.cli eagain_metrics)"
  done; done; done
elif [ $part = E ]; then
  for r in $(seq $rounds); do for cfg in U B; do for k in 1 2 4; do for m in udp_recv udp_recv_25M ring_futex ring_hybrid; do
    tag=E.$cfg.k$k.$m.$r; CC=4 trial $tag $m $cfg 16777216 "-c $k -n 6000000" 0; f=$out/$tag
    echo "E $cfg k$k $m $r client_metric_per_s=$(fld $f.cli metric_per_s) delivered=$(fld $f.srv metrics) sent=$(fld $f.cli metrics) srv_metric_per_s=$(fld $f.srv metric_per_s) srv_cpu_s=$(cpu $f.srvcpu) cli_cpu_s=$(cpu $f.clicpu) client_eagain=$(fld $f.cli eagain_metrics)"
  done; done; done; done
elif [ $part = F ]; then
  for r in $(seq $rounds); do for cfg in U B; do for m in udp_recv udp_recv_25M ring_futex ring_hybrid; do
    tag=F.$cfg.k4.$m.$r; CC=4 trial $tag $m $cfg 16777216 "-c 4 -r 150000 -n 3000000" 1; f=$out/$tag
    echo "F $cfg k4 $m $r lost=$(fld $f.srv lost_inferred) reordered=$(fld $f.srv reordered) stalls_ge_1ms=$(awk '$2>=1000000' $f.loss.stalls 2>/dev/null | wc -l) lat_p50_us=$(fld $f.srv lat_p50_us) lat_p99_us=$(fld $f.srv lat_p99_us) lat_max_us=$(fld $f.srv lat_max_us) srv_cpu_s=$(cpu $f.srvcpu)"
  done; done; done
fi
