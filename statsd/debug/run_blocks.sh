#!/bin/bash
# Separate producer PROCESSES; consumer only counts records (no parsing).  Usage: debug/run_blocks.sh A|B|C > results_ringprobe/blocks_X.log
cd "$(dirname "$0")/.."
CPUS=4,5,6,7,0,1,2    # consumer is on CPU 3
cl() { echo $CPUS | cut -d, -f1-$1; }
case "$1" in
A) for r in 1 2 3 4 5; do for k in 1 2 3 4 6; do
     echo -n "[shared rec] ";   ./ringpercpu -k $k -C $(cl $k)
     echo -n "[shared blk64] "; ./ringpercpu -k $k -C $(cl $k) -B 64
     echo -n "[percpu8 rec] ";  ./ringpercpu -k $k -C $(cl $k) -n 8 -a c
     echo -n "[private rec] ";  ./ringpercpu -k $k -C $(cl $k) -n $k -a i
   done; done ;;
B) for r in 1 2 3 4 5; do for k in 2 4 6; do for B in 0 1 2 4 8 16 32 64 128 256; do
     echo -n "[B=$B] "; ./ringpercpu -k $k -C $(cl $k) -B $B
   done; done; done ;;
C) for r in 1 2 3; do for B in 0 8 64 256; do for f in -1 20; do
     [ $B = 0 ] && [ $f = 20 ] && continue
     echo -n "[B=$B flush=$f] "; ./ringpercpu -k 4 -C 4,5,6,7 -B $B -r 37500 -c 750000 -L -f $f -s 8
   done; done; done ;;
esac
echo finished
