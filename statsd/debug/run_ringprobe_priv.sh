#!/bin/bash
# Shared ring vs one private ring per producer (todo.md item 1).  Usage: debug/run_ringprobe_priv.sh > results_ringprobe/priv.log
cd "$(dirname "$0")/.."
E=l2_request_g1.change_to_x,l2_request_g1.rd_blk_x,ls_refills_from_sys.ls_mabresp_lcl_cache
for r in 1 2 3 4 5; do for v in "" "-R"; do for k in 1 2 4; do
  C=$(echo 4,5,6,7 | cut -d, -f1-$k)
  echo "RUN [$v] k=$k"; perf stat -x, -e $E ./ringprobe -k $k -C $C -W z -c 20000000 $v 2>&1
done; done; done
