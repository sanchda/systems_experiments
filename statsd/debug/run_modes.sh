#!/bin/bash
# Interleaved comparison of receive/wait mechanisms. 150k/s, 20 s, client CPU 1, receivers pinned to CPU 3
# (go_unpinned: CPUs 2-7 minus the client's 1). usage: run_modes.sh [rounds]
cd "$(dirname "$0")/.."; out=results_modes; mkdir -p $out
MODES="c_recv c_poll c_select c_epoll_lt c_epoll_lt_drain c_epoll_et c_epoll_spin c_nb_spin go_readfrom go_unpinned rust_tokio"
for r in $(seq ${1:-10}); do for m in $MODES; do
  f=$out/$m.$r
  case $m in
    c_recv) cmd="./server -C 3 -i 300 -m -W r -Q $f.loss";;
    c_poll) cmd="./server -C 3 -i 300 -m -W p -Q $f.loss";;
    c_select) cmd="./server -C 3 -i 300 -m -W s -Q $f.loss";;
    c_epoll_lt) cmd="./server -C 3 -i 300 -m -W e -Q $f.loss";;
    c_epoll_lt_drain) cmd="./server -C 3 -i 300 -m -W d -Q $f.loss";;
    c_epoll_et) cmd="./server -C 3 -i 300 -m -W E -Q $f.loss";;
    c_epoll_spin) cmd="./server -C 3 -i 300 -m -W z -Q $f.loss";;
    c_nb_spin) cmd="./server -C 3 -i 300 -m -P -Q $f.loss";;
    go_readfrom) cmd="taskset -c 3 readers/go_reader";;
    go_unpinned) cmd="taskset -c 0,2-7 readers/go_reader";;
    rust_tokio) cmd="taskset -c 3 readers/rust_reader";;
  esac
  $cmd > $f.srv 2>/dev/null & sp=$!; sleep 0.4
  ./client -C 1 -r 150000 -n 3000000 -Q > $f.cli; wait $sp 2>/dev/null
  l=$(grep -o 'lost_inferred=[0-9]*' $f.srv | cut -d= -f2)
  case $m in c_*) s=$(awk '$2>=1000000' $f.loss.stalls 2>/dev/null | wc -l);; *) s=$(grep -o 'stalls_ge_1ms=[0-9]*' $f.srv | cut -d= -f2);; esac
  echo "$m $r lost=${l:-NA} stalls_ge_1ms=${s:-NA}"
done; done
