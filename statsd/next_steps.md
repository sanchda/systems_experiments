# Next steps: where do the receive stalls come from?

Status as of 2026-12-04. Everything below was measured on a 4-vCPU KVM guest (AMD EPYC-Genoa, kernel 6.8.0-151, no root, no `isolcpus`), not the 8-vCPU Rome guest used for `results_8vcpu*`.

## What we think the problem is

The server drops UDP datagrams because it stops reading for longer than the socket buffer can cover, and during those pauses its thread is **runnable but not running**. It is not a sender problem and not a counting problem.

Evidence:

* **Counting is right.** With `client -Q` / `server -Q`, every datagram carries `thread, sequence, send time`. Loss inferred from sequence gaps matched the kernel drop counter exactly (e.g. 197 = 197).
* **The client keeps sending.** Inside each loss run the client's send-time gap equals n / rate (e.g. 184 datagrams over 1.23 ms at 150k/s). No stall of 1 ms or more was client-side, in any trial.
* **Loss is rare and bursty, not periodic.** At 150k/s, 20 s trials: roughly 15-30% of trials lose anything. Runs were 5-694 datagrams long, never single drops. Phase checks at 1, 2, 4 and 10 ms showed no locking to a timer.
* **Loss follows a server stall.** Receive gaps of 1.5-2.9 ms preceded the loss runs, and `lost ~ stall x rate - ~222` held (a 2.72 ms stall predicted 186, 199 were lost). The buffer holds ~222 datagrams, about 0.9 ms at 250k/s and about 1.5 ms at 150k/s.
* **During a stall the thread is waiting to run.** For 16 of 17 stalls of 1 ms or more, the server's `schedstat` showed ~0.05 ms on-CPU and 1-2.9 ms of run-queue wait. Only 1 of 17 was a sleep with a late wakeup.
* **Stalls are rare but long.** About 0.35 stalls of 1 ms or more per 20 s trial at baseline. The longest were 3.0 and 3.4 ms.
* **A competing task reproduces them, with a ceiling near 3 ms.** A CPU hog pinned to the server's CPU produced stalls that never exceeded ~3 ms (nice 0 and nice 19), which looks like one scheduler slice. The natural maxima (3.0, 3.4 ms) are in the same range. This is circumstantial.

Ruled out:

* **Counting error:** sequence gaps, `SK_MEMINFO_DROPS` and `RcvbufErrors` agree.
* **Bursty client:** client sends were steady through every loss run.
* **A particular CPU:** server on CPU 1, 2 or 3 all lost data at similar rates.
* **This agent session's own `claude` process:** 20 interleaved pairs with its affinity moved off the server and client CPUs showed no difference (0.35 vs 0.40 stalls of 1 ms or more per trial). An earlier 6-pair run suggested otherwise; that was noise.

Not established:

* **Which task or event held the CPU.** Either another guest task (kworker, `ksoftirqd`, `rcu_preempt`, something else) ran for most of a slice while the server waited, or the host descheduled the vCPU. Inside the guest both look like run-queue wait. Steal time reads 0 but KVM guests often do not report it.

## What to check (needs root)

1. **ftrace / `trace-cmd` with `sched_switch`, `sched_wakeup`, `irq_handler_entry`, `softirq_entry`** on the server's CPU, stopped by a marker the server writes to `trace_marker` when it sees a receive gap over ~1 ms. This names the task or interrupt that ran during each stall. It is the direct answer.
2. **`perf sched record` / `perf sched latency`** as a cross-check, which needs `kernel.perf_event_paranoid <= 1`.
3. **Real isolation.** Boot with `isolcpus=<server cpu> nohz_full=<server cpu> rcu_nocbs=<server cpu>` and pin the server there. If stalls vanish, the cause was guest-side noise on that CPU. If they persist, suspect the host.
4. **Scheduler priority.** Run the server `SCHED_FIFO` (`chrt -f 1`) or at negative nice. If stalls vanish, the cause was competing guest tasks. If they persist with a FIFO server on an isolated CPU, it is the host.
5. **Steal time and host side.** Check whether `steal` appears in `/proc/stat` under an isolated, busy vCPU, and ask whoever runs the host about vCPU pinning, overcommit, and halt-polling settings.

## What to check (no root)

* **Spin-mode `jitter` on all CPUs at once, aligning gaps across CPUs.** Gaps that line up across CPUs mean the whole VM was paused (host). Gaps on one CPU only mean something in the guest. `jitter.c` exists but needs multi-CPU alignment added.
* **A user-level spinner on the server's CPU**, logging its own timestamp gaps, compared against the server's stall times. If both stall together, something took the CPU from both. If only the server stalls, it is a wakeup problem.
* **Repeat on the 8-vCPU Rome guest** with the new `-Q` tooling, to see whether it behaves like this box.

## Mitigation, if root cause is not needed

The buffer has to cover the stall: at 150k/s, a 3 ms stall is about 450 datagrams, and the current buffer holds ~222. Either raise `SO_RCVBUF` (`rmem_max` is 212992 here; raising it needs root) or batch with `recvmmsg` (`server -M`). The earlier long run found 2x buffer cut median loss about 5x.

## Tooling added in this investigation

* `client -Q` tags each metric `#s:<thread>,q:<seq>,t:<send ns>`, one metric per datagram. At 250k/s the tagging cost made the client fall behind and reach only ~230k/s, so the clean runs used 150k/s.
* `server -Q <file>` writes one line per run of missing sequence numbers, plus `<file>.stalls` for every gap between receives over 200 us. The stall file records recv gap, send gap, queue latency, and the server thread's on-CPU and run-queue time over the stall window.
* `debug/seqloss.py` summarises both files.
* `debug/run_seq.sh` runs an interleaved placement study and records interrupt and softirq deltas for the server's CPU.
* `debug/whoran.sh` snapshots on-CPU time per thread and per-CPU `/proc/stat`.
* `debug/run_exp12.sh` runs the `claude`-exclusion and CPU-hog experiments.
* `server` only finds loss from sequence gaps, so loss at the very end of a run is not detected. Compare against the client's sent count.

Results live in `results_seq/`, `results_placement/`, `results_sched/`, `results_who/`, `results_excl/`, `results_exp1/` and `results_exp2/`.

## Update (root, 8-vCPU guest, 2026-12-04): stalls are idle-vCPU wakeup latency, not run-queue wait

* **ftrace** (`debug/run_trace.sh`; server `TRACE_STALL_US=1000` writes `trace_marker` and stops tracing at the first gap over 1 ms). Trial 2 caught a 1.60 ms gap (`results_trace/stall.2.window.trace (+/-2 ms window of the full trace)`).
  * Server CPU 3 was **idle** for the whole gap: `server` went to sleep, `swapper/3` ran, and no guest task or irq ran on CPU 3.
  * The client kept delivering on CPU 1 (NET_RX softirqs every ~7 us throughout).
  * The wakeup was recorded on CPU 3 in hardirq context (`dNh2`), which means it was a remote wakeup that CPU 3 handled late. It came right before the tick hrtimer. So the halted vCPU took ~1.5 ms to act on the wake IPI.
  * This corrects the earlier "runnable, waiting for CPU" reading, which came from `schedstat` run-queue time. The wait was probably counted from the wakeup mark, not from the packet's arrival.
* **Confirmation** (`debug/run_poll.sh`, `results_poll.log`): 10 interleaved pairs at 150k/s, 20 s. Blocking server: loss in 9 of 10 trials (up to 487 lost) and 25 stalls of 1 ms or more. Busy-poll server (`-P`), where the vCPU never halts: 0 stalls of 1 ms or more, and loss in 1 of 10 trials (27 datagrams, a sub-ms gap).
* **Conclusion:** the loss comes from HLT-exit / IPI wake latency on the host, which is invisible inside the guest. Steal time is not reported. Not yet tried: `idle=poll` or `cpuidle-haltpoll` in the guest, host `halt_poll_ns`, and `SCHED_FIFO` (likely irrelevant now, since the CPU was idle).
* **Mitigation:** busy-poll the receive path (`-P`), keep the vCPU awake (`idle=poll`, guest haltpoll), or enlarge `SO_RCVBUF` / use `recvmmsg`.

## Update: wait-mechanism comparison (`debug/run_modes.sh`, `results_modes.log`)

10 interleaved rounds, 150k/s, 20 s, client CPU 1, receiver on CPU 3 (`go_unpinned`: CPUs 0,2-7). Server modes via `server -W`; `go_reader` / `rust_reader` in `readers/` mimic the Datadog agent (`conn.ReadFrom` loop) and Vector (tokio `recv_from`).

| mode | trials with loss | datagrams lost | stalls >= 1 ms |
|---|---|---|---|
| c_recv (blocking) | 7 | 1952 | 21 |
| c_poll | 5 | 941 | 7 |
| c_select | 5 | 1315 | 12 |
| c_epoll_lt (wait before each read) | 6 | 1850 | 13 |
| c_epoll_lt_drain | 6 | 1105 | 15 |
| c_epoll_et (drain to EAGAIN) | 6 | 838 | 15 |
| go_readfrom (pinned) | 5 | 1156 | 7 |
| go_unpinned | 9 | 2527 | 31 |
| rust_tokio (pinned) | 5 | 501 | 17 |
| c_epoll_spin (timeout 0) | 0 | 0 | 0 |
| c_nb_spin (-P) | 1 | 37 | 1 |

Every mode that sleeps loses data. Only the spinners are clean. Ordering among sleeping modes is within noise at n=10.

## Update: deployment-realistic matrix (`debug/run_matrix.sh`, `results_matrix.log`, `results_matrix_rust.log`)

Settings taken from the Datadog high-throughput docs and agent source: UDP datagrams packed to 1432 B (client default), `rmem_max` and `SO_RCVBUF` 26214400. Agent: one `ReadFrom` per datagram on one socket, default `dogstatsd_so_rcvbuf` 0, blocking hand-off channel to workers. Vector: tokio `UdpFramed`, one `recv_from` per datagram on a multi-thread runtime, `receive_buffer_bytes` unset by default.
Configs: U = one metric per datagram, default buffer (the old tests); B = packed, default buffer; D = packed, 25 MiB; X = unpacked, 25 MiB. 150k metrics/s, 20 s, 6 rounds. Cells are trials with loss (of 6) / datagrams lost / stalls >= 1 ms.

| receiver | U | B | D | X |
|---|---|---|---|---|
| c_recv | 5 / 1886 / 17 | 0 / 0 / 111 | 0 / 0 / 78 | 0 / 0 / 17 |
| c_epoll_et | 4 / 1181 / 8 | 0 / 0 / 80 | 0 / 0 / 70 | 0 / 0 / 10 |
| go_readfrom | 5 / 1738 / 13 | 0 / 0 / 62 | 0 / 0 / 70 | 0 / 0 / 2 |
| go_unpinned | 5 / 1736 / 13 | 0 / 0 / 70 | 0 / 0 / 56 | 0 / 0 / 12 |
| rust_tokio | 2 / 323 / 6 | 0 / 0 / 78 | 0 / 0 / 73 | 0 / 0 / 7 |
| rust_mt (Vector-like) | 6 / 6001 / 42 | 0 / 0 / 83 | 0 / 0 / 78 | 0 / 0 / 51 |
| c_nb_spin | 2 / 427 / 3 | 0 / 0 / 0 | 0 / 0 / 0 | 0 / 0 / 1 |

Packing alone removes the loss; the longest stall seen with packing was 4.6 ms. Stalls of 1 ms or more are about 10x more frequent with packing (the vCPU idles longer between datagrams), so the wake delay is real but harmless while the buffer covers it. Not tested: a slow downstream (agent hand-off queue full, Vector backpressure), UDS, higher metric rates, other hosts.
Note: the first Rust runs in this matrix were invalid (empty `RCVBUF` crashed the reader) and were re-run.
