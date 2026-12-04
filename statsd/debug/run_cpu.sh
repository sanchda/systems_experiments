#!/bin/bash
# CPU cost per metric of each transport, measured with `perf stat` on EVERY process (each server and each client instance).
# Needs root (perf, raising net.core.rmem_max to 64 MiB for the 25 MiB socket buffers, restored on exit).
#   S  saturation: clients unpaced, 3M metrics in total, split over k client PROCESSES (k = 1, 4).  The ring is 256 MiB so no producer
#      ever waits for space (a waiting producer would burn CPU that is not transport cost); UDP/UDS clients never wait.
#   F  fixed rate: 150k metrics/s in total for 20 s, split over k client processes, client pacer SLEEPS between bursts (-y -B) instead of spinning,
#      so the client's CPU is generation + transport, not a busy-wait.
#   N  null transport: the client alone (generates and "sends" to nowhere), the cost of the load generator itself, subtracted in the summary.
# Every process runs as `perf stat -x, -e task-clock,user_time,system_time,cycles:u,cycles:k,instructions:u,instructions:k,context-switches`.
# Output, one line per trial:  scen layout k recv round  sent delivered wall_s  then for srv and cli (clients summed): user_ns sys_ns cyc_u cyc_k ins_u ins_k ctxsw
# usage: run_cpu.sh <S|F|N> [rounds]
cd "$(dirname "$0")/.."; part=${1:?S|F|N}; rounds=${2:-3}; out=results_cpu; mkdir -p $out
OLD=$(cat /proc/sys/net/core/rmem_max); trap 'echo $OLD > /proc/sys/net/core/rmem_max; rm -f /dev/shm/st.ring' EXIT
echo 67108864 > /proc/sys/net/core/rmem_max
BIG=26214400; RING=268435456; N=${N:-3000000}; RATE=150000; SECS=${SECS:-20}
EV=task-clock,user_time,system_time,cycles:u,cycles:k,instructions:u,instructions:k,context-switches
PS="perf stat -x, -e $EV -o"
pv() { grep ",$2," "$1" 2>/dev/null | head -1 | cut -d, -f1; }
fld() { grep -o "$2=[0-9.]*" $1 | head -1 | cut -d= -f2; }
sumperf() { # files... -> user_ns sys_ns cyc_u cyc_k ins_u ins_k ctxsw  (summed over files)
  for e in user_time system_time cycles:u cycles:k instructions:u instructions:k context-switches; do
    local s=0; for f in "$@"; do local v=$(pv $f $e); s=$((s + ${v:-0})); done; printf "%s " $s
  done
}
srv_cmd() { # recv sz expected_metrics
  case $1 in
    udp_recv_25M) echo "./server -C 3 -i 300 -m -W r -s $BIG -E $3";;
    uds_recv) echo "./server -u -C 3 -i 300 -m -W r -E $3";;
    go_25M) echo "env RCVBUF=$BIG taskset -c 3 readers/go_reader";;
    rust_mt_25M) echo "env MT=1 RCVBUF=$BIG taskset -c 0,2-7 readers/rust_mt_reader";;
    ring_futex) echo "./server -C 3 -i 300 -m -W r -s $RING -E $3 -I ring:/dev/shm/st.ring";;
    ring_hybrid) echo "./server -C 3 -i 300 -m -W h -s $RING -E $3 -I ring:/dev/shm/st.ring";;
    ring_spin) echo "./server -C 3 -i 300 -m -W z -s $RING -E $3 -I ring:/dev/shm/st.ring";;
  esac
}
cli_flags() { case $1 in uds_recv) echo "-u";; ring_*) echo "-I ring:/dev/shm/st.ring";; null) echo "-I null:x";; esac; }
# trial <scen S|F> <layout> <k> <recv> <round>
trial() {
  local scen=$1 cfg=$2 k=$3 m=$4 r=$5 tag=$1.$2.k$3.$4.$5 f; f=$out/$tag
  local b=""; [ $cfg = B ] && b="-b 1432"
  local per cargs; if [ $scen = S ]; then cargs="-n $((N / k))"; else cargs="-r $((RATE / k)) -n $((RATE * SECS / k)) -y"; [ $cfg = U ] && cargs="$cargs -B 50"; fi
  rm -f /dev/shm/st.ring
  local sp=""
  if [ $m != null ]; then
    $PS $f.perf.srv -- $(srv_cmd $m x $N) > $f.srv 2>$f.err & sp=$!; sleep 0.6
  fi
  local pids=""
  for i in $(seq 0 $((k - 1))); do
    $PS $f.perf.cli$i -- ./client -C $((4 + i)) $b $(cli_flags $m) $cargs > $f.cli$i 2>>$f.err & pids="$pids $!"
  done
  wait $pids; [ -n "$sp" ] && wait $sp 2>/dev/null
  local sent=0 wall=0; for i in $(seq 0 $((k - 1))); do sent=$((sent + $(fld $f.cli$i metrics))); w=$(fld $f.cli$i secs); wall=$(echo "$wall $w" | awk '{print ($2>$1)?$2:$1}'); done
  local deliv=NA; [ $m != null ] && deliv=$(fld $f.srv metrics); 
  echo "$scen $cfg k$k $m $r sent=$sent delivered=${deliv:-NA} wall_s=$wall srv: $( [ $m != null ] && sumperf $f.perf.srv || echo 0 0 0 0 0 0 0) cli: $(sumperf $f.perf.cli*)"
}
for r in $(seq $rounds); do
  if [ $part = N ]; then for scen in S F; do for cfg in U B; do trial $scen $cfg 1 null $r; done; done
  else for cfg in U B; do for k in 1 4; do
    recvs="udp_recv_25M uds_recv ring_futex ring_hybrid ring_spin"; [ $part = F ] && recvs="$recvs go_25M rust_mt_25M"
    for m in $recvs; do trial $part $cfg $k $m $r; done
  done; done; fi
done
