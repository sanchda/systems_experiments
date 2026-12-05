#!/bin/bash
# Per-record cache-to-cache traffic for ringprobe variants (AMD Zen2 PMU).  Usage: debug/run_ringprobe_pmu.sh > results_ringprobe/pmu.log
cd "$(dirname "$0")/.."
E=ls_refills_from_sys.ls_mabresp_lcl_cache,ls_refills_from_sys.ls_mabresp_lcl_l2,ls_refills_from_sys.ls_mabresp_lcl_dram,l2_request_g1.change_to_x,l2_request_g1.rd_blk_x
N=20000000
for r in 1 2 3 4 5; do for v in "" "-G 8" "-F" "-X"; do for k in 1 2 4; do
  C=$(echo 4,5,6,7 | cut -d, -f1-$k)
  echo "RUN [$v] k=$k"; perf stat -x, -e $E ./ringprobe -k $k -C $C -W z -c $N $v 2>&1
done; done; done
