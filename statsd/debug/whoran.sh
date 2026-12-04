#!/bin/bash
# usage: whoran.sh snapfile  -> "tid comm cpu oncpu_ns runq_ns" for every thread, plus per-cpu /proc/stat
for t in /proc/[0-9]*/task/[0-9]*; do
  tid=${t##*/}; read -r on rq _ < $t/schedstat 2>/dev/null || continue
  c=$(cut -d' ' -f2 < $t/comm 2>/dev/null; true); c=$(cat $t/comm 2>/dev/null)
  cpu=$(awk '{print $39}' $t/stat 2>/dev/null)
  echo "$tid $c $cpu $on $rq"
done > $1
grep '^cpu[0-9]' /proc/stat > $1.stat
