#!/bin/bash
# Run trials until the server sees a >1ms receive gap; the server then stops ftrace. Needs root.
# usage: run_trace.sh <outdir> [max_trials]
cd "$(dirname "$0")/.."
T=/sys/kernel/tracing; out=${1:-results_trace}; max=${2:-30}; mkdir -p $out
echo 0 > $T/tracing_on; echo > $T/trace; echo 16384 > $T/buffer_size_kb
echo 0 > $T/events/enable
for e in sched/sched_switch sched/sched_wakeup sched/sched_migrate_task irq/irq_handler_entry irq/softirq_entry irq/softirq_exit timer/hrtimer_expire_entry ipi/ipi_entry; do [ -d $T/events/$e ] && echo 1 > $T/events/$e/enable; done
for r in $(seq $max); do
  echo > $T/trace; echo 1 > $T/tracing_on
  TRACE_STALL_US=1000 ./server -C 3 -i 300 -m -Q $out/t$r.loss > $out/t$r.srv 2>/dev/null & sp=$!; sleep 0.3
  ./client -C 1 -r 150000 -n 3000000 -Q > $out/t$r.cli; wait $sp 2>/dev/null
  if [ "$(cat $T/tracing_on)" = 0 ]; then cp $T/trace $out/stall.$r.trace; echo "trial $r: stall captured"; break; else echo "trial $r: none"; fi
done
echo 0 > $T/tracing_on; echo 0 > $T/events/enable
